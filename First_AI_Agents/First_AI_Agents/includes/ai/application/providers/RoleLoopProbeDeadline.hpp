#pragma once

#include "ai/application/providers/RoleLoopProbeRunner.hpp"

#include <atomic>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>

namespace ai::application {

/**
 * R1-B/C 3d.1: the DEADLINE and CANCELLATION layer of one role-loop check. It owns the monotonic clock reading, the absolute deadline and the
 * stop forwarding; RoleLoopProbeRunner stays synchronous and asks it (IRoleLoopProbeInterruption) wherever it looks at a stop.
 *
 * ---- what is fixed, and when ------------------------------------------------------------------------------------------------------------
 * The object is created at ACCEPTANCE of the request - on the caller's thread, before any worker thread starts and before any queue wait. The
 * deadline is `clock.now() + budget` taken right there (production: steady_clock, kRoleLoopProbeDeadline = 180 s) and never moves. It covers
 * everything that follows: the catalog read, the factory, the wait for a local request slot, both turns. The per-turn timeout of the plan keeps
 * its own meaning (provider.timeout) and is not replaced by this.
 *
 * ---- who decides (one fixed answer) -----------------------------------------------------------------------------------------------------
 * check() reads the clock NOW and answers; a late or missing watchdog changes nothing about the answer, only about how quickly a blocked call
 * is woken. The rule, evaluated in this order and LATCHED at the first non-None answer (a run never reports two reasons):
 *   1. an external stop whose moment, recorded by the stop forwarding with the same clock, is strictly before the deadline -> Cancelled;
 *   2. otherwise, now >= deadline (or an external stop recorded at/after the deadline)                                  -> TimedOut;
 *   3. otherwise None.
 * So an external stop that came first stays Cancelled even if it is evaluated after the deadline, and an expired request is TimedOut even
 * if the watchdog has not fired yet. The boundary instant itself (stop recorded == deadline) is already "expired".
 *
 * accept() takes the same decision ONCE MORE at the very end of a run (after the runner read the gates), in the same critical section that closes the
 * state: it latches the reason if there is one, otherwise it latches "accepted". After that nothing changes: check() answers None, a late
 * watchdog and a late external stop neither latch a reason nor set the token, and the result that was returned stands.
 *
 * ---- the watchdog ---------------------------------------------------------------------------------------------------------------------
 * A timer (production: one std::thread with an INTERRUPTIBLE wait) calls onTimer() at the deadline: it asks check() and, if the run must end,
 * requests stop on an internal stop_source. token() is that source's token: it trips on the external stop (forwarded through a stop_callback)
 * and on the deadline, independent of any UI loop, and it is the token the runner hands to the adapter. The destructor deregisters the
 * callback, then disarms the timer: the wait is woken at once (it never waits out the remaining time), the thread is joined, no lock is held
 * while stop is requested or the thread is joined, and no callback runs after the destructor returned. A timer that cannot start (thread
 * creation failed) is tolerated: the deadline is still enforced by the clock reads in the runner and by the session barrier
 * (ProviderAgentSessionRequest::deadlineExpired); watchdogRunning() says so.
 *
 * Cancellation of a send that is already in flight stays cooperative (the transport polls its cancellation callback): this layer gives no
 * upper bound on how fast the thread returns once the transport is inside a call.
 *
 * The clock and the timer are injectable for tests (a custom clock needs a custom timer: the production timer waits on steady_clock).
 */

class IRoleLoopProbeClock {
public:
    virtual ~IRoleLoopProbeClock() = default;
    [[nodiscard]] virtual std::chrono::steady_clock::time_point now() const noexcept = 0;
};

class IRoleLoopProbeTimer {
public:
    virtual ~IRoleLoopProbeTimer() = default;

    // Starts the wait and returns at once. When `deadline` is reached (and disarm() has not been called) `onExpire` runs ONCE in the timer's own
    // context. Returns false when the timer could not be started (nothing will run).
    [[nodiscard]] virtual bool arm(std::chrono::steady_clock::time_point deadline, std::function<void()> onExpire) noexcept = 0;

