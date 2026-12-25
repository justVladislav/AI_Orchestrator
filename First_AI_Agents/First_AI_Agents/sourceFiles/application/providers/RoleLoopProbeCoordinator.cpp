#include "ai/application/providers/RoleLoopProbeCoordinator.hpp"

#include <atomic>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <utility>

namespace ai::application {

namespace detail {

// One accepted request. The fields above `runCalled` are immutable after accept() returns (except the watchdog parts, which only endTicket()
// touches, once); the flags below are guarded by the core's mutex.
struct RoleLoopProbeTicketState {
    RoleLoopProbeKey key;
    RoleLoopProbeRequest request;
    RoleLoopProbeSettings settings;
    RoleLoopProbeGateSnapshot acceptGates;
    std::uint64_t generation {0};
    std::weak_ptr<RoleLoopProbeCoordinatorCore> core;   // the coordinator that handed it out: the proof of ownership

    // The ticket's own stop: the caller's external stop is forwarded into it, a supersede / cancel requests it. The deadline layer takes its
    // token as ITS external stop, so every one of these is recorded by the deadline against its clock (an earlier stop is Cancelled).
    std::stop_source stop;
    std::optional<std::stop_callback<std::function<void()>>> forward;
    std::unique_ptr<RoleLoopProbeDeadline> deadline;   // destroyed first: it joins its watchdog
    std::atomic<bool> ended {false};                   // endTicket() ran

    bool runCalled {false};
    bool retired {false};
    bool finished {false};
    RoleLoopProbeRunStatus retireStatus {RoleLoopProbeRunStatus::Superseded};
};

} // namespace detail

namespace {

using State = detail::RoleLoopProbeTicketState;
using Reason = IRoleLoopProbeInterruption::Reason;
using StatePtr = std::shared_ptr<State>;

// A result for a ticket that never called the runner: nothing was read, created or sent.
RoleLoopProbeResult makeUnrun(const RoleLoopProbeRequest& request, RoleLoopProbeOutcome outcome, const char* code)
{
    RoleLoopProbeResult result;
    result.role = request.role;
    result.outcome = outcome;
    result.code = code;
    return result;
}

RoleLoopProbeResult makeInterrupted(const RoleLoopProbeRequest& request, Reason reason)
{
    return makeUnrun(request, reason == Reason::TimedOut ? RoleLoopProbeOutcome::TimedOut : RoleLoopProbeOutcome::Cancelled, "");
}

bool interruptedNow(const State& state)
{
    return state.deadline->check() != Reason::None || state.deadline->token().stop_requested();
}

} // namespace

namespace detail {

// Everything the coordinator owns. It is shared so that a ticket can find its way back (weak_ptr) without keeping the coordinator alive, and so
// that the loss of the last handle of a ticket can release the ticket even though the handle knows nothing else.
struct RoleLoopProbeCoordinatorCore : std::enable_shared_from_this<RoleLoopProbeCoordinatorCore> {
    RoleLoopProbeCoordinatorCore(
        const ProviderCatalogService& catalogRef, RoleLoopProbeRunner& runnerRef, RoleLoopProbeStore& storeRef, RoleLoopProbeCoordinatorConfig configValue)
        : catalog(catalogRef)
        , runner(runnerRef)
        , store(storeRef)
        , config(std::move(configValue))
    {
    }

    const ProviderCatalogService& catalog;
    RoleLoopProbeRunner& runner;
    RoleLoopProbeStore& store;
    const RoleLoopProbeCoordinatorConfig config;

    std::mutex mutex;
    std::condition_variable cv;
    std::uint64_t lastGeneration {0};
    StatePtr executing;
    StatePtr pending;
    bool closed {false};

    [[nodiscard]] bool owns(const StatePtr& state) const noexcept { return state && state->core.lock().get() == this; }

