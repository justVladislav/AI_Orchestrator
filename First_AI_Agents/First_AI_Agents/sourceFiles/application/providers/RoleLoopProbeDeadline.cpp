#include "ai/application/providers/RoleLoopProbeDeadline.hpp"

#include <atomic>
#include <condition_variable>
#include <exception>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

namespace ai::application {

namespace {

constexpr std::chrono::steady_clock::rep kNoExternalStop = std::numeric_limits<std::chrono::steady_clock::rep>::min();
constexpr std::uint8_t kLatchedCancelled = 1;
constexpr std::uint8_t kLatchedTimedOut = 2;
constexpr std::uint8_t kLatchedAccepted = 3;

class SteadyClock final : public IRoleLoopProbeClock {
public:
    [[nodiscard]] std::chrono::steady_clock::time_point now() const noexcept override { return std::chrono::steady_clock::now(); }
};

// One thread with an interruptible wait. The state lock is held only to read / write the flag and to decide whether to fire; it is released
// before onExpire runs and before the thread is joined.
class SteadyTimer final : public IRoleLoopProbeTimer {
public:
    ~SteadyTimer() override { disarm(); }

    [[nodiscard]] bool arm(std::chrono::steady_clock::time_point deadline, std::function<void()> onExpire) noexcept override
    {
        try {
            if (thread_.joinable()) return false;
            thread_ = std::thread([this, deadline, callback = std::move(onExpire)] { wait(deadline, callback); });
            return true;
        } catch (...) {
            return false;
        }
    }

