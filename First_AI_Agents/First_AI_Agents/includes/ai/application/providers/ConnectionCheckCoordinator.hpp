#pragma once

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/providers/IModelDiscovery.hpp"
#include "ai/application/providers/ModelDiscoveryView.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"
#include "ai/application/providers/ProviderConfigSnapshot.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace ai::application {

/**
 * L1-5b (design section 60): the Qt-free sequencer of connection checks. It decides which request runs, supersedes or cancels
 * the others, hands the single physical worker over, applies rule P to every outcome and keeps the per-provider outcomes. It
 * holds NON-OWNING references to the discovery port and the catalog; both must outlive it (and its worker). It starts no
 * thread except its single std::jthread per physical request and knows nothing about Qt.
 *
 * Threading. Every member except the destructor-after-join, the diagnostics and the poke is for the OWNER thread only - the
 * thread that constructed the coordinator. That includes the const reads (const does not make concurrent reads of the
 * intent/worker/outcome state safe). The owner must call pump() regularly while busy() is true (a periodic scheduler): Post
 * is only an accelerator, never the only source of progress.
 *
 * Accepted request, one terminal. Every request that request() accepted (id != 0) gets exactly ONE TerminalEvent, produced
 * at the logical event that ended it (superseded, cancelled, stale/busy, could not start, or completed by its worker and
 * judged by rule P). The only exception is destruction, which drops unfinished requests silently. A refused request (id 0)
 * produces a RefusalEvent and no terminal. The completion of a worker whose request already ended ("drain") publishes
 * nothing; it only joins the thread and starts the unlaunched intent, if any.
 *
 * Delivery. The worker leaves its result in a mailbox BEFORE any attempt to notify the owner; Post (an accelerator) merely
 * asks the owner to run pump(). A rejected, throwing, inline-running or lost Post therefore loses nothing.
 */
class ConnectionCheckCoordinator final {
public:
    /// Runs `task` LATER, on the owner thread, at most once; never inline in the calling thread. Returns false when the task is
    /// rejected (it will then never run). May be called from the worker thread. An exception is treated as `false`.
    /// The RETURN of Post must not depend on `task` being executed, on any owner event or on any other action of the owner
    /// (decision D1): the owner may join a worker that has already published its result but is still inside Post, so a Post
    /// that waited for the owner would deadlock that join.
    using Post = std::function<bool(std::function<void()>)>;

    enum class TerminalKind { Report, Error, Stale, Busy, Cancelled, Superseded };

    struct TerminalEvent {
        std::uint64_t requestId = 0;
        ProviderId providerId;
        TerminalKind kind = TerminalKind::Error;
        std::string errorCode;   // closed set; only for kind == Error
    };

    struct RefusalEvent {
        ProviderId providerId;
        std::string code;   // closed set
    };

    /// One entry of the ordered event stream (causal order: events of a collected completion come before the events of the
    /// entry that collected it).
    using ConnectionEvent = std::variant<TerminalEvent, RefusalEvent>;

    struct Notification {
        bool phaseChanged = false;
        bool selectionChanged = false;
        bool allViewsMayDiffer = false;           // outcomes may have become stale for every provider
        std::vector<ProviderId> viewsChanged;     // unique, first-appearance order
        std::vector<ConnectionEvent> events;      // ONE ordered stream
    };

    /// Called synchronously on the owner thread as the LAST action of an entry, with an owned payload. May call back into the
    /// coordinator and may even destroy it. An exception is swallowed (counted in observerFailures()).
    using Observer = std::function<void(Notification)>;

    /// Creates the worker thread running `body` (it must run exactly once, with the new thread's own stop token) or fails
    /// (throws, or returns a non-joinable thread) WITHOUT having accepted the body.
    using Spawn = std::function<std::jthread(std::function<void(std::stop_token)>)>;

    struct Options {
        std::uint64_t firstRequestId = 1;   // 0 is treated as 1; tests use a high value to reach the counter limit
        Spawn spawn;                        // empty: std::jthread
    };

    enum class Phase { Idle, Checking, Cancelling };

    struct RequestAdmission {
        std::uint64_t requestId = 0;               // != 0 <=> accepted
        std::optional<RefusalEvent> refusal;       // set <=> requestId == 0
    };

    ConnectionCheckCoordinator(
        IModelDiscovery& discovery,
        const ProviderCatalogService& catalog,
        Post post,
        Observer observer,
        Options options = {});
    ~ConnectionCheckCoordinator();

    ConnectionCheckCoordinator(const ConnectionCheckCoordinator&) = delete;
    ConnectionCheckCoordinator& operator=(const ConnectionCheckCoordinator&) = delete;
    ConnectionCheckCoordinator(ConnectionCheckCoordinator&&) = delete;
    ConnectionCheckCoordinator& operator=(ConnectionCheckCoordinator&&) = delete;

    /// Captures the provider's configuration (rule C) and, when that succeeds, makes it the latest intent (superseding the
    /// previous one). A failed capture or an exhausted id counter is a refusal: nothing else changes.
    [[nodiscard]] RequestAdmission request(const ProviderId& providerId);

    /// Cancels the latest intent (Cancelled terminal at once; the physical worker, if any, drains). false: nothing to cancel.
    bool cancel();

    /// Compares the intent's snapshot with the gate; a changed configuration ends the intent as Stale/Busy.
    void revalidate();

    /// View selection only; never cancels a check.
    void select(const ProviderId& providerId);

    /// Collects a finished worker, if any (the only completion path). Safe from the poke: a call from another thread is
    /// ignored and counted.
    void pump();

    // Owner-thread reads (const does not allow concurrent use).
    [[nodiscard]] Phase phase() const;
    [[nodiscard]] bool busy() const;
    [[nodiscard]] std::optional<ProviderId> checkingProvider() const;
    [[nodiscard]] ConnectionOutcomeView view(const ProviderId& providerId) const;

    // Diagnostics (atomics; any thread).
    [[nodiscard]] int observerFailures() const noexcept;
    [[nodiscard]] int ignoredWrongThreadPokes() const noexcept;

private:
    struct Shared;
    struct Mailbox;
    struct Intent;
    struct Worker;
    struct Record;
    struct RefusalRecord {
        ProviderId provider;
        std::string code;
        std::uint64_t seq = 0;
    };
    struct Entry;
    enum class Freshness { Fresh, Busy, Stale };

    static Freshness classify(std::uint64_t epoch, const GateState& state) noexcept;
    static void poke(const std::shared_ptr<Shared>& shared, ConnectionCheckCoordinator* self);

    void requireOwner() const;
    [[nodiscard]] Entry begin() const;
    void finish(Entry& entry);
    void collect(Entry& entry);
    void launch(Entry& entry);
    void terminal(Entry& entry, std::uint64_t id, const ProviderId& provider, TerminalKind kind, std::string errorCode = {});
    void refuse(Entry& entry, const ProviderId& provider, std::string code);
    void touchView(Entry& entry, const ProviderId& provider) const;
    void storeRecord(const ProviderId& provider, Record record);
    void removeRefusal(const ProviderId& provider);

    IModelDiscovery& discovery_;
    const ProviderCatalogService& catalog_;
    Post post_;
    Observer observer_;
    Spawn spawn_;
    std::shared_ptr<Shared> shared_;

    std::uint64_t nextId_;
    ProviderId selected_;
    std::unique_ptr<Intent> intent_;
    std::unique_ptr<Worker> worker_;
    std::map<ProviderId, std::unique_ptr<Record>> records_;
    std::deque<RefusalRecord> refusals_;
    std::uint64_t refusalSeq_ = 0;
};

} // namespace ai::application