    // Under the lock. Releases the ticket's record at once and remembers it for the caller, which (after unlocking) requests the stop and ends
    // the watchdog. A ticket that already finished or was retired is left alone.
    void retireLocked(const StatePtr& state, RoleLoopProbeRunStatus status, std::vector<StatePtr>& retired)
    {
        if (state->retired || state->finished) return;
        state->retired = true;
        state->retireStatus = status;
        store.release(state->key, state->generation);
        retired.push_back(state);
    }

    // Outside the lock: the stop requests first (they run the ticket's callbacks), then the watchdogs.
    void dispose(std::vector<StatePtr>& retired)
    {
        for (const StatePtr& state : retired) state->stop.request_stop();
        cv.notify_all();
        for (const StatePtr& state : retired) endTicket(state);
        retired.clear();   // the last reference of a ticket may be here: it can join, so never under the lock
    }

    // Ends the ticket's own signals (the forwarding of the caller's stop and the watchdog), once, whatever the lifetime of its handle copies.
    static void endTicket(const StatePtr& state) noexcept
    {
        if (state->ended.exchange(true)) return;
        state->forward.reset();
        state->deadline->end();
    }

    StatePtr accept(const RoleLoopProbeRequest& request, std::stop_token external)
    {
        auto state = std::make_shared<State>();
        state->request = request;
        state->key = RoleLoopProbeKey {request.providerId, request.modelId, request.role};
        state->settings = RoleLoopProbeSettings {request.roleTurnTimeout, kRoleLoopProbeScenarioVersion};
        state->core = weak_from_this();
        // Acceptance: the gates BEFORE any catalog read, then the deadline. Both happen on the caller's thread, before the ticket can wait.
        state->acceptGates = takeRoleLoopProbeGates(catalog, request.providerId);
        State* const raw = state.get();
        // A caller's stop that is already requested runs this inside emplace() and is then recorded by the deadline layer at acceptance.
        state->forward.emplace(std::move(external), std::function<void()> {[raw] { raw->stop.request_stop(); }});

        RoleLoopProbeDeadlineConfig deadlineConfig;
        deadlineConfig.budget = config.budget;
        deadlineConfig.clock = config.clock;
        if (config.timerFactory) deadlineConfig.timer = config.timerFactory();
        state->deadline = std::make_unique<RoleLoopProbeDeadline>(state->stop.get_token(), std::move(deadlineConfig));

        std::vector<StatePtr> retired;
        bool refused = false;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            state->generation = ++lastGeneration;
            // The newest request wins: the pending ticket loses its right to start, the executing one is asked to stop (it keeps the runner until
            // its call returns). Both are retired in the same critical section that installs the new ticket, so no ticket can slip through.
            if (pending) {
                retireLocked(pending, RoleLoopProbeRunStatus::Superseded, retired);
                pending.reset();
            }
            if (executing) retireLocked(executing, RoleLoopProbeRunStatus::Superseded, retired);
            if (closed || store.begin(state->key, state->generation, state->settings, state->acceptGates) == RoleLoopProbeBeginStatus::Full) {
                state->retired = true;
                state->retireStatus = RoleLoopProbeRunStatus::NotAccepted;
                refused = true;
            } else {
                pending = state;
            }
        }
        dispose(retired);
        if (refused) endTicket(state);
        return state;
    }

    bool cancel(const StatePtr& state, RoleLoopProbeRunStatus status)
    {
        if (!owns(state)) return false;
        std::vector<StatePtr> retired;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            if (state->retired || state->finished) return false;
            retireLocked(state, status, retired);
            if (pending == state) pending.reset();
        }
        dispose(retired);
        return true;
    }

