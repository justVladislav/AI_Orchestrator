#include "ai/http/RequestSlotRegistry.hpp"

#include <algorithm>
#include <utility>

namespace ai::http {

namespace {

// The caller's callback is arbitrary code: it never runs under the registry mutex and an exception from it is "cancelled" (nothing is
// sent), like a broken probe in the transport.
bool probeCancelled(const std::function<bool()>& callback) noexcept
{
    if (!callback) return false;
    try {
        return callback();
    } catch (...) {
        return true;
    }
}

} // namespace

// ---- Lease ---------------------------------------------------------------------------------------------------------------------------

RequestSlotRegistry::Lease::Lease(RequestSlotRegistry* registry, std::string key)
    : registry_(registry)
    , key_(std::move(key))
{
}

RequestSlotRegistry::Lease::Lease(Lease&& other) noexcept
    : registry_(other.registry_)
    , key_(std::move(other.key_))
    , held_(other.held_)
{
    other.registry_ = nullptr;
    other.held_ = false;
}

RequestSlotRegistry::Lease& RequestSlotRegistry::Lease::operator=(Lease&& other) noexcept
{
    if (this == &other) return *this;
    release();
    registry_ = other.registry_;
    key_ = std::move(other.key_);
    held_ = other.held_;
    other.registry_ = nullptr;
    other.held_ = false;
    return *this;
}

RequestSlotRegistry::Lease::~Lease()
{
    release();
}

void RequestSlotRegistry::Lease::release() noexcept
{
    if (!held_) return;
    held_ = false;
    if (registry_ != nullptr) registry_->releaseSlot(key_);
}

// ---- policy ---------------------------------------------------------------------------------------------------------------------------

void RequestSlotRegistry::publishPolicy(std::unordered_map<std::string, std::uint32_t> limits) noexcept
{
    {
        std::lock_guard lock(mutex_);
        limits_.swap(limits);
        ready_ = true;
        ++changes_;
    }
    condition_.notify_all();
    // `limits` now holds the previous map and is destroyed here, outside the lock.
}

void RequestSlotRegistry::markPolicyUnavailable() noexcept
{
    {
        std::lock_guard lock(mutex_);
        ready_ = false;
        ++changes_;
    }
    condition_.notify_all();
}

// ---- admission -------------------------------------------------------------------------------------------------------------------------

bool RequestSlotRegistry::admitsLocked(const std::string& resourceKey, const KeyState& state) const noexcept
{
    const auto limit = limits_.find(resourceKey);
    return limit == limits_.end() || state.active < limit->second;
}

void RequestSlotRegistry::pruneLocked(const std::string& resourceKey) noexcept
{
    const auto found = states_.find(resourceKey);
    if (found != states_.end() && found->second.active == 0 && found->second.queue.empty()) states_.erase(found);
}

void RequestSlotRegistry::removeTicketLocked(const std::string& resourceKey, std::uint64_t ticket) noexcept
{
    const auto found = states_.find(resourceKey);
    if (found != states_.end()) {
        auto& queue = found->second.queue;
        queue.erase(std::remove(queue.begin(), queue.end(), ticket), queue.end());
    }
    pruneLocked(resourceKey);
    ++changes_;
}

RequestSlotRegistry::Acquired RequestSlotRegistry::acquire(
    const std::string& resourceKey,
    const std::function<bool()>& cancellationRequested,
    std::chrono::milliseconds poll)
{
    if (poll.count() <= 0) poll = kDefaultCancelPoll;
    // a cancel that is already there never enters the queue
    if (probeCancelled(cancellationRequested)) return Acquired {AcquireStatus::Cancelled, Lease {}};

    // The Lease object is built BEFORE any counter changes, so a failed allocation cannot leave a counted slot without an owner.
    Lease lease(this, resourceKey);

    std::unique_lock lock(mutex_);
    if (!ready_) return Acquired {AcquireStatus::PolicyUnavailable, Lease {}};

    const std::uint64_t ticket = nextTicket_++;
    bool queued = false;
    try {
        states_[resourceKey].queue.push_back(ticket);
        queued = true;
        for (;;) {
            if (!ready_) {
                removeTicketLocked(resourceKey, ticket);
                queued = false;
                condition_.notify_all();
                return Acquired {AcquireStatus::PolicyUnavailable, Lease {}};
            }
            KeyState& state = states_.find(resourceKey)->second;
            if (state.queue.front() == ticket && admitsLocked(resourceKey, state)) {
                state.queue.pop_front();
                ++state.active;
                lease.held_ = true;
                queued = false;
                ++changes_;
                // the next head (limit raised, or no limit) must look at its turn
                if (!state.queue.empty()) condition_.notify_all();
                return Acquired {AcquireStatus::Acquired, std::move(lease)};
            }
            const std::uint64_t seen = changes_;
            lock.unlock();
            const bool cancelled = probeCancelled(cancellationRequested);
            lock.lock();
            if (cancelled) {
                removeTicketLocked(resourceKey, ticket);
                queued = false;
                condition_.notify_all();
                return Acquired {AcquireStatus::Cancelled, Lease {}};
            }
            if (changes_ != seen) continue;   // something changed while the callback ran: look again before waiting
            condition_.wait_for(lock, poll, [&] { return changes_ != seen; });
        }
    } catch (...) {
        // the waiter never survives an exception: it leaves the FIFO, the others are woken, then the exception continues
        if (!lock.owns_lock()) lock.lock();
        if (queued) removeTicketLocked(resourceKey, ticket);
        condition_.notify_all();
        throw;
    }
}

void RequestSlotRegistry::releaseSlot(const std::string& resourceKey) noexcept
{
    {
        std::lock_guard lock(mutex_);
        const auto found = states_.find(resourceKey);
        if (found != states_.end() && found->second.active > 0) --found->second.active;
        pruneLocked(resourceKey);
        ++changes_;
    }
    condition_.notify_all();
}

RequestSlotSnapshot RequestSlotRegistry::snapshot(const std::string& resourceKey) const
{
    std::lock_guard lock(mutex_);
    RequestSlotSnapshot result;
    result.policyReady = ready_;
    const auto state = states_.find(resourceKey);
    if (state != states_.end()) {
        result.active = state->second.active;
        result.waiting = state->second.queue.size();
    }
    const auto limit = limits_.find(resourceKey);
    if (limit != limits_.end()) result.limit = limit->second;
    return result;
}

} // namespace ai::http