    // Idempotent. Wakes the wait, waits only for a callback that is already running, and returns: afterwards no callback is running and none
    // will start. Never waits for the remaining time. Must not be called from inside `onExpire`.
    virtual void disarm() noexcept = 0;
};

[[nodiscard]] std::shared_ptr<const IRoleLoopProbeClock> steadyRoleLoopProbeClock();
[[nodiscard]] std::shared_ptr<IRoleLoopProbeTimer> makeSteadyRoleLoopProbeTimer();

struct RoleLoopProbeDeadlineConfig {
    // Production keeps the default: fixed, 180 s from acceptance. A different value exists for tests only.
    std::chrono::milliseconds budget {kRoleLoopProbeDeadline};
    std::shared_ptr<const IRoleLoopProbeClock> clock;   // null: the steady clock
    std::shared_ptr<IRoleLoopProbeTimer> timer;         // null: the production timer (one interruptible thread)
};

class RoleLoopProbeDeadline final : public IRoleLoopProbeInterruption {
public:
    // Accepts the request NOW: fixes the deadline, forwards `external` and arms the timer. `external` may be a default token.
    explicit RoleLoopProbeDeadline(std::stop_token external, RoleLoopProbeDeadlineConfig config = {});
    ~RoleLoopProbeDeadline() override;

    RoleLoopProbeDeadline(const RoleLoopProbeDeadline&) = delete;
    RoleLoopProbeDeadline& operator=(const RoleLoopProbeDeadline&) = delete;
    RoleLoopProbeDeadline(RoleLoopProbeDeadline&&) = delete;
    RoleLoopProbeDeadline& operator=(RoleLoopProbeDeadline&&) = delete;

    // The token for the runner and the adapter: set by the external stop and by the deadline.
    [[nodiscard]] std::stop_token token() const noexcept { return internal_.get_token(); }

    [[nodiscard]] Reason check() noexcept override;
    [[nodiscard]] Reason accept() noexcept override;
    [[nodiscard]] bool accepted() const noexcept;

    // Ends the watchdog NOW, independent of the lifetime of this object: deregisters the external-stop forwarding and disarms the timer (the
    // watchdog thread is joined; no callback runs afterwards). Idempotent; the destructor does the same. The decision itself (check(), accept())
    // keeps working from the clock and the latched state; only the signals stop. Not to be called from inside a timer or stop callback.
    void end() noexcept;

    [[nodiscard]] std::chrono::steady_clock::time_point deadline() const noexcept { return deadline_; }
    [[nodiscard]] bool watchdogRunning() const noexcept { return watchdogRunning_; }

private:
    void onExternalStop() noexcept;
    void onTimer() noexcept;
    // Caller holds mutex_. Reads the clock, the recorded external stop and the state in ONE step and closes the state (see the class comment).
    [[nodiscard]] std::uint8_t decideLocked(bool accepting) noexcept;

    // ONE short critical section protects externalStopAt_ and latched_. Inside it: the recording of an external stop (with the clock read at that
    // moment), the clock read of a decision and the latching of its result. request_stop() on the internal source, the timer's join and every
    // callback into the caller are OUTSIDE it. Lock order: this mutex, then whatever the injected clock takes (the clock must not call back).
    mutable std::mutex mutex_;
    std::shared_ptr<const IRoleLoopProbeClock> clock_;
    std::shared_ptr<IRoleLoopProbeTimer> timer_;
    std::chrono::steady_clock::time_point deadline_;
    std::stop_source internal_;
    // The moment of the first external stop (steady_clock ticks), or the sentinel below.
    std::chrono::steady_clock::rep externalStopAt_;
    // 0 none, 1 Cancelled, 2 TimedOut, 3 accepted (the run's end was taken over, see accept()): written once, under mutex_.
    std::uint8_t latched_ {0};
    bool watchdogRunning_ {false};
    std::atomic<bool> ended_ {false};
    std::optional<std::stop_callback<std::function<void()>>> externalCallback_;   // last: destroyed first
};

// One synchronous call: accepts the request now (deadline = now + 180 s), runs the runner under it and ends the watchdog before returning. A
// caller that must accept on one thread and run on another constructs RoleLoopProbeDeadline itself and calls
// runner.run(request, deadline.token(), &deadline) from the worker.
[[nodiscard]] RoleLoopProbeResult runRoleLoopProbeWithDeadline(
    RoleLoopProbeRunner& runner,
    const RoleLoopProbeRequest& request,
    std::stop_token external,
    RoleLoopProbeDeadlineConfig config = {});

} // namespace ai::application