    void shutdown()
    {
        std::vector<StatePtr> retired;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            closed = true;
            for (StatePtr* slot : {&pending, &executing}) {
                if (*slot) {
                    retireLocked(*slot, RoleLoopProbeRunStatus::Abandoned, retired);
                    slot->reset();
                }
            }
        }
        dispose(retired);
    }

    // The runner call, outside every lock. The ticket's epochs go to the runner, which compares them with its own first reading BEFORE it reads
    // the catalog: a change between the acceptance and that reading ends the run as ConfigChanged with nothing read or sent.
    RoleLoopProbeResult execute(State& state)
    {
        try {
            return runner.run(state.request, state.deadline->token(), state.deadline.get(), &state.acceptGates);
        } catch (...) {
            // The deadline decides what the end is: an expired budget or an earlier stop wins over the exception, as it does for every other end.
            const Reason reason = state.deadline->accept();
            if (reason != Reason::None) return makeInterrupted(state.request, reason);
            return makeUnrun(state.request, RoleLoopProbeOutcome::NotStarted, "role_probe.runner_exception");
        }
    }

    // Under the lock. The ticket leaves its slot, and the result is published ONLY if the ticket is still current - in the same critical
    // section, so a newer accept() can neither slip between the check and the publication nor miss a ticket that is still on its way.
    RoleLoopProbeRunReport finishLocked(const StatePtr& state, RoleLoopProbeResult result)
    {
        RoleLoopProbeRunReport report;
        report.generation = state->generation;
        if (executing == state) executing.reset();
        if (pending == state) pending.reset();
        state->finished = true;
        if (state->retired) {
            // Retired while it ran or waited: the result is dropped whole, its record was released at the retirement.
            report.status = state->retireStatus;
            return report;
        }
        switch (store.publish(state->key, state->generation, result)) {
        case RoleLoopProbePublishStatus::PublishedFresh:
            report.status = RoleLoopProbeRunStatus::Completed;
            report.result = std::move(result);
            break;
        case RoleLoopProbePublishStatus::PublishedStale:
            report.status = RoleLoopProbeRunStatus::CompletedStale;
            report.result = std::move(result);
            break;
        case RoleLoopProbePublishStatus::Dropped:
            report.status = RoleLoopProbeRunStatus::Superseded;
            break;
        }
        return report;
    }

    RoleLoopProbeRunReport run(const StatePtr& state)
    {
        RoleLoopProbeRunReport report;
        if (!owns(state)) return report;   // NotAccepted: a default handle or a ticket of another coordinator
        report.generation = state->generation;

        // The wake-up on the ticket's own token (deadline, caller's stop, supersede, cancel) is registered BEFORE the lock is taken: if the token
        // is already set the callback runs right here and needs the lock itself. It is destroyed AFTER the lock is released (declaration order).
        std::stop_callback<std::function<void()>> wake(state->deadline->token(), std::function<void()> {[this] {
            { const std::lock_guard<std::mutex> lock(mutex); }
            cv.notify_all();
        }});

        std::unique_lock<std::mutex> lock(mutex);
        if (state->runCalled) {
            report.status = RoleLoopProbeRunStatus::AlreadyRun;
            return report;
        }
        state->runCalled = true;
        if (state->retired && state->retireStatus == RoleLoopProbeRunStatus::NotAccepted) {
            state->finished = true;
            report.status = RoleLoopProbeRunStatus::NotAccepted;
            return report;
        }

        // Waiting for the runner. The deadline is re-read from the clock at every wake-up and at least every queuePoll, so a watchdog that never
        // fires cannot keep the ticket in the queue past its deadline.
        const std::chrono::milliseconds poll = config.queuePoll.count() > 0 ? config.queuePoll : std::chrono::milliseconds {50};
        while (!state->retired && !interruptedNow(*state) && !(!executing && pending == state)) cv.wait_for(lock, poll);

        if (state->retired) {
            state->finished = true;
            if (pending == state) pending.reset();
            report.status = state->retireStatus;
        } else if (interruptedNow(*state)) {
            // The deadline passed (or the caller stopped) while the ticket waited: the runner is not called and nothing is sent. The ticket stays in
            // its slot, under the lock, until its result is published (or dropped) in this same critical section.
            const Reason reason = state->deadline->accept();
            report = finishLocked(state, makeInterrupted(state->request, reason));
        } else {
            executing = state;
            pending.reset();
            lock.unlock();
            RoleLoopProbeResult result = execute(*state);   // outside every lock; the ticket is still `executing`, so a newer accept() retires it
            lock.lock();
            report = finishLocked(state, std::move(result));
        }
        lock.unlock();
        cv.notify_all();
        endTicket(state);
        return report;
    }
};