    void disarm() noexcept override
    {
        // The flag is set first and is atomic, so the wait ends at the latest at its deadline even if the lock below could not be taken. Taking
        // and releasing the lock after the store orders this with a waiter that has just evaluated its predicate: it is then already asleep (it
        // releases the lock only inside the wait) and the notification reaches it.
        cancelled_.store(true);
        try {
            const std::lock_guard<std::mutex> lock(mutex_);
        } catch (...) {
        }
        condition_.notify_all();
        if (thread_.joinable()) {
            try {
                thread_.join();
            } catch (...) {
                // The contract "no callback is running or will run afterwards" cannot be kept without the join, and leaving a joinable
                // thread (or detaching one that holds a pointer to the caller) would break it silently. Fail fast instead.
                std::terminate();
            }
        }
    }

private:
    void wait(std::chrono::steady_clock::time_point deadline, const std::function<void()>& onExpire)
    {
        bool fire = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait_until(lock, deadline, [this] { return cancelled_.load(); });
            fire = !cancelled_.load() && std::chrono::steady_clock::now() >= deadline;
        }
        if (fire && onExpire) {
            try {
                onExpire();
            } catch (...) {
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable condition_;
    std::atomic<bool> cancelled_ {false};
    std::thread thread_;
};

IRoleLoopProbeInterruption::Reason reasonOf(std::uint8_t latched) noexcept
{
    using Reason = IRoleLoopProbeInterruption::Reason;
    if (latched == kLatchedCancelled) return Reason::Cancelled;
    if (latched == kLatchedTimedOut) return Reason::TimedOut;
    return Reason::None;
}

} // namespace

std::shared_ptr<const IRoleLoopProbeClock> steadyRoleLoopProbeClock()
{
    return std::make_shared<SteadyClock>();
}

std::shared_ptr<IRoleLoopProbeTimer> makeSteadyRoleLoopProbeTimer()
{
    return std::make_shared<SteadyTimer>();
}

RoleLoopProbeDeadline::RoleLoopProbeDeadline(std::stop_token external, RoleLoopProbeDeadlineConfig config)
    : clock_(config.clock ? std::move(config.clock) : steadyRoleLoopProbeClock())
    , timer_(config.timer ? std::move(config.timer) : makeSteadyRoleLoopProbeTimer())
    , externalStopAt_(kNoExternalStop)
{
    // Acceptance: the deadline is fixed here, before the forwarding and the timer, and before anything else the run does.
    const std::chrono::milliseconds budget = config.budget < std::chrono::milliseconds::zero() ? std::chrono::milliseconds::zero() : config.budget;
    deadline_ = clock_->now() + budget;

    // An external stop that is ALREADY requested runs the callback inside this constructor and is recorded with the acceptance time.
    externalCallback_.emplace(std::move(external), std::function<void()> {[this] { onExternalStop(); }});
    watchdogRunning_ = timer_->arm(deadline_, [this] { onTimer(); });
}

RoleLoopProbeDeadline::~RoleLoopProbeDeadline()
{
    end();
}

void RoleLoopProbeDeadline::end() noexcept
{
    if (ended_.exchange(true)) return;
    // The callback first (a running one is waited for; it only touches members that are still alive), then the timer.
    externalCallback_.reset();
    if (timer_) timer_->disarm();
}

bool RoleLoopProbeDeadline::accepted() const noexcept
{
    const std::lock_guard<std::mutex> lock(mutex_);
    return latched_ == kLatchedAccepted;
}

void RoleLoopProbeDeadline::onExternalStop() noexcept
{
    bool trip = false;
    {
        // ONE critical section: the moment of the stop is recorded and judged against the deadline and the state in the same step in which the
        // run's acceptance reads them, so accept() can neither miss a stop that was recorded before it nor be overruled by one after it.
        const std::lock_guard<std::mutex> lock(mutex_);
        if (latched_ == 0 && externalStopAt_ == kNoExternalStop) externalStopAt_ = clock_->now().time_since_epoch().count();
        const std::uint8_t decided = decideLocked(false);
        trip = decided == kLatchedCancelled || decided == kLatchedTimedOut;
    }
    // After the end was accepted the stop is a late signal: it neither latches a reason nor sets the token. The request itself is outside the lock.
    if (trip) internal_.request_stop();
}

void RoleLoopProbeDeadline::onTimer() noexcept
{
    // The decision is the clock's, not the timer's: a timer that fires early (or never) cannot create or hide a reason, and one that was
    // delayed reads the clock inside the critical section, never an old value. After the accepted end it answers None and touches nothing.
    if (check() != Reason::None) internal_.request_stop();
}

std::uint8_t RoleLoopProbeDeadline::decideLocked(bool accepting) noexcept
{
    if (latched_ != 0) return latched_;

    const std::chrono::steady_clock::time_point now = clock_->now();
    std::uint8_t wanted = 0;
    if (externalStopAt_ != kNoExternalStop) {
        const std::chrono::steady_clock::time_point stoppedAt {std::chrono::steady_clock::duration {externalStopAt_}};
        wanted = stoppedAt < deadline_ ? kLatchedCancelled : kLatchedTimedOut;
    } else if (now >= deadline_) {
        wanted = kLatchedTimedOut;
    }
    if (wanted == 0) {
        if (!accepting) return 0;
        wanted = kLatchedAccepted;
    }
    latched_ = wanted;
    return wanted;
}

IRoleLoopProbeInterruption::Reason RoleLoopProbeDeadline::check() noexcept
{
    const std::lock_guard<std::mutex> lock(mutex_);
    return reasonOf(decideLocked(false));
}

IRoleLoopProbeInterruption::Reason RoleLoopProbeDeadline::accept() noexcept
{
    const std::lock_guard<std::mutex> lock(mutex_);
    return reasonOf(decideLocked(true));
}

RoleLoopProbeResult runRoleLoopProbeWithDeadline(
    RoleLoopProbeRunner& runner,
    const RoleLoopProbeRequest& request,
    std::stop_token external,
    RoleLoopProbeDeadlineConfig config)
{
    RoleLoopProbeDeadline deadline(std::move(external), std::move(config));
    return runner.run(request, deadline.token(), &deadline);
}

} // namespace ai::application
