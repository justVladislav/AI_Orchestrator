#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace ai::http {

/**
 * P2-1: what a test or a diagnostic may observe about ONE resource key. A copy taken under the registry's mutex; it changes nothing.
 */
struct RequestSlotSnapshot {
    // leases that are currently held (counted also while no limit is set)
    std::size_t active {0};
    // callers that are waiting in the FIFO of this key
    std::size_t waiting {0};
    // the published limit of this key; nullopt = no limit published
    std::optional<std::uint32_t> limit;
    // false: the policy is not available (never published, or invalidated); no new request starts while it is false
    bool policyReady {false};
};

/**
 * P2-1: ONE registry of request slots per runtime composition (never a static or a singleton). A slot is "one HTTP generation request of
 * a resource in flight". The resource key is an opaque string chosen by the caller (the application derives it from the loopback port);
 * this class knows nothing about providers, models, catalogs, SQL or Qt.
 *
 *  - Policy: a complete map key -> limit (1..N) is published as a whole by publishPolicy() (a noexcept swap of a map the caller prepared).
 *    A key without an entry has NO limit. The registry is born "not ready" and becomes ready only by a successful publication; an
 *    invalidated registry (markPolicyUnavailable) starts nothing new: acquire() answers PolicyUnavailable. It never turns a failed or
 *    unknown policy into "no limit".
 *  - Admission: strict FIFO per key. A caller is admitted only when it is at the head of its key's queue and active < limit (or no limit
 *    is published). Arrivals never overtake a waiter, also when a limit is raised or removed. FIFO is the order in which leases are
 *    GRANTED; with limit > 1 it is not the order in which requests reach a server.
 *  - active is counted for every lease whether a limit exists or not, so changing the limit while requests run can never underflow:
 *    lowering it revokes nothing (new leases wait until active < limit), raising or removing it wakes the waiters.
 *  - Cancellation: the caller's callback is polled outside the mutex (at most every `poll`, and before admission); it is arbitrary code
 *    and may call back into snapshot(). An exception from it counts as "cancelled". A cancelled or failed waiter is removed on every
 *    exit path (RAII-style, also when an exception unwinds) and the others are woken.
 *  - The class starts no thread, sleeps nowhere outside a bounded condition wait, retries nothing and keeps no detached state.
 */
class RequestSlotRegistry final {
public:
    static constexpr std::chrono::milliseconds kDefaultCancelPoll {50};

    enum class AcquireStatus { Acquired, Cancelled, PolicyUnavailable };

    /// Move-only owner of one slot. The slot is returned exactly once: by release() or by the destructor.
    class Lease final {
    public:
        Lease() noexcept = default;
        Lease(Lease&& other) noexcept;
        Lease& operator=(Lease&& other) noexcept;
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        ~Lease();

        [[nodiscard]] bool holdsSlot() const noexcept { return held_; }
        void release() noexcept;

    private:
        friend class RequestSlotRegistry;
        Lease(RequestSlotRegistry* registry, std::string key);

        RequestSlotRegistry* registry_ {nullptr};
        std::string key_;
        bool held_ {false};
    };

    struct Acquired {
        AcquireStatus status {AcquireStatus::Cancelled};
        Lease lease;
    };

    RequestSlotRegistry() = default;
    RequestSlotRegistry(const RequestSlotRegistry&) = delete;
    RequestSlotRegistry& operator=(const RequestSlotRegistry&) = delete;

    /// Replaces the whole policy and makes the registry ready. The map was prepared by the caller, so the publication itself is a swap and
    /// a wake-up of every waiter. Active leases are never touched.
    void publishPolicy(std::unordered_map<std::string, std::uint32_t> limits) noexcept;

    /// Fail-closed: from now on no NEW request starts (waiters leave with PolicyUnavailable); active requests finish normally.
    void markPolicyUnavailable() noexcept;

    /// Blocks the calling thread until a slot of `resourceKey` is granted, the caller cancels or the policy is unavailable. Nothing is sent
    /// by this call.
    [[nodiscard]] Acquired acquire(
        const std::string& resourceKey,
        const std::function<bool()>& cancellationRequested,
        std::chrono::milliseconds poll = kDefaultCancelPoll);

    [[nodiscard]] RequestSlotSnapshot snapshot(const std::string& resourceKey) const;

private:
    struct KeyState {
        std::size_t active {0};
        std::deque<std::uint64_t> queue;
    };

    void releaseSlot(const std::string& resourceKey) noexcept;
    // all three: the mutex is held by the caller
    void removeTicketLocked(const std::string& resourceKey, std::uint64_t ticket) noexcept;
    void pruneLocked(const std::string& resourceKey) noexcept;
    [[nodiscard]] bool admitsLocked(const std::string& resourceKey, const KeyState& state) const noexcept;

    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::unordered_map<std::string, KeyState> states_;
    std::unordered_map<std::string, std::uint32_t> limits_;
    bool ready_ {false};
    std::uint64_t nextTicket_ {0};
    // bumped on every state change a waiter may care about (release, removal, publication, invalidation, admission)
    std::uint64_t changes_ {0};
};

} // namespace ai::http