// The last handle copy of a ticket: a ticket that was never run (or cancelled) is abandoned with it.
struct RoleLoopProbeTicketLease {
    explicit RoleLoopProbeTicketLease(StatePtr stateValue) : state(std::move(stateValue)) {}
    ~RoleLoopProbeTicketLease()
    {
        if (const auto core = state->core.lock()) static_cast<void>(core->cancel(state, RoleLoopProbeRunStatus::Abandoned));
    }
    RoleLoopProbeTicketLease(const RoleLoopProbeTicketLease&) = delete;
    RoleLoopProbeTicketLease& operator=(const RoleLoopProbeTicketLease&) = delete;

    StatePtr state;
};

} // namespace detail

// ---- the handle ----------------------------------------------------------------------------------------------------------------------

RoleLoopProbeTicket::RoleLoopProbeTicket() noexcept = default;
RoleLoopProbeTicket::~RoleLoopProbeTicket() = default;
RoleLoopProbeTicket::RoleLoopProbeTicket(const RoleLoopProbeTicket&) noexcept = default;
RoleLoopProbeTicket& RoleLoopProbeTicket::operator=(const RoleLoopProbeTicket&) noexcept = default;
RoleLoopProbeTicket::RoleLoopProbeTicket(RoleLoopProbeTicket&&) noexcept = default;
RoleLoopProbeTicket& RoleLoopProbeTicket::operator=(RoleLoopProbeTicket&&) noexcept = default;
RoleLoopProbeTicket::RoleLoopProbeTicket(std::shared_ptr<detail::RoleLoopProbeTicketLease> lease) noexcept
    : lease_(std::move(lease))
{
}

std::uint64_t RoleLoopProbeTicket::generation() const noexcept
{
    return lease_ ? lease_->state->generation : 0;
}

RoleLoopProbeKey RoleLoopProbeTicket::key() const
{
    return lease_ ? lease_->state->key : RoleLoopProbeKey {};
}

// ---- the coordinator -----------------------------------------------------------------------------------------------------------------

RoleLoopProbeCoordinator::RoleLoopProbeCoordinator(
    const ProviderCatalogService& catalog, RoleLoopProbeRunner& runner, RoleLoopProbeStore& store, RoleLoopProbeCoordinatorConfig config)
    : core_(std::make_shared<detail::RoleLoopProbeCoordinatorCore>(catalog, runner, store, std::move(config)))
{
}

RoleLoopProbeCoordinator::~RoleLoopProbeCoordinator()
{
    // Retires what is left and asks it to stop; it does not wait. Handles that outlive the coordinator find a closed core and touch nothing.
    core_->shutdown();
}

RoleLoopProbeTicket RoleLoopProbeCoordinator::accept(const RoleLoopProbeRequest& request, std::stop_token external)
{
    return RoleLoopProbeTicket(std::make_shared<detail::RoleLoopProbeTicketLease>(core_->accept(request, std::move(external))));
}

RoleLoopProbeRunReport RoleLoopProbeCoordinator::run(RoleLoopProbeTicket& ticket)
{
    if (!ticket.lease_) return RoleLoopProbeRunReport {};
    return core_->run(ticket.lease_->state);
}

bool RoleLoopProbeCoordinator::cancel(RoleLoopProbeTicket& ticket)
{
    if (!ticket.lease_) return false;
    return core_->cancel(ticket.lease_->state, RoleLoopProbeRunStatus::Abandoned);
}

} // namespace ai::application
