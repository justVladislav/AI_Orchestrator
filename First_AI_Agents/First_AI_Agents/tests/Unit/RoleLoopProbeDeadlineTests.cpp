// R1-B/C 3d.1: contract tests of the deadline / cancellation layer of the role-loop probe (RoleLoopProbeDeadline) and of the way the runner and the
// OpenAI-compatible adapter use it.
//
// Part D1 tests the layer alone with a MANUAL clock and a MANUAL timer: the fixed deadline, the latched reason (an external stop recorded before the
// deadline stays Cancelled, an expired request is TimedOut even if the watchdog never fired), the boundary instant, a late / early / failed timer and the
// teardown. Part D2 drives the runner with a fake session over the real in-memory catalog: an expired request at the start, between the turns, before the
// session is begun, at the final status; an external stop that came first; a failed turn whose facts must survive; the end that the interruption itself
// caused (not a refusal of the model); a moved gate against an expired deadline; the barrier that reaches the session. Part D3 uses the REAL adapter
// (ValidateInApplication) behind the REAL admitting factory and a REAL request-slot registry: the barrier trips after the slot was granted and before the
// inner transport is entered, and while a request waits in the queue behind a held slot - the inner transport is never entered in either case. Part D4
// is a short production smoke (real clock, real watchdog thread) with generous bounds and no timing assertion.
//
// No file, no real network, no OS credential store, no Qt. The only real waiting is the registry's own bounded poll (at most one poll period in D3b)
// and the 2 s watchdog of D4, which the fake session waits on through its stop token (the 60 s cap there only fails the test). Exit codes: 0 all passed, 1 a check
// failed, 3 an exception escaped.

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"
#include "ai/application/providers/RoleLoopProbeDeadline.hpp"
#include "ai/http/IHttpClient.hpp"
#include "ai/http/RequestSlotRegistry.hpp"
#include "ai/http/SlotGatedHttpClient.hpp"
#include "ai/providers/CompatibleToolSchemaPolicy.hpp"
#include "ai/providers/ModelAdmittingAgentSessionFactory.hpp"
#include "ai/providers/OpenAICompatibleAgentSession.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace ai;
using namespace ai::application;
using namespace std::chrono_literals;
using providers::FailedTurnFacts;
using providers::IProviderAgentSession;
using providers::NextTurnToolPolicy;
using providers::ProviderAgentFinishReason;
using providers::ProviderAgentSessionRequest;
using providers::ProviderAgentTurnResponse;
using providers::TurnDispatch;
using TurnResult = common::Result<ProviderAgentTurnResponse>;
using Reason = IRoleLoopProbeInterruption::Reason;
using SteadyPoint = std::chrono::steady_clock::time_point;
using json = nlohmann::json;

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

template <typename T>
T must(const common::Result<T>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code);
    return result.value();
}

void mustVoid(const common::Result<void>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code);
}

// ---- manual clock and timer ----------------------------------------------------------------------------------------------------------
class ManualClock final : public IRoleLoopProbeClock {
public:
    ManualClock() : ticks_(std::chrono::duration_cast<std::chrono::steady_clock::duration>(1'000'000ms).count()) {}

    [[nodiscard]] SteadyPoint now() const noexcept override
    {
        if (onRead) onRead();
        if (forceExpired && forceExpired()) return forcedAt;
        return SteadyPoint {std::chrono::steady_clock::duration {ticks_.load()}};
    }
    void advance(std::chrono::milliseconds by) { ticks_ += std::chrono::duration_cast<std::chrono::steady_clock::duration>(by).count(); }
    // Moves the clock to `point` (also backwards: a latched reason must survive that).
    void setTo(SteadyPoint point) { ticks_ = point.time_since_epoch().count(); }
    [[nodiscard]] SteadyPoint plain() const noexcept { return SteadyPoint {std::chrono::steady_clock::duration {ticks_.load()}}; }

    // When set and true, now() reports `forcedAt` instead (a state-driven expiry: "the slot has just been granted").
    std::function<bool()> forceExpired;
    // Called at the start of every now(): lets a test act at the exact moment a decision reads the clock.
    std::function<void()> onRead;
    SteadyPoint forcedAt;

private:
    mutable std::atomic<std::chrono::steady_clock::rep> ticks_;
};

class ManualTimer final : public IRoleLoopProbeTimer {
public:
    bool canStart {true};
    int armCalls {0};
    int disarmCalls {0};
    int fires {0};
    SteadyPoint armedFor;

    [[nodiscard]] bool arm(SteadyPoint deadline, std::function<void()> onExpire) noexcept override
    {
        ++armCalls;
        if (!canStart) return false;
        armedFor = deadline;
        callback_ = std::move(onExpire);
        return true;
    }
    void disarm() noexcept override
    {
        ++disarmCalls;
        callback_ = nullptr;
    }
    // The timer's own context: runs the callback if the timer is still armed.
    void fire()
    {
        if (!callback_) return;
        ++fires;
        const auto callback = callback_;
        callback();
    }

private:
    std::function<void()> callback_;
};

// ---- the catalog and the fake session --------------------------------------------------------------------------------------------------
const std::string kMarker = formatRoleLoopProbeMarker(0x0123456789abcdefULL, 0xfedcba9876543210ULL);
const std::string kContent = std::string(kRoleLoopProbeContentPrefix) + kMarker;
const char* const kReadArguments = R"({"path":"probe/note.txt"})";
constexpr const char* kKey = "loopback:11434";

struct Catalog {
    InMemoryProviderRepository providers;
    InMemoryModelRepository models {providers};
    ProviderCatalogService service {providers, models};
    ProviderId localId;
    ModelId modelId;

    Catalog()
    {
        localId = must(service.createProvider({"local provider", "local", "http://127.0.0.1:11434/v1", true, std::nullopt}), "provider");
        CreateModelRequest request;
        request.providerId = localId;
        request.apiModelId = "qwen3:8b";
        request.displayName = "qwen3:8b";
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        modelId = must(service.createModel(request), "model");
        mustVoid(service.setModelAgentToolAdmission(modelId, true), "grant");
    }

    RoleLoopProbeRequest request() const
    {
        RoleLoopProbeRequest value;
        value.role = RoleLoopProbeRole::Planner;
        value.providerId = localId;
        value.modelId = modelId;
        value.marker = kMarker;
        value.roleTurnTimeout = 30'000ms;
        return value;
    }
};

std::string jsonString(const std::string& text) { return json(text).dump(); }

std::string plannerFinalText(const std::string& objective)
{
    const std::string task = std::string(R"J({"id":"t1","objective":)J") + jsonString(objective)
        + R"J(,"role":"worker","assigneeMemberId":"probe-worker","dependencies":[],"writePaths":[],"baselineRequiredReadPaths":[],)J"
        + R"J("proposedDependencyReadPaths":[],"referencePaths":[],"excludedPaths":[],"deferredPaths":[],"acceptanceCriteria":[],)J"
        + R"J("contextReferences":[],"requestedCapability":"inspect","acceptanceContract":{"schemaVersion":"execution-acceptance.v1",)J"
        + R"J("requirements":[{"id":"r1","description":"probe","requiredOutputs":[],"verificationKind":"inspect_paths",)J"
        + R"J("verificationProfileId":null,"verificationBuildProfileId":null,"verificationTargetId":null,"verificationArguments":[],)J"
        + R"J("required":true,"verificationBootstrapPending":false}]}})J";
    return std::string(R"J({"schemaVersion":"execution-manifest-draft.v1","coordinationTasks":[],"workTasks":[)J") + task
        + R"J(],"requestedMaxParallelism":1,"requestedTokenBudget":null,"requestedCostMicros":null,"bootstrapDeclaration":null})J";
}

AgentToolCall callOf(const std::string& id, const std::string& tool, const std::string& arguments)
{
    AgentToolCall call;
    call.callId = id;
    call.toolName = tool;
    call.argumentsJson = arguments;
    return call;
}

TurnResult answer(ProviderAgentFinishReason reason, std::vector<AgentToolCall> calls = {})
{
    ProviderAgentTurnResponse response;
    response.finishReason = reason;
    response.toolCalls = std::move(calls);
    response.dispatch = TurnDispatch::MaybeSent;
    response.usage.inputTokens = 10;
    response.usage.outputTokens = 5;
    response.usageExplicitlyReported = true;
    return TurnResult::ok(std::move(response));
}

TurnResult goodFirst() { return answer(ProviderAgentFinishReason::ToolUse, {callOf("call-1", kRoleLoopProbeReadToolName, kReadArguments)}); }
TurnResult goodSecond()
{
    return answer(ProviderAgentFinishReason::ToolUse, {callOf("call-2", "submit_execution_manifest_draft", plannerFinalText(kContent))});
}
TurnResult failureOf(const std::string& code) { return TurnResult::failure({code, "text that must not travel"}); }

using TurnScript = std::function<TurnResult(std::stop_token)>;

struct FakeState {
    int created {0};
    int begins {0};
    int submits {0};
    std::vector<ProviderAgentSessionRequest> begun;
    TurnScript first = [](std::stop_token) { return goodFirst(); };
    TurnScript second = [](std::stop_token) { return goodSecond(); };
    std::optional<FailedTurnFacts> factsToLeave;
};

class FakeSession final : public IProviderAgentSession {
public:
    explicit FakeSession(FakeState& state) : state_(state) { ++state_.created; }

    TurnResult beginSession(const ProviderAgentSessionRequest& request, std::stop_token stop) override
    {
        ++state_.begins;
        state_.begun.push_back(request);
        pending_ = state_.factsToLeave;
        return state_.first(std::move(stop));
    }
    TurnResult submitToolResults(std::vector<AgentToolResult>, std::stop_token stop, std::optional<NextTurnToolPolicy>) override
    {
        ++state_.submits;
        pending_ = state_.factsToLeave;
        return state_.second(std::move(stop));
    }
    FailedTurnFacts takeFailedTurnFacts() noexcept override
    {
        const FailedTurnFacts taken = pending_.value_or(FailedTurnFacts {});
        pending_.reset();
        return taken;
    }

private:
    FakeState& state_;
    std::optional<FailedTurnFacts> pending_;
};

class FakeFactory final : public providers::IProviderAgentSessionFactory {
public:
    explicit FakeFactory(FakeState& state) : state_(state) {}
    int calls {0};
    std::function<void()> onCreate;

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(const ProviderId&, const std::string&) override
    {
        ++calls;
        if (onCreate) onCreate();
        return common::Result<std::unique_ptr<IProviderAgentSession>>::ok(std::make_unique<FakeSession>(state_));
    }

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(
        const ProviderId& providerId, const std::string& kind, const providers::AgentSessionModelRef&) override
    {
        return createSession(providerId, kind);
    }

private:
    FakeState& state_;
};

FailedTurnFacts schemaFacts(bool secondTurn)
{
    FailedTurnFacts facts;
    facts.dispatch = TurnDispatch::MaybeSent;
    models::TokenUsage reported;
    reported.inputTokens = 12;
    reported.outputTokens = 3;
    facts.reportedUsage = reported;
    facts.diagnostic.available = true;
    facts.diagnostic.turnIndex = secondTurn ? 1 : 0;
    facts.diagnostic.afterToolResult = secondTurn;
    return facts;
}

struct World {
    Catalog catalog;
    FakeState state;
    FakeFactory factory {state};
    RoleLoopProbeRunner runner {catalog.service, factory};
    std::shared_ptr<ManualClock> clock {std::make_shared<ManualClock>()};
    std::shared_ptr<ManualTimer> timer {std::make_shared<ManualTimer>()};
    std::stop_source external;

    // ACCEPTANCE: the deadline is fixed here, at the clock's current reading.
    std::unique_ptr<RoleLoopProbeDeadline> accept(std::chrono::milliseconds budget = kRoleLoopProbeDeadline)
    {
        RoleLoopProbeDeadlineConfig config;
        config.budget = budget;
        config.clock = clock;
        config.timer = timer;
        return std::make_unique<RoleLoopProbeDeadline>(external.get_token(), std::move(config));
    }
    RoleLoopProbeResult run(RoleLoopProbeDeadline& deadline) { return runner.run(catalog.request(), deadline.token(), &deadline); }
    void pastDeadline() { clock->advance(kRoleLoopProbeDeadline + 1ms); }
    void touchModel() { mustVoid(catalog.service.setModelEnabled(catalog.modelId, true), "touch model"); }
};

// =====================================================================================================================================
// D1: the layer alone
// =====================================================================================================================================
void layerTests()
{
    {   // the deadline is fixed at acceptance and is 180 s by default
        auto clock = std::make_shared<ManualClock>();
        const SteadyPoint accepted = clock->plain();
        auto timer = std::make_shared<ManualTimer>();
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline deadline(std::stop_token {}, config);
        check(deadline.deadline() == accepted + 180'000ms, "D1: the deadline is acceptance + 180 s");
        check(timer->armCalls == 1 && timer->armedFor == deadline.deadline() && deadline.watchdogRunning(), "D1: the timer is armed once, for exactly that instant");
        clock->advance(60'000ms);
        check(deadline.deadline() == accepted + 180'000ms, "D1: the deadline never moves");
        check(deadline.check() == Reason::None, "D1: before the deadline: None");
        check(!deadline.token().stop_requested(), "D1: and the token is not set");
        clock->setTo(deadline.deadline() - 1ms);
        check(deadline.check() == Reason::None, "D1: one millisecond before: None");
        clock->setTo(deadline.deadline());
        check(deadline.check() == Reason::TimedOut, "D1: AT the deadline: TimedOut (the boundary is expired)");
        check(!deadline.token().stop_requested(), "D1: a watchdog that never fired leaves the token alone, the answer is the clock's");
        clock->setTo(accepted);
        check(deadline.check() == Reason::TimedOut, "D1: the first reason is latched even if the clock reads earlier later");
        timer->fire();
        check(deadline.token().stop_requested(), "D1: a late watchdog still trips the token");
    }
    {   // an external stop before the deadline is Cancelled, also when it is looked at after the deadline
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        std::stop_source external;
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline deadline(external.get_token(), config);
        clock->advance(10'000ms);
        external.request_stop();
        check(deadline.token().stop_requested(), "D1: the external stop is forwarded to the token");
        clock->advance(500'000ms);
        check(deadline.check() == Reason::Cancelled, "D1: a stop recorded before the deadline stays Cancelled although the clock is past it");
        check(deadline.check() == Reason::Cancelled, "D1: and stays");
    }
    {   // the boundary of the external stop itself
        for (const auto offset : {-1ms, 0ms, 1ms}) {
            auto clock = std::make_shared<ManualClock>();
            auto timer = std::make_shared<ManualTimer>();
            std::stop_source external;
            RoleLoopProbeDeadlineConfig config;
            config.clock = clock;
            config.timer = timer;
            RoleLoopProbeDeadline deadline(external.get_token(), config);
            clock->setTo(deadline.deadline() + offset);
            external.request_stop();
            clock->advance(1'000ms);
            const Reason expected = offset < 0ms ? Reason::Cancelled : Reason::TimedOut;
            check(deadline.check() == expected, "D1: an external stop " + std::to_string(offset.count()) + " ms from the deadline: "
                    + (expected == Reason::Cancelled ? "Cancelled" : "TimedOut"));
        }
    }
    {   // an external stop that was already requested at acceptance
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        std::stop_source external;
        external.request_stop();
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline deadline(external.get_token(), config);
        check(deadline.token().stop_requested() && deadline.check() == Reason::Cancelled, "D1: a stop already requested at acceptance is Cancelled");
        config.budget = 0ms;
        RoleLoopProbeDeadline zero(external.get_token(), config);
        check(zero.check() == Reason::TimedOut, "D1: with an expired deadline at acceptance the same stop is already at the boundary: TimedOut");
        config.budget = -5ms;
        RoleLoopProbeDeadline negative(std::stop_token {}, config);
        check(negative.deadline() == clock->plain() && negative.check() == Reason::TimedOut, "D1: a negative budget is clamped to zero");
    }
    {   // a timer that fires early cannot create a reason
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline deadline(std::stop_token {}, config);
        timer->fire();
        check(!deadline.token().stop_requested() && deadline.check() == Reason::None, "D1: a timer that fires early changes nothing");
        clock->advance(180'000ms);
        timer->fire();
        check(deadline.token().stop_requested() && deadline.check() == Reason::TimedOut, "D1: the timer at the deadline trips the token and the reason is TimedOut");
    }
    {   // a timer that cannot start is tolerated
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        timer->canStart = false;
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline deadline(std::stop_token {}, config);
        check(!deadline.watchdogRunning() && deadline.check() == Reason::None, "D1: a timer that did not start: reported, nothing else changes");
        clock->advance(180'000ms);
        check(deadline.check() == Reason::TimedOut, "D1: the deadline is still enforced by the clock read");
    }
    {   // the teardown: callback deregistered, timer disarmed, nothing runs afterwards
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        std::stop_source external;
        {
            RoleLoopProbeDeadlineConfig config;
            config.clock = clock;
            config.timer = timer;
            RoleLoopProbeDeadline deadline(external.get_token(), config);
        }
        check(timer->disarmCalls == 1, "D1: the destructor disarms the timer");
        timer->fire();
        external.request_stop();
        check(timer->fires == 0 && external.stop_requested(), "D1: after the destructor neither the timer nor the external stop reaches the object");
    }
    {   // accept(): the end is taken over once; afterwards every signal is late
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        std::stop_source external;
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline deadline(external.get_token(), config);
        clock->advance(10'000ms);
        check(deadline.accept() == Reason::None && deadline.accepted(), "D1: accept() before the deadline and without a stop -> None, the state is closed");
        clock->setTo(deadline.deadline() + 5'000ms);
        check(deadline.check() == Reason::None && deadline.accept() == Reason::None, "D1: after the acceptance an expired clock is ignored (check and a second accept)");
        timer->fire();
        check(!deadline.token().stop_requested(), "D1: a late watchdog does not set the token");
        external.request_stop();
        check(!deadline.token().stop_requested() && deadline.check() == Reason::None, "D1: a late external stop does not set the token and latches nothing");
    }
    {   // accept() at / after the deadline, and with an earlier stop
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline atBoundary(std::stop_token {}, config);
        clock->setTo(atBoundary.deadline());
        check(atBoundary.accept() == Reason::TimedOut && !atBoundary.accepted(), "D1: accept() AT the deadline -> TimedOut, not accepted");
        RoleLoopProbeDeadline justBefore(std::stop_token {}, config);
        clock->setTo(justBefore.deadline() - 1ms);
        check(justBefore.accept() == Reason::None && justBefore.accepted(), "D1: accept() one millisecond before the deadline -> accepted");

        auto clock2 = std::make_shared<ManualClock>();
        std::stop_source external;
        config.clock = clock2;
        RoleLoopProbeDeadline stopped(external.get_token(), config);
        clock2->advance(1'000ms);
        external.request_stop();
        clock2->advance(500'000ms);
        check(stopped.accept() == Reason::Cancelled && !stopped.accepted(), "D1: accept() after a stop recorded before the deadline -> Cancelled even if the clock is past it");
    }
    {   // a reason latched by the watchdog before the acceptance wins over it
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline deadline(std::stop_token {}, config);
        clock->advance(180'000ms);
        timer->fire();
        clock->setTo(deadline.deadline() - 100'000ms);   // even a clock that reads earlier afterwards
        check(deadline.accept() == Reason::TimedOut && deadline.token().stop_requested(), "D1: a deadline latched by the watchdog before the acceptance is kept by accept()");
    }
    {   // a signal that arrives WHILE the acceptance reads the clock is serialized after it: ignored, never mixed into a stale decision
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        std::stop_source external;
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline deadline(external.get_token(), config);
        std::atomic<bool> started {false};
        std::thread lateStop;
        std::thread lateWatchdog;
        clock->onRead = [&] {
            if (started.exchange(true)) return;   // only the acceptance's own read starts the two signals
            lateStop = std::thread([&] { external.request_stop(); });
            lateWatchdog = std::thread([&] { timer->fire(); });
        };
        const Reason decided = deadline.accept();
        lateStop.join();
        lateWatchdog.join();
        clock->onRead = nullptr;
        check(decided == Reason::None && deadline.accepted(), "D1: an acceptance that is in its critical section is not overruled by a stop that starts meanwhile");
        check(!deadline.token().stop_requested() && deadline.check() == Reason::None, "D1: that stop and that watchdog were serialized after it: no reason, no token");
    }
    {   // the mirror: a stop recorded before the acceptance's critical section is never missed
        auto clock = std::make_shared<ManualClock>();
        auto timer = std::make_shared<ManualTimer>();
        std::stop_source external;
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        RoleLoopProbeDeadline deadline(external.get_token(), config);
        clock->advance(1'000ms);
        external.request_stop();
        check(deadline.accept() == Reason::Cancelled && !deadline.accepted() && deadline.token().stop_requested(),
            "D1: a stop recorded just before accept() is read by it: Cancelled, never 'accepted'");
    }
}

// =====================================================================================================================================
// D2: the runner under the layer (fake session)
// =====================================================================================================================================
void runnerTests()
{
    {   // expired before anything was read
        World world;
        auto deadline = world.accept(0ms);
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::TimedOut && result.code.empty() && !result.overriddenOutcome.has_value(), "D2: an expired request at the start -> TimedOut");
        check(world.factory.calls == 0 && world.state.created == 0 && !result.turns[0].attempted, "D2: and nothing was read, created or sent");
    }
    {   // a deadline that passes while the session is created, with a watchdog that never fires
        World world;
        auto deadline = world.accept();
        world.factory.onCreate = [&] { world.pastDeadline(); };
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::TimedOut && world.state.created == 1 && world.state.begins == 0,
            "D2: the clock is read before the first turn: an expired request is never begun");
        check(world.timer->fires == 0 && !deadline->token().stop_requested(), "D2: although the watchdog never fired");
    }
    {   // a late timer between the turns: the second turn is never sent, the first turn's facts are kept
        World world;
        auto deadline = world.accept();
        world.state.first = [&](std::stop_token) {
            world.pastDeadline();
            return goodFirst();
        };
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::TimedOut && world.state.submits == 0 && !result.turns[1].attempted, "D2: a late timer between the turns -> TimedOut, no second turn");
        check(result.firstTurn == RoleLoopFirstTurnKind::Accepted && result.turns[0].attempted && result.turns[0].usage.has_value()
                && result.turns[0].usage->inputTokens == 10 && result.turns[0].dispatch == TurnDispatch::MaybeSent,
            "D2: the first turn's evaluation, dispatch and usage are kept");
        check(!result.overriddenOutcome.has_value(), "D2: the interruption's own end is not recorded as a replaced end");
    }
    {   // an expiry that is only seen at the final status: no late Verified
        World world;
        auto deadline = world.accept();
        world.state.second = [&](std::stop_token) {
            world.pastDeadline();
            return goodSecond();
        };
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::TimedOut && !result.verified(), "D2: a right final reply that arrives after the deadline is TimedOut, never Verified");
        check(result.overriddenOutcome == RoleLoopProbeOutcome::Verified && result.final == RoleLoopFinalKind::FieldsMatch && result.turns[1].usage.has_value(),
            "D2: the replaced Verified, the evaluation and the usage stay visible");
    }
    {   // a completion accepted before the deadline is not touched by anything that comes later
        World world;
        auto deadline = world.accept();
        const auto result = world.run(*deadline);
        check(result.verified() && !result.overriddenOutcome.has_value(), "D2: an end decided before the deadline is Verified");
        check(deadline->accepted(), "D2: the end was ACCEPTED by the layer (the state is closed)");
        check(world.state.begun.size() == 1 && world.state.begun[0].deadlineExpired, "D2: the session got the barrier");
        if (world.state.begun.size() == 1 && world.state.begun[0].deadlineExpired) {
            world.pastDeadline();
            check(!world.state.begun[0].deadlineExpired(), "D2: after the accepted end even an expired clock does not trip the barrier any more");
        }
        world.timer->fire();   // a watchdog that comes after the accepted end
        world.external.request_stop();   // and an external stop after it
        check(!deadline->token().stop_requested() && deadline->check() == Reason::None && deadline->accepted(),
            "D2: a late watchdog and a late external stop neither set the token nor latch a reason after the accepted end");
        check(result.verified(), "D2: and the returned result stands");
        deadline.reset();
        check(world.timer->disarmCalls == 1 && world.timer->armCalls == 1, "D2: the watchdog was armed once and ended once");
    }
    {   // the race at the very end: the deadline is reached while finish() reads the gates, before the end is accepted
        World world;
        auto deadline = world.accept();
        int reads = 1;   // finish() reads the clock once (check) before the gates, then accept() reads it again after them
        world.state.second = [&](std::stop_token) {
            world.clock->forcedAt = deadline->deadline() + 1ms;
            world.clock->forceExpired = [&reads] { return reads-- <= 0; };
            return goodSecond();
        };
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::TimedOut && !result.verified(), "D2: an expiry between the first read and the acceptance is TimedOut, never Verified");
        check(result.overriddenOutcome == RoleLoopProbeOutcome::Verified && result.final == RoleLoopFinalKind::FieldsMatch && result.turns[1].usage.has_value(),
            "D2: with the replaced Verified, the evaluation and the usage kept");
        check(!deadline->accepted() && deadline->check() == Reason::TimedOut, "D2: the latched reason is the deadline's, not 'accepted'");
    }
    {   // the mirror: the same read order with no expiry is accepted, and the clock that passes the deadline afterwards changes nothing
        World world;
        auto deadline = world.accept();
        const auto result = world.run(*deadline);
        world.pastDeadline();
        check(result.verified() && deadline->accepted() && deadline->check() == Reason::None, "D2: accepted before the deadline stays accepted when the clock passes it later");
    }
    {   // an external stop that arrives after a moved gate was read but before the acceptance: Cancelled outranks ConfigChanged
        World world;
        auto deadline = world.accept();
        world.state.second = [&](std::stop_token) {
            world.touchModel();   // a gate moves in the second turn
            world.clock->advance(1'000ms);
            world.external.request_stop();   // and the stop is recorded before the deadline
            return goodSecond();
        };
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::Cancelled && result.overriddenOutcome == RoleLoopProbeOutcome::Verified,
            "D2: a stop recorded before the deadline outranks a moved gate, the replaced end stays visible");
    }
    {   // without a layer the session gets no barrier (ordinary behaviour is unchanged)
        World world;
        std::stop_source none;
        const auto result = world.runner.run(world.catalog.request(), none.get_token());
        check(result.verified() && world.state.begun.size() == 1 && !world.state.begun[0].deadlineExpired, "D2: no layer -> no barrier, same result as before");
    }
    {   // an external stop that came first stays Cancelled although the clock passed the deadline afterwards
        World world;
        auto deadline = world.accept();
        world.state.first = [&](std::stop_token) {
            world.clock->advance(5'000ms);
            world.external.request_stop();
            world.pastDeadline();
            return goodFirst();
        };
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::Cancelled && world.state.submits == 0, "D2: an external stop recorded before the deadline stays Cancelled");
        check(deadline->check() == Reason::Cancelled && !result.overriddenOutcome.has_value(), "D2: one latched reason, nothing replaced");
    }
    {   // the same with a failed turn: the cause and the facts are kept
        World world;
        auto deadline = world.accept();
        world.state.factsToLeave = schemaFacts(false);
        world.state.first = [&](std::stop_token) {
            world.external.request_stop();
            world.pastDeadline();
            return failureOf("agent_session.arguments_schema_mismatch");
        };
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::Cancelled && result.overriddenOutcome == RoleLoopProbeOutcome::TurnFailed
                && result.overriddenCode == "agent_session.arguments_schema_mismatch",
            "D2: an early external stop over a failed turn: Cancelled, the failure stays visible");
        check(result.turns[0].dispatch == TurnDispatch::MaybeSent && result.turns[0].usage.has_value() && result.diagnostic.available,
            "D2: with the dispatch, the usage and the diagnostic of that turn");
    }
    {   // the boundary of an external stop through the whole stack
        for (const bool atDeadline : {false, true}) {
            World world;
            auto deadline = world.accept();
            world.state.first = [&](std::stop_token) {
                world.clock->setTo(deadline->deadline() - (atDeadline ? 0ms : 1ms));
                world.external.request_stop();
                return goodFirst();
            };
            const auto result = world.run(*deadline);
            check(result.outcome == (atDeadline ? RoleLoopProbeOutcome::TimedOut : RoleLoopProbeOutcome::Cancelled),
                atDeadline ? "D2: an external stop AT the deadline -> TimedOut" : "D2: an external stop 1 ms before the deadline -> Cancelled");
        }
    }
    {   // an external stop after the deadline
        World world;
        auto deadline = world.accept();
        world.state.first = [&](std::stop_token) {
            world.pastDeadline();
            world.external.request_stop();
            return goodFirst();
        };
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::TimedOut, "D2: an external stop after the deadline -> TimedOut");
    }
    {   // a failed turn whose facts must survive the deadline
        World world;
        auto deadline = world.accept();
        world.state.factsToLeave = schemaFacts(true);
        world.state.second = [&](std::stop_token) {
            world.pastDeadline();
            return failureOf("agent_session.arguments_schema_mismatch");
        };
        const auto result = world.run(*deadline);
        check(result.outcome == RoleLoopProbeOutcome::TimedOut && result.overriddenOutcome == RoleLoopProbeOutcome::TurnFailed
                && result.overriddenCode == "agent_session.arguments_schema_mismatch",
            "D2: a real refusal of a turn that ends after the deadline: TimedOut, the refusal and its code stay");
        check(result.turns[1].dispatch == TurnDispatch::MaybeSent && result.turns[1].usage.has_value() && result.turns[1].usage->inputTokens == 12
                && result.diagnostic.available && result.diagnostic.turnIndex == 1 && result.firstTurn == RoleLoopFirstTurnKind::Accepted,
            "D2: the dispatch, the usage, the diagnostic and the first turn are kept");
    }
    {   // the end that the interruption caused itself is not the model's refusal
        World cancelled;
        auto first = cancelled.accept();
        cancelled.state.first = [&](std::stop_token) {
            cancelled.pastDeadline();
            return failureOf("provider.cancelled");
        };
        const auto a = cancelled.run(*first);
        check(a.outcome == RoleLoopProbeOutcome::TimedOut && !a.overriddenOutcome.has_value(), "D2: provider.cancelled caused by our own barrier is not recorded as a refusal");
        World stopped;
        auto second = stopped.accept();
        stopped.state.first = [&](std::stop_token) {
            stopped.pastDeadline();
            return answer(ProviderAgentFinishReason::StopRequested);
        };
        const auto b = stopped.run(*second);
        check(b.outcome == RoleLoopProbeOutcome::TimedOut && !b.overriddenOutcome.has_value() && b.turns[0].usage.has_value(),
            "D2: a StopRequested reply under the deadline is TimedOut with its usage and no replaced end");
    }
    {   // the real watchdog path of the layer: the timer trips the token, the session sees it
        World world;
        auto deadline = world.accept();
        bool sawStop = false;
        world.state.first = [&](std::stop_token stop) {
            world.pastDeadline();
            world.timer->fire();
            sawStop = stop.stop_requested();
            return sawStop ? answer(ProviderAgentFinishReason::StopRequested) : goodFirst();
        };
        const auto result = world.run(*deadline);
        check(sawStop && result.outcome == RoleLoopProbeOutcome::TimedOut && world.timer->fires == 1, "D2: the watchdog trips the very token the session was given");
    }
    {   // a moved gate: before the deadline it is ConfigChanged, after it TimedOut with the gate visible
        World early;
        auto first = early.accept();
        early.state.first = [&](std::stop_token) {
            early.touchModel();
            return goodFirst();
        };
        const auto a = early.run(*first);
        check(a.outcome == RoleLoopProbeOutcome::ConfigChanged && early.state.submits == 0, "D2: an edit before the deadline -> ConfigChanged");
        World late;
        auto second = late.accept();
        late.state.first = [&](std::stop_token) {
            late.touchModel();
            late.pastDeadline();
            return goodFirst();
        };
        const auto b = late.run(*second);
        check(b.outcome == RoleLoopProbeOutcome::TimedOut && b.overriddenOutcome == RoleLoopProbeOutcome::ConfigChanged, "D2: the same edit with an expired deadline -> TimedOut, the edit stays visible");
    }
}

// =====================================================================================================================================
// D3: the barrier through the REAL adapter, the REAL admitting factory and a REAL request-slot registry
// =====================================================================================================================================
class CountingHttp final : public http::IHttpClient {
public:
    std::atomic<int> sends {0};
    http::HttpResponse send(const http::HttpRequest&) override
    {
        ++sends;
        http::HttpResponse refused;
        refused.errorMessage = "unexpected send";
        refused.transportFailure = http::TransportFailure::Other;
        return refused;
    }
};

class GatedTransportFactory final : public providers::IProviderAgentSessionFactory {
public:
    GatedTransportFactory(std::shared_ptr<http::IHttpClient> inner, std::shared_ptr<http::RequestSlotRegistry> registry)
        : inner_(std::move(inner)), registry_(std::move(registry))
    {
    }
    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(const ProviderId&, const std::string& kind) override
    {
        auto gated = std::make_shared<http::SlotGatedHttpClient>(inner_, registry_, kKey);
        return common::Result<std::unique_ptr<IProviderAgentSession>>::ok(std::make_unique<providers::OpenAICompatibleAgentSession>(
            kind, "http://127.0.0.1:11434/v1/chat/completions", std::nullopt, gated, providers::CompatibleToolSchemaPolicy::ValidateInApplication));
    }

private:
    std::shared_ptr<http::IHttpClient> inner_;
    std::shared_ptr<http::RequestSlotRegistry> registry_;
};

struct GatedWorld {
    Catalog catalog;
    std::shared_ptr<CountingHttp> http {std::make_shared<CountingHttp>()};
    std::shared_ptr<http::RequestSlotRegistry> registry {std::make_shared<http::RequestSlotRegistry>()};
    std::unique_ptr<providers::ModelAdmittingAgentSessionFactory> factory;
    std::unique_ptr<RoleLoopProbeRunner> runner;
    std::shared_ptr<ManualClock> clock {std::make_shared<ManualClock>()};
    std::shared_ptr<ManualTimer> timer {std::make_shared<ManualTimer>()};

    GatedWorld()
    {
        registry->publishPolicy({{kKey, 1u}});
        factory = std::make_unique<providers::ModelAdmittingAgentSessionFactory>(
            std::make_unique<GatedTransportFactory>(http, registry), catalog.service);
        runner = std::make_unique<RoleLoopProbeRunner>(catalog.service, *factory);
    }
    std::unique_ptr<RoleLoopProbeDeadline> accept()
    {
        RoleLoopProbeDeadlineConfig config;
        config.clock = clock;
        config.timer = timer;
        auto deadline = std::make_unique<RoleLoopProbeDeadline>(std::stop_token {}, std::move(config));
        clock->forcedAt = deadline->deadline() + 1ms;
        return deadline;
    }
};

void barrierTests()
{
    {   // the deadline is reached exactly when the slot has been granted: the inner transport is never entered
        GatedWorld world;
        auto deadline = world.accept();
        world.clock->forceExpired = [&] { return world.registry->snapshot(kKey).active >= 1; };
        const auto result = world.runner->run(world.catalog.request(), deadline->token(), deadline.get());
        check(result.outcome == RoleLoopProbeOutcome::TimedOut && result.code.empty(), "D3: expiry right after the slot was granted -> TimedOut");
        check(world.http->sends == 0, "D3: the inner transport was never entered (nothing was sent)");
        check(result.turns[0].attempted && result.turns[0].dispatch == TurnDispatch::NotSent && !result.turns[0].mayHaveReachedTheServer()
                && !result.turns[0].usage.has_value() && !result.overriddenOutcome.has_value(),
            "D3: the turn is recorded as attempted and NotSent, with no usage and no replaced end");
        check(world.registry->snapshot(kKey).active == 0, "D3: the slot was returned");
    }
    {   // the deadline is reached while the request waits behind a held slot (the registry's own poll, at most one period)
        GatedWorld world;
        auto deadline = world.accept();
        auto held = world.registry->acquire(kKey, [] { return false; });
        check(held.status == http::RequestSlotRegistry::AcquireStatus::Acquired, "D3: setup: the slot is held by someone else");
        world.clock->forceExpired = [&] { return world.registry->snapshot(kKey).waiting >= 1; };
        const auto result = world.runner->run(world.catalog.request(), deadline->token(), deadline.get());
        check(result.outcome == RoleLoopProbeOutcome::TimedOut && world.http->sends == 0, "D3: expiry in the queue -> TimedOut, nothing sent");
        check(result.turns[0].attempted && result.turns[0].dispatch == TurnDispatch::NotSent && !result.turns[0].mayHaveReachedTheServer(),
            "D3: the queued turn is NotSent");
        const auto snapshot = world.registry->snapshot(kKey);
        check(snapshot.active == 1 && snapshot.waiting == 0, "D3: the waiter left the queue, the other holder is untouched");
        held.lease.release();
        check(world.registry->snapshot(kKey).active == 0, "D3: setup: released");
    }
    {   // no expiry: the ordinary request reaches the transport (the barrier alone does not stop anything)
        GatedWorld world;
        auto deadline = world.accept();
        const auto result = world.runner->run(world.catalog.request(), deadline->token(), deadline.get());
        check(world.http->sends == 1 && result.outcome == RoleLoopProbeOutcome::TurnFailed && result.turns[0].mayHaveReachedTheServer(),
            "D3: before the deadline the request is sent (the test transport then fails it)");
    }
}

// =====================================================================================================================================
// D4: production smoke (real clock, real watchdog thread)
// =====================================================================================================================================
// Wraps the PRODUCTION timer and records what happened to it: how often it was armed / fired / disarmed, on which thread the callback ran, and
// whether that callback had returned by the time disarm() returned (disarm joins the watchdog thread, so it must have).
class ObservedTimer final : public IRoleLoopProbeTimer {
public:
    std::shared_ptr<IRoleLoopProbeTimer> inner {makeSteadyRoleLoopProbeTimer()};
    std::atomic<int> armed {0};
    std::atomic<int> fires {0};
    std::atomic<int> disarms {0};
    std::atomic<bool> callbackReturned {false};
    std::atomic<bool> noCallbackRunningAfterDisarm {false};
    std::atomic<bool> startedOtherThread {false};

    [[nodiscard]] bool arm(SteadyPoint deadline, std::function<void()> onExpire) noexcept override
    {
        ++armed;
        const std::thread::id armingThread = std::this_thread::get_id();
        return inner->arm(deadline, [this, armingThread, onExpire = std::move(onExpire)] {
            startedOtherThread = std::this_thread::get_id() != armingThread;
            ++fires;
            onExpire();
            callbackReturned = true;
        });
    }
    void disarm() noexcept override
    {
        ++disarms;
        inner->disarm();
        noCallbackRunningAfterDisarm = fires == 0 || callbackReturned.load();
    }
};

void smokeTests()
{
    {   // a quick successful run under the real clock and the real timer: the watchdog never fires and ending it does not wait for the budget
        World world;
        auto timer = std::make_shared<ObservedTimer>();
        RoleLoopProbeDeadlineConfig config;
        config.budget = 600'000ms;
        config.timer = timer;
        const auto began = std::chrono::steady_clock::now();
        const auto result = runRoleLoopProbeWithDeadline(world.runner, world.catalog.request(), std::stop_token {}, config);
        const auto took = std::chrono::steady_clock::now() - began;
        check(result.verified(), "D4: a run well inside the deadline is Verified (real clock, real timer)");
        check(timer->armed == 1 && timer->fires == 0 && timer->disarms == 1 && timer->noCallbackRunningAfterDisarm,
            "D4: the watchdog was armed once, never fired and was ended once");
        check(took < 60s, "D4: ending the watchdog did not wait for the remaining budget (a failure bound only, not a latency claim)");
    }
    {   // the real watchdog trips the token of a session that is INSIDE its wait; the test fails if the session did not get that far, left by its
        // own cap, or the watchdog thread did not run and end properly. The budget leaves the setup (catalog read, session creation) ample time.
        World world;
        std::mutex mutex;
        std::condition_variable_any wake;
        std::atomic<bool> entered {false};
        std::atomic<bool> leftByStop {false};
        constexpr std::chrono::milliseconds kCap {60'000};
        world.state.first = [&](std::stop_token stop) {
            const auto began = std::chrono::steady_clock::now();
            entered = true;
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock, stop, kCap, [] { return false; });   // returns on the stop request, or at the cap (a failure of the test)
            leftByStop = stop.stop_requested() && std::chrono::steady_clock::now() - began < kCap - 5'000ms;
            return stop.stop_requested() ? answer(ProviderAgentFinishReason::StopRequested) : goodFirst();
        };
        auto timer = std::make_shared<ObservedTimer>();
        RoleLoopProbeDeadlineConfig config;
        config.budget = 2'000ms;
        config.timer = timer;
        const auto result = runRoleLoopProbeWithDeadline(world.runner, world.catalog.request(), std::stop_token {}, config);
        check(entered, "D4: the session was entered and waited (otherwise the case proves nothing)");
        check(leftByStop, "D4: the session left its wait because its stop token was set, not by its own cap");
        check(result.outcome == RoleLoopProbeOutcome::TimedOut && world.state.submits == 0 && result.turns[0].attempted && !result.turns[1].attempted,
            "D4: the real watchdog ends a blocked first turn -> TimedOut, no second turn");
        check(timer->armed == 1 && timer->fires == 1 && timer->startedOtherThread, "D4: the callback ran once, on the watchdog's own thread");
        check(timer->callbackReturned && timer->disarms == 1 && timer->noCallbackRunningAfterDisarm, "D4: the watchdog thread had finished when the layer ended");
    }
    {   // an external stop through the same path: the watchdog stays out of it
        World world;
        std::stop_source external;
        std::atomic<bool> sawStop {false};
        world.state.first = [&](std::stop_token stop) {
            external.request_stop();
            sawStop = stop.stop_requested();
            return sawStop ? answer(ProviderAgentFinishReason::StopRequested) : goodFirst();
        };
        auto timer = std::make_shared<ObservedTimer>();
        RoleLoopProbeDeadlineConfig config;
        config.budget = 600'000ms;
        config.timer = timer;
        const auto result = runRoleLoopProbeWithDeadline(world.runner, world.catalog.request(), external.get_token(), config);
        check(sawStop && result.outcome == RoleLoopProbeOutcome::Cancelled, "D4: an external stop reaches the session's token through the layer -> Cancelled");
        check(timer->fires == 0 && timer->disarms == 1 && timer->noCallbackRunningAfterDisarm, "D4: the watchdog did not fire and was ended");
    }
}

} // namespace

int main()
{
    try {
        layerTests();
        runnerTests();
        barrierTests();
        smokeTests();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    }
    std::cout << "RoleLoopProbeDeadline_tests: " << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
