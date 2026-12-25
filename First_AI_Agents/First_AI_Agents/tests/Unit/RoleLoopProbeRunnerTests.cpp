// R1-B/C 3c: contract tests of the synchronous RoleLoopProbeRunner.
//
// Part A (runner checkpoints) drives the runner with a controlled FAKE session and factory over the REAL in-memory catalog and service:
// refusals before a turn, both gates (taken before the catalog read, compared after the session was created, before the second turn and before
// the verdict), the stop token, every kind of failed turn, every finish reason, every first / terminal mismatch and the bounded content of the
// result. Part B (protocol) uses NO fake session: the REAL OpenAICompatibleAgentSession with CompatibleToolSchemaPolicy::ValidateInApplication over
// a scripted http::IHttpClient, wrapped by the REAL ModelAdmittingAgentSessionFactory, for both roles. It checks the two POSTs on the wire, the
// declared tools and tool_choice of each turn, the exact call id and result content of the second request, final arguments that are built from that
// very content, and that arguments with correct fields but without schemaVersion are refused by the adapter and never become "verified".
//
// The facade tests below reuse both fixtures. Its coordinator uses the production deadline watchdog.
// No file, no real network, no OS credential store, no Qt and no sleeps. Non-ASCII text is not used.
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"
#include "ai/application/providers/RoleLoopProbeRunner.hpp"
#include "ai/application/providers/RoleLoopProbeService.hpp"
#include "ai/http/IHttpClient.hpp"
#include "ai/providers/CompatibleToolSchemaPolicy.hpp"
#include "ai/providers/ModelAdmittingAgentSessionFactory.hpp"
#include "ai/providers/OpenAICompatibleAgentSession.hpp"

#include <nlohmann/json.hpp>

#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace ai;
using namespace ai::application;
using providers::FailedTurnFacts;
using providers::IProviderAgentSession;
using providers::NextTurnToolPolicy;
using providers::ProviderAgentFinishReason;
using providers::ProviderAgentSessionRequest;
using providers::ProviderAgentTurnResponse;
using providers::TurnDispatch;
using TurnResult = common::Result<ProviderAgentTurnResponse>;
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

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// A JSON value is a string with exactly this text (no implicit json conversions inside comparisons).
bool jeq(const json& value, const std::string& expected) { return value.is_string() && value.get<std::string>() == expected; }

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

// ---- literals of the scenario -----------------------------------------------------------------------------------------------------------
const std::string kMarker = formatRoleLoopProbeMarker(0x0123456789abcdefULL, 0xfedcba9876543210ULL);
const std::string kContent = std::string(kRoleLoopProbeContentPrefix) + kMarker;
constexpr std::chrono::milliseconds kTimeout {30'000};
const char* const kNoLeak = "SECRET-LEAK-7731";   // text a model or a server might send; it must appear in no result string

std::string jsonString(const std::string& text) { return json(text).dump(); }

std::string plannerFinalText(const std::string& objective, bool withSchemaVersion = true)
{
    const std::string task = std::string(R"J({"id":"t1","objective":)J") + jsonString(objective)
        + R"J(,"role":"worker","assigneeMemberId":"probe-worker","dependencies":[],"writePaths":[],"baselineRequiredReadPaths":[],)J"
        + R"J("proposedDependencyReadPaths":[],"referencePaths":[],"excludedPaths":[],"deferredPaths":[],"acceptanceCriteria":[],)J"
        + R"J("contextReferences":[],"requestedCapability":"inspect","acceptanceContract":{"schemaVersion":"execution-acceptance.v1",)J"
        + R"J("requirements":[{"id":"r1","description":"probe","requiredOutputs":[],"verificationKind":"inspect_paths",)J"
        + R"J("verificationProfileId":null,"verificationBuildProfileId":null,"verificationTargetId":null,"verificationArguments":[],)J"
        + R"J("required":true,"verificationBootstrapPending":false}]}})J";
    return std::string("{") + (withSchemaVersion ? R"J("schemaVersion":"execution-manifest-draft.v1",)J" : "")
        + R"J("coordinationTasks":[],"workTasks":[)J" + task
        + R"J(],"requestedMaxParallelism":1,"requestedTokenBudget":null,"requestedCostMicros":null,"bootstrapDeclaration":null})J";
}

std::string workerFinalText(const std::string& proposedContent, bool withSchemaVersion = true)
{
    return std::string("{") + (withSchemaVersion ? R"J("schemaVersion":"proposal-submission.v2",)J" : "")
        + R"J("summary":"probe","changes":[{"change_id":"c1","operation":"create","relative_path":"probe/copy.txt","source_path":null,)J"
        + R"J("proposed_content":)J" + jsonString(proposedContent) + "}]}";
}

std::string finalTextFor(RoleLoopProbeRole role, const std::string& content, bool withSchemaVersion = true)
{
    return role == RoleLoopProbeRole::Planner ? plannerFinalText(content, withSchemaVersion) : workerFinalText(content, withSchemaVersion);
}

const char* const kReadArguments = R"({"path":"probe/note.txt"})";

AgentToolCall callOf(const std::string& id, const std::string& tool, const std::string& arguments)
{
    AgentToolCall call;
    call.callId = id;
    call.toolName = tool;
    call.argumentsJson = arguments;
    return call;
}

std::string terminalNameOf(RoleLoopProbeRole role)
{
    return role == RoleLoopProbeRole::Planner ? "submit_execution_manifest_draft" : "propose_change_set";
}

// ---- the real in-memory catalog -----------------------------------------------------------------------------------------------------
struct Catalog {
    InMemoryProviderRepository providers;
    InMemoryModelRepository models {providers};
    ProviderCatalogService service {providers, models};

    ProviderId localId;
    ModelId modelId;
    static constexpr const char* kApiModel = "qwen3:8b";
    static constexpr std::uint64_t kStoredMaxOutput = 4096;

    ProviderId addProvider(const std::string& kind, const std::string& baseUrl)
    {
        return must(service.createProvider({kind + " provider", kind, baseUrl, true, std::nullopt}), "create provider " + kind);
    }
    ModelId addModel(const ProviderId& providerId, const std::string& apiModelId)
    {
        CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = apiModelId;
        request.displayName = apiModelId;
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = kStoredMaxOutput;
        return must(service.createModel(request), "create model " + apiModelId);
    }
    void grant(const ModelId& id) { mustVoid(service.setModelAgentToolAdmission(id, true), "grant"); }

    Catalog()
    {
        localId = addProvider("local", "http://127.0.0.1:11434/v1");
        modelId = addModel(localId, kApiModel);
        grant(modelId);
    }

    RoleLoopProbeRequest requestFor(RoleLoopProbeRole role) const
    {
        RoleLoopProbeRequest request;
        request.role = role;
        request.providerId = localId;
        request.modelId = modelId;
        request.marker = kMarker;
        request.roleTurnTimeout = kTimeout;
        return request;
    }
};

// Every string a result can carry; none may hold anything a model or a server said.
bool resultMentions(const RoleLoopProbeResult& result, const std::string& text)
{
    return has(result.code, text) || has(result.diagnostic.toolName, text) || has(result.diagnostic.fieldPath, text);
}

// =====================================================================================================================================
// PART A: the runner over a fake session
// =====================================================================================================================================
struct FakeState {
    int created {0};
    int begins {0};
    int submits {0};
    int takes {0};
    std::vector<ProviderAgentSessionRequest> begun;
    std::vector<std::vector<AgentToolResult>> submittedResults;
    std::vector<std::optional<NextTurnToolPolicy>> submittedPolicies;
    std::vector<bool> stopSeen;
    std::function<TurnResult()> first;
    std::function<TurnResult()> second;
    std::optional<FailedTurnFacts> factsToLeave;   // what takeFailedTurnFacts() returns after the next call
};

class FakeSession final : public IProviderAgentSession {
public:
    explicit FakeSession(FakeState& state) : state_(state) { ++state_.created; }

    TurnResult beginSession(const ProviderAgentSessionRequest& request, std::stop_token stop) override
    {
        ++state_.begins;
        state_.begun.push_back(request);
        state_.stopSeen.push_back(stop.stop_requested());
        pending_ = state_.factsToLeave;
        return state_.first();
    }

    TurnResult submitToolResults(
        std::vector<AgentToolResult> results, std::stop_token stop, std::optional<NextTurnToolPolicy> policy) override
    {
        ++state_.submits;
        state_.submittedResults.push_back(std::move(results));
        state_.submittedPolicies.push_back(std::move(policy));
        state_.stopSeen.push_back(stop.stop_requested());
        pending_ = state_.factsToLeave;
        return state_.second();
    }

    FailedTurnFacts takeFailedTurnFacts() noexcept override
    {
        ++state_.takes;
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
    std::vector<std::string> kinds;
    std::vector<providers::AgentSessionModelRef> refs;
    std::function<void()> onCreate;
    std::optional<common::Error> failWith;

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(const ProviderId& providerId, const std::string& kind) override
    {
        static_cast<void>(providerId);
        ++calls;
        kinds.push_back(kind);
        if (onCreate) onCreate();
        if (failWith.has_value()) return common::Result<std::unique_ptr<IProviderAgentSession>>::failure(*failWith);
        return common::Result<std::unique_ptr<IProviderAgentSession>>::ok(std::make_unique<FakeSession>(state_));
    }

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(
        const ProviderId& providerId, const std::string& kind, const providers::AgentSessionModelRef& modelRef) override
    {
        refs.push_back(modelRef);
        return createSession(providerId, kind);
    }

private:
    FakeState& state_;
};

TurnResult answer(ProviderAgentFinishReason reason, std::vector<AgentToolCall> calls = {}, bool reportUsage = true)
{
    ProviderAgentTurnResponse response;
    response.finishReason = reason;
    response.toolCalls = std::move(calls);
    response.dispatch = TurnDispatch::MaybeSent;
    if (reportUsage) {
        response.usage.inputTokens = 10;
        response.usage.outputTokens = 5;
        response.usageExplicitlyReported = true;
    }
    return TurnResult::ok(std::move(response));
}

TurnResult goodFirst(const std::string& callId = "call-1")
{
    return answer(ProviderAgentFinishReason::ToolUse, {callOf(callId, kRoleLoopProbeReadToolName, kReadArguments)});
}

TurnResult goodSecond(RoleLoopProbeRole role, const std::string& content = kContent)
{
    return answer(ProviderAgentFinishReason::ToolUse, {callOf("call-2", terminalNameOf(role), finalTextFor(role, content))});
}

TurnResult failureOf(const std::string& code, const std::string& message = "the server said something private")
{
    return TurnResult::failure({code, message});
}

struct World {
    Catalog catalog;
    FakeState state;
    FakeFactory factory {state};
    RoleLoopProbeRunner runner {catalog.service, factory};

    World(RoleLoopProbeRole role = RoleLoopProbeRole::Planner)
    {
        state.first = [] { return goodFirst(); };
        state.second = [role] { return goodSecond(role); };
    }

    RoleLoopProbeResult run(RoleLoopProbeRole role, std::stop_token stop = {})
    {
        return runner.run(catalog.requestFor(role), std::move(stop));
    }
    RoleLoopProbeResult run(const RoleLoopProbeRequest& request, std::stop_token stop = {}) { return runner.run(request, std::move(stop)); }

    bool nothingBegan() const { return state.begins == 0 && state.submits == 0; }
};

const RoleLoopProbeRole kRoles[] = {RoleLoopProbeRole::Planner, RoleLoopProbeRole::Worker};

void happyPathTests()
{
    for (const RoleLoopProbeRole role : kRoles) {
        const std::string tag = std::string("A1 ") + roleLoopProbeRoleToken(role) + ": ";
        World world(role);
        world.state.first = [] { return goodFirst("call-SECRET-id-1"); };
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::Verified && result.verified(), tag + "both replies as agreed -> Verified");
        check(result.code.empty() && result.role == role, tag + "no code, the role is recorded");
        check(result.firstTurn == RoleLoopFirstTurnKind::Accepted && result.final == RoleLoopFinalKind::FieldsMatch, tag + "both evaluations recorded");
        check(world.factory.calls == 1 && world.factory.kinds.front() == "local", tag + "one factory call with the STORED kind");
        check(world.factory.refs.size() == 1 && world.factory.refs[0].providerId == world.catalog.localId
                && world.factory.refs[0].modelId == world.catalog.modelId && world.factory.refs[0].apiModelId == Catalog::kApiModel,
            tag + "the model reference is the stored identity");
        check(world.state.created == 1 && world.state.begins == 1 && world.state.submits == 1, tag + "one session, two turns");
        check(world.state.takes == 0, tag + "no failed-turn facts are read after a success");
        if (world.state.begun.size() == 1) {
            const auto& request = world.state.begun[0];
            check(request.providerId == world.catalog.localId && request.modelId == world.catalog.modelId
                    && request.apiModelId == Catalog::kApiModel,
                tag + "the begin request carries the stored identity");
            check(request.tools.size() == 2 && request.tools[0].name == kRoleLoopProbeReadToolName && request.tools[1].name == terminalNameOf(role),
                tag + "the declared tools are the read tool and the role's terminal tool");
            check(request.firstTurnToolPolicy.has_value() && request.firstTurnToolPolicy->allowedToolNames.size() == 2
                    && request.firstTurnToolPolicy->disallowParallelToolCalls,
                tag + "the first turn names both tools, one call");
            check(request.maxTurns == kRoleLoopProbeMaxTurns && request.maxTotalToolCalls == kRoleLoopProbeMaxToolCalls
                    && request.maxToolCallsPerTurn == 1 && request.disallowParallelToolCalls,
                tag + "the limits of the check");
            check(request.maxOutputTokens == roleLoopProbeOutputCeiling(role, Catalog::kStoredMaxOutput)
                    && result.requestedOutputTokens == roleLoopProbeOutputCeiling(role, Catalog::kStoredMaxOutput),
                tag + "the requested output limit is the role's real formula over the STORED value");
            check(request.turnTimeout == kTimeout, tag + "the turn timeout is the role's");
            check(!has(request.systemPrompt + request.userContent, kMarker), tag + "the marker appears nowhere before the result");
        }
        if (world.state.submittedResults.size() == 1 && world.state.submittedResults[0].size() == 1) {
            const AgentToolResult& sent = world.state.submittedResults[0][0];
            check(sent.callId == "call-SECRET-id-1" && sent.toolName == kRoleLoopProbeReadToolName && sent.success,
                tag + "the result answers the model's own call id");
            check(has(sent.contentJson, kContent), tag + "the result content holds the synthetic line");
        } else {
            check(false, tag + "exactly one result was submitted");
        }
        check(world.state.submittedPolicies.size() == 1 && world.state.submittedPolicies[0].has_value()
                && world.state.submittedPolicies[0]->allowedToolNames == std::vector<std::string> {terminalNameOf(role)}
                && world.state.submittedPolicies[0]->disallowParallelToolCalls,
            tag + "the second turn allows only the terminal tool, one call");
        check(result.turns[0].attempted && result.turns[1].attempted && result.turns[0].mayHaveReachedTheServer()
                && result.turns[1].mayHaveReachedTheServer(),
            tag + "both turns attempted and sent");
        check(result.turns[0].usage.has_value() && result.turns[0].usage->inputTokens == 10 && result.turns[0].usage->outputTokens == 5
                && result.turns[1].usage.has_value() && result.turns[1].usage->inputTokens == 10,
            tag + "reported usage is kept per turn");
        check(!resultMentions(result, "SECRET") && !resultMentions(result, kMarker), tag + "no call id or marker in the result strings");
    }
}

void requestRefusalTests()
{
    World world;
    auto refused = [&](RoleLoopProbeRequest request, const std::string& code, const std::string& what) {
        const auto result = world.run(request);
        check(result.outcome == RoleLoopProbeOutcome::NotStarted && result.code == code, "A2: " + what + " (" + result.code + ")");
        check(result.firstTurn == std::nullopt && result.final == std::nullopt && !result.turns[0].attempted && !result.turns[1].attempted,
            "A2: " + what + " attempted nothing");
        check(world.factory.calls == 0 && world.state.created == 0 && world.nothingBegan(), "A2: " + what + " reached no factory and no session");
    };
    auto base = world.catalog.requestFor(RoleLoopProbeRole::Worker);
    auto bad = base;
    bad.marker = "mk-XYZ";
    refused(bad, "role_probe.marker_invalid", "a marker of the wrong form");
    bad = base;
    bad.roleTurnTimeout = std::chrono::milliseconds {0};
    refused(bad, "role_probe.timeout_invalid", "a zero timeout");
    bad = base;
    bad.providerId.clear();
    refused(bad, "role_probe.target_invalid", "no provider id");
    bad = base;
    bad.modelId.clear();
    refused(bad, "role_probe.target_invalid", "no model id");
}

void stopBeforeTests()
{
    World world;
    std::stop_source source;
    source.request_stop();
    const auto result = world.run(RoleLoopProbeRole::Planner, source.get_token());
    check(result.outcome == RoleLoopProbeOutcome::Cancelled && result.code.empty(), "A3: a stop before the start is Cancelled");
    check(world.factory.calls == 0 && world.nothingBegan() && !result.turns[0].attempted, "A3: and nothing was read or created");
}

void busyGateTests()
{
    for (const bool modelGate : {false, true}) {
        const std::string tag = std::string("A4 ") + (modelGate ? "model" : "provider") + " gate: ";
        World world;
        std::optional<MutationScope> scope;
        if (modelGate) scope.emplace(world.catalog.service.modelConfigGate(), world.catalog.localId);
        else scope.emplace(world.catalog.service.configGate(), world.catalog.localId);
        const auto busy = world.run(RoleLoopProbeRole::Planner);
        check(busy.outcome == RoleLoopProbeOutcome::NotStarted && busy.code == "role_probe.config_busy", tag + "a mutation in progress refuses the check");
        check(world.factory.calls == 0 && world.nothingBegan(), tag + "before any session");
        scope.reset();
        const auto after = world.run(RoleLoopProbeRole::Planner);
        check(after.outcome == RoleLoopProbeOutcome::Verified, tag + "a closed scope (moved epoch) does not block a fresh check");
    }
    // The gate of another provider does not matter.
    World world(RoleLoopProbeRole::Worker);
    const ProviderId other = world.catalog.addProvider("openai_compatible", "http://localhost:8080/v1");
    MutationScope scope(world.catalog.service.modelConfigGate(), other);
    check(world.run(RoleLoopProbeRole::Worker).outcome == RoleLoopProbeOutcome::Verified, "A4: a mutation of another provider is independent");
}

void unusableTargetTests()
{
    {   // unknown provider
        World world;
        auto request = world.catalog.requestFor(RoleLoopProbeRole::Planner);
        request.providerId = "no-such-provider";
        const auto result = world.run(request);
        check(result.outcome == RoleLoopProbeOutcome::NotStarted && result.code == "provider.not_found" && world.factory.calls == 0,
            "A5: an unknown provider is refused before the factory");
    }
    {   // a cloud kind never reaches the factory
        World world;
        const ProviderId cloud = world.catalog.addProvider("openai", "https://api.openai.com");
        const ModelId cloudModel = world.catalog.addModel(cloud, "gpt-test");
        auto request = world.catalog.requestFor(RoleLoopProbeRole::Planner);
        request.providerId = cloud;
        request.modelId = cloudModel;
        const auto result = world.run(request);
        check(result.outcome == RoleLoopProbeOutcome::NotStarted && result.code == "role_probe.unsupported_kind" && world.factory.calls == 0
                && world.state.created == 0,
            "A5: a cloud provider is refused before the factory");
    }
    {   // unknown model
        World world;
        auto request = world.catalog.requestFor(RoleLoopProbeRole::Planner);
        request.modelId = "no-such-model";
        const auto result = world.run(request);
        check(result.outcome == RoleLoopProbeOutcome::NotStarted && result.code == "model.not_found" && world.factory.calls == 0,
            "A5: an unknown model is refused before the factory");
    }
    {   // another provider's model
        World world;
        const ProviderId second = world.catalog.addProvider("openai_compatible", "http://localhost:8080/v1");
        const ModelId foreign = world.catalog.addModel(second, "vendor/model-x");
        auto request = world.catalog.requestFor(RoleLoopProbeRole::Planner);
        request.modelId = foreign;
        const auto result = world.run(request);
        check(result.outcome == RoleLoopProbeOutcome::NotStarted && result.code == "model.provider_mismatch" && world.factory.calls == 0,
            "A5: a model of another provider is refused before the factory");
    }
    {   // a refusal of the factory is passed on as a bounded code
        World world;
        world.factory.failWith = common::Error {"agent_admission.not_admitted", "free text that must not travel"};
        const auto result = world.run(RoleLoopProbeRole::Worker);
        check(result.outcome == RoleLoopProbeOutcome::NotStarted && result.code == "agent_admission.not_admitted", "A6: a factory refusal keeps its code");
        check(world.nothingBegan() && !result.turns[0].attempted, "A6: and no turn was attempted");
        World odd;
        odd.factory.failWith = common::Error {std::string("Bad Code ") + kNoLeak, "m"};
        const auto strange = odd.run(RoleLoopProbeRole::Worker);
        check(strange.outcome == RoleLoopProbeOutcome::NotStarted && strange.code == "role_probe.session_refused" && !has(strange.code, "SECRET"),
            "A6: a code with unsafe characters is replaced by the fixed one");
    }
}

// A write through the service moves the gate it belongs to; this is what a model or provider edit does in production.
void touchModel(World& world) { mustVoid(world.catalog.service.setModelEnabled(world.catalog.modelId, true), "touch model"); }
void touchProvider(World& world) { mustVoid(world.catalog.service.setProviderEnabled(world.catalog.localId, true), "touch provider"); }

void gateMovementTests()
{
    for (const bool modelGate : {false, true}) {
        const std::string name = modelGate ? "model" : "provider";
        {   // during the creation of the session
            World world;
            world.factory.onCreate = [&] { modelGate ? touchModel(world) : touchProvider(world); };
            const auto result = world.run(RoleLoopProbeRole::Planner);
            check(result.outcome == RoleLoopProbeOutcome::ConfigChanged && result.code == "role_probe.config_changed",
                "A7: a " + name + " edit while the session is created -> ConfigChanged");
            check(world.nothingBegan() && !result.turns[0].attempted, "A7: " + name + ": no turn was sent");
        }
        {   // during the first turn: the second turn is never sent
            World world;
            world.state.first = [&] { modelGate ? touchModel(world) : touchProvider(world); return goodFirst(); };
            const auto result = world.run(RoleLoopProbeRole::Worker);
            check(result.outcome == RoleLoopProbeOutcome::ConfigChanged && result.code == "role_probe.config_changed",
                "A8: a " + name + " edit during the first turn -> ConfigChanged");
            check(world.state.begins == 1 && world.state.submits == 0 && result.turns[0].attempted && !result.turns[1].attempted,
                "A8: " + name + ": the second turn is not sent");
            check(result.firstTurn == RoleLoopFirstTurnKind::Accepted, "A8: " + name + ": the first reply stays recorded");
        }
        {   // during the second turn: no Verified although both replies were right
            World world;
            world.state.second = [&] { modelGate ? touchModel(world) : touchProvider(world); return goodSecond(RoleLoopProbeRole::Planner); };
            const auto result = world.run(RoleLoopProbeRole::Planner);
            check(result.outcome == RoleLoopProbeOutcome::ConfigChanged && !result.verified(),
                "A9: a " + name + " edit during the second turn -> ConfigChanged, never Verified");
            check(result.final == RoleLoopFinalKind::FieldsMatch, "A9: " + name + ": the evaluation of the reply is still recorded");
        }
    }
    {   // a scope that is still open at the moment of the check
        World world;
        std::optional<MutationScope> scope;
        world.state.second = [&] { scope.emplace(world.catalog.service.modelConfigGate(), world.catalog.localId); return goodSecond(RoleLoopProbeRole::Planner); };
        const auto result = world.run(RoleLoopProbeRole::Planner);
        check(result.outcome == RoleLoopProbeOutcome::ConfigChanged, "A9: a mutation still in progress at the verdict -> ConfigChanged");
    }
}

void stopDuringTests()
{
    {   // a stop during the first turn: the second turn is not sent
        World world;
        std::stop_source source;
        world.state.first = [&] { source.request_stop(); return goodFirst(); };
        const auto result = world.run(RoleLoopProbeRole::Planner, source.get_token());
        check(result.outcome == RoleLoopProbeOutcome::Cancelled && world.state.submits == 0, "A10: a stop during turn 0 -> Cancelled, no second turn");
        check(world.state.stopSeen.size() == 1 && !world.state.stopSeen[0], "A10: the token reached the adapter unchanged");
    }
    {   // a stop during the second turn: both replies were right, still no Verified
        World world;
        std::stop_source source;
        world.state.second = [&] { source.request_stop(); return goodSecond(RoleLoopProbeRole::Worker); };
        const auto result = world.run(RoleLoopProbeRole::Worker, source.get_token());
        check(result.outcome == RoleLoopProbeOutcome::Cancelled && !result.verified() && result.final == RoleLoopFinalKind::FieldsMatch,
            "A10: a stop before the verdict -> Cancelled, never Verified");
    }
    {   // a stop right before the creation of the session
        World world;
        std::stop_source source;
        world.factory.onCreate = [&] { source.request_stop(); };
        const auto result = world.run(RoleLoopProbeRole::Worker, source.get_token());
        check(result.outcome == RoleLoopProbeOutcome::Cancelled && world.nothingBegan(), "A10: a stop while the session is created -> no turn");
    }
}

void failedTurnTests()
{
    for (const bool secondTurn : {false, true}) {
        const std::string tag = std::string("A11 turn ") + (secondTurn ? "1" : "0") + ": ";
        World world;
        FailedTurnFacts facts;
        facts.dispatch = TurnDispatch::MaybeSent;
        models::TokenUsage reported;
        reported.inputTokens = 12;
        reported.outputTokens = 3;
        facts.reportedUsage = reported;
        facts.diagnostic.available = true;
        facts.diagnostic.turnIndex = secondTurn ? 1 : 0;
        facts.diagnostic.afterToolResult = secondTurn;
        facts.diagnostic.toolName = terminalNameOf(RoleLoopProbeRole::Planner);
        facts.diagnostic.violation = providers::ToolArgumentViolationKind::MissingRequired;
        facts.diagnostic.fieldPath = "schemaVersion";
        world.state.factsToLeave = facts;
        if (secondTurn) world.state.second = [] { return failureOf("agent_session.arguments_schema_mismatch"); };
        else world.state.first = [] { return failureOf("agent_session.arguments_schema_mismatch"); };
        const auto result = world.run(RoleLoopProbeRole::Planner);
        const auto& turn = result.turns[secondTurn ? 1 : 0];
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "agent_session.arguments_schema_mismatch", tag + "a failure of the session is TurnFailed with its code");
        check(turn.attempted && turn.dispatch == TurnDispatch::MaybeSent && turn.mayHaveReachedTheServer(), tag + "the dispatch comes from the facts");
        check(turn.usage.has_value() && turn.usage->inputTokens == 12 && turn.usage->outputTokens == 3, tag + "the usage the server reported is kept");
        check(result.diagnostic.available && result.diagnostic.turnIndex == (secondTurn ? 1u : 0u) && result.diagnostic.afterToolResult == secondTurn
                && result.diagnostic.fieldPath == "schemaVersion",
            tag + "the diagnostic is copied");
        check(world.state.takes == 1, tag + "the facts are read exactly once");
        check(result.firstTurn.has_value() == secondTurn && !result.final.has_value(), tag + "no synthetic verdict for a failed turn");
    }
    {   // NotSent: no network turn, unknown usage stays unknown
        World world;
        FailedTurnFacts facts;
        facts.dispatch = TurnDispatch::NotSent;
        world.state.factsToLeave = facts;
        world.state.first = [] { return failureOf("agent_session.transport_unavailable"); };
        const auto result = world.run(RoleLoopProbeRole::Worker);
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.turns[0].attempted && !result.turns[0].mayHaveReachedTheServer()
                && !result.turns[0].usage.has_value() && !result.diagnostic.available,
            "A11: NotSent is not a network turn and the missing usage is not a zero");
    }
    {   // an unsafe code
        World world;
        world.state.first = [] { return failureOf(std::string("see ") + kNoLeak, std::string("key ") + kNoLeak); };
        const auto result = world.run(RoleLoopProbeRole::Worker);
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "role_probe.turn_failed" && !resultMentions(result, "SECRET"),
            "A11: an unsafe failure code is replaced by the fixed one");
    }
    {   // an exception from the session
        World world;
        world.state.second = []() -> TurnResult { throw std::runtime_error(std::string("boom ") + kNoLeak); };
        const auto result = world.run(RoleLoopProbeRole::Planner);
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "role_probe.turn_exception" && !resultMentions(result, "SECRET"),
            "A11: an exception is a failed turn without its text");
        check(result.turns[1].attempted && result.turns[1].dispatch == TurnDispatch::MaybeSent, "A11: and the send is treated as possible");
    }
}

void finishReasonTests()
{
    struct Case {
        ProviderAgentFinishReason reason;
        RoleLoopProbeOutcome expected;
        const char* name;
    };
    const Case cases[] = {
        {ProviderAgentFinishReason::StopRequested, RoleLoopProbeOutcome::Cancelled, "StopRequested"},
        {ProviderAgentFinishReason::MaxOutputTokens, RoleLoopProbeOutcome::OutputLimit, "MaxOutputTokens"},
        {ProviderAgentFinishReason::MaxTurns, RoleLoopProbeOutcome::TurnLimit, "MaxTurns"},
    };
    for (const Case& c : cases) {
        for (const bool secondTurn : {false, true}) {
            const std::string tag = std::string("A12 ") + c.name + (secondTurn ? " turn 1: " : " turn 0: ");
            World world;
            if (secondTurn) world.state.second = [&] { return answer(c.reason); };
            else world.state.first = [&] { return answer(c.reason); };
            const auto result = world.run(RoleLoopProbeRole::Planner);
            check(result.outcome == c.expected && result.code.empty(), tag + "its own outcome, not a synthetic mismatch");
            check(!result.final.has_value() && (secondTurn || !result.firstTurn.has_value()), tag + "no evaluation of the reply");
            check(world.state.submits == (secondTurn ? 1 : 0), tag + "no further turn");
            check(result.turns[secondTurn ? 1 : 0].usage.has_value(), tag + "its reported usage is kept");
        }
    }
    {   // a provider error turn
        World world;
        world.state.first = [] {
            auto response = answer(ProviderAgentFinishReason::Error, {}, false);
            response.value().errorCode = "provider.rate_limited";
            response.value().errorMessage = std::string("detail ") + kNoLeak;
            return response;
        };
        const auto result = world.run(RoleLoopProbeRole::Worker);
        check(result.outcome == RoleLoopProbeOutcome::ProviderError && result.code == "provider.rate_limited" && !resultMentions(result, "SECRET"),
            "A12: a provider error keeps its stable code and none of its message");
        check(result.turns[0].attempted && !result.turns[0].usage.has_value(), "A12: unreported usage stays unknown");
    }
    {
        World world;
        world.state.first = [] {
            auto response = answer(ProviderAgentFinishReason::Error, {}, false);
            response.value().errorCode = std::string("Odd Code ") + kNoLeak;
            return response;
        };
        const auto result = world.run(RoleLoopProbeRole::Worker);
        check(result.outcome == RoleLoopProbeOutcome::ProviderError && result.code == "role_probe.provider_error" && !resultMentions(result, "SECRET"),
            "A12: an unsafe provider code is replaced by the fixed one");
    }
    {   // an explicit 0/0 is a report, a default zero is not
        World world;
        world.state.first = [] {
            auto response = answer(ProviderAgentFinishReason::MaxTurns, {}, false);
            response.value().usageExplicitlyReported = true;   // 0 / 0 REPORTED
            return response;
        };
        const auto reported = world.run(RoleLoopProbeRole::Worker);
        check(reported.turns[0].usage.has_value() && reported.turns[0].usage->inputTokens == 0, "A12: an explicit 0/0 is kept as reported");
        World silent;
        silent.state.first = [] { return answer(ProviderAgentFinishReason::MaxTurns, {}, false); };
        check(!silent.run(RoleLoopProbeRole::Worker).turns[0].usage.has_value(), "A12: a missing report is not turned into a zero");
    }
}

void firstTurnMismatchTests()
{
    struct Case {
        std::function<TurnResult()> reply;
        RoleLoopFirstTurnKind expected;
        const char* name;
    };
    const std::string terminal = terminalNameOf(RoleLoopProbeRole::Planner);
    const Case cases[] = {
        {[] { return answer(ProviderAgentFinishReason::Stop); }, RoleLoopFirstTurnKind::NoToolCall, "no call"},
        {[] {
             return answer(ProviderAgentFinishReason::ToolUse,
                 {callOf("a", kRoleLoopProbeReadToolName, kReadArguments), callOf("b", kRoleLoopProbeReadToolName, kReadArguments)});
         },
            RoleLoopFirstTurnKind::MultipleCalls, "two calls"},
        {[terminal] { return answer(ProviderAgentFinishReason::ToolUse, {callOf("a", terminal, "{}")}); }, RoleLoopFirstTurnKind::PrematureTerminal,
            "the terminal tool first"},
        {[] { return answer(ProviderAgentFinishReason::ToolUse, {callOf("a", "workspace_list_directory", "{}")}); }, RoleLoopFirstTurnKind::UnexpectedTool,
            "another tool"},
        {[] { return answer(ProviderAgentFinishReason::ToolUse, {callOf("a", kRoleLoopProbeReadToolName, R"({"path":"other.txt"})")}); },
            RoleLoopFirstTurnKind::WrongReadPath, "another path"},
    };
    for (const Case& c : cases) {
        World world;
        world.state.first = c.reply;
        const auto result = world.run(RoleLoopProbeRole::Planner);
        check(result.outcome == RoleLoopProbeOutcome::FirstTurnRejected && result.firstTurn == c.expected && result.code.empty(),
            std::string("A13: ") + c.name + " -> FirstTurnRejected with its kind");
        check(world.state.submits == 0 && !result.final.has_value() && !result.turns[1].attempted, std::string("A13: ") + c.name + ": no second turn");
    }
}

void finalMismatchTests()
{
    for (const RoleLoopProbeRole role : kRoles) {
        const std::string tag = std::string("A14 ") + roleLoopProbeRoleToken(role) + ": ";
        struct Case {
            std::function<TurnResult()> reply;
            RoleLoopFinalKind expected;
            const char* name;
        };
        const Case cases[] = {
            {[role] { return goodSecond(role, "just the marker " + kMarker); }, RoleLoopFinalKind::FieldMismatch, "the marker inside other text"},
            {[role] { return goodSecond(role, kContent + " "); }, RoleLoopFinalKind::FieldMismatch, "the line with an added character"},
            {[] { return answer(ProviderAgentFinishReason::Stop); }, RoleLoopFinalKind::NoToolCall, "no call"},
            {[] { return answer(ProviderAgentFinishReason::ToolUse, {callOf("x", kRoleLoopProbeReadToolName, kReadArguments)}); },
                RoleLoopFinalKind::WrongTool, "the read tool again"},
            {[role] { return answer(ProviderAgentFinishReason::ToolUse, {callOf("x", terminalNameOf(role), "not json")}); },
                RoleLoopFinalKind::ArgumentsNotJson, "arguments that are not JSON"},
            {[role] { return answer(ProviderAgentFinishReason::ToolUse, {callOf("x", terminalNameOf(role), "{}")}); },
                RoleLoopFinalKind::ShapeMismatch, "an empty object"},
        };
        for (const Case& c : cases) {
            World world(role);
            world.state.second = c.reply;
            const auto result = world.run(role);
            check(result.outcome == RoleLoopProbeOutcome::FinalRejected && result.final == c.expected && result.code.empty() && !result.verified(),
                tag + c.name + " -> FinalRejected with its kind");
            check(result.turns[1].attempted && world.state.submits == 1, tag + c.name + ": the second turn was sent");
        }
    }
}

// ---- every end is re-checked against the stop token and both gates ------------------------------------------------------------------
// One table of ends (a failed turn, an exception, a limit, a provider error, a mismatch, Verified) on either turn. Each is run once as it is
// and once with a side effect INSIDE the turn: a model edit, a provider edit, a stop, a stop and an edit. The facts of the turn must stay
// exactly as in the plain run; only the final status changes (a stop outranks an edit, an edit outranks every other end).
struct EndCase {
    std::string name;
    bool secondTurn;
    std::function<TurnResult()> reply;
    bool leaveFacts;
};

TurnResult providerErrorAnswer()
{
    auto response = answer(ProviderAgentFinishReason::Error, {}, false);
    response.value().errorCode = "provider.rate_limited";
    return response;
}

std::vector<EndCase> endCases(RoleLoopProbeRole role)
{
    std::vector<EndCase> cases;
    for (const bool second : {false, true}) {
        const std::string turn = second ? " (turn 1)" : " (turn 0)";
        cases.push_back({"a failed turn" + turn, second, [] { return failureOf("agent_session.arguments_schema_mismatch"); }, true});
        cases.push_back({"an exception" + turn, second, []() -> TurnResult { throw std::runtime_error("boom"); }, false});
        cases.push_back({"the output limit" + turn, second, [] { return answer(ProviderAgentFinishReason::MaxOutputTokens); }, false});
        cases.push_back({"the turn limit" + turn, second, [] { return answer(ProviderAgentFinishReason::MaxTurns); }, false});
        cases.push_back({"a provider error" + turn, second, [] { return providerErrorAnswer(); }, false});
        cases.push_back({"a reply without a call" + turn, second, [] { return answer(ProviderAgentFinishReason::Stop); }, false});
    }
    cases.push_back({"a good terminal reply (turn 1)", true, [role] { return goodSecond(role); }, false});
    return cases;
}

enum class Side { None, Model, Provider, Stop, StopAndModel };

RoleLoopProbeResult runEnd(RoleLoopProbeRole role, const EndCase& end, Side side)
{
    World world(role);
    std::stop_source source;
    const auto sideEffect = [&] {
        if (side == Side::Model || side == Side::StopAndModel) touchModel(world);
        if (side == Side::Provider) touchProvider(world);
        if (side == Side::Stop || side == Side::StopAndModel) source.request_stop();
    };
    const auto reply = end.reply;
    std::function<TurnResult()> wrapped = [reply, sideEffect] {
        sideEffect();
        return reply();
    };
    (end.secondTurn ? world.state.second : world.state.first) = wrapped;
    if (end.leaveFacts) {
        FailedTurnFacts facts;
        facts.dispatch = TurnDispatch::MaybeSent;
        models::TokenUsage reported;
        reported.inputTokens = 12;
        reported.outputTokens = 3;
        facts.reportedUsage = reported;
        facts.diagnostic.available = true;
        facts.diagnostic.turnIndex = end.secondTurn ? 1 : 0;
        facts.diagnostic.afterToolResult = end.secondTurn;
        world.state.factsToLeave = facts;
    }
    return world.run(role, source.get_token());
}

bool sameFacts(const RoleLoopProbeResult& a, const RoleLoopProbeResult& b)
{
    for (std::size_t i = 0; i < a.turns.size(); ++i) {
        const auto& x = a.turns[i];
        const auto& y = b.turns[i];
        if (x.attempted != y.attempted || x.dispatch != y.dispatch || x.usage.has_value() != y.usage.has_value()) return false;
        if (x.usage.has_value() && (x.usage->inputTokens != y.usage->inputTokens || x.usage->outputTokens != y.usage->outputTokens)) return false;
    }
    return a.firstTurn == b.firstTurn && a.final == b.final && a.requestedOutputTokens == b.requestedOutputTokens
        && a.diagnostic.available == b.diagnostic.available && a.diagnostic.turnIndex == b.diagnostic.turnIndex
        && a.diagnostic.afterToolResult == b.diagnostic.afterToolResult;
}

void everyEndIsRecheckedTests()
{
    for (const RoleLoopProbeRole role : kRoles) {
        for (const EndCase& end : endCases(role)) {
            const std::string tag = std::string("A15 ") + roleLoopProbeRoleToken(role) + ", " + end.name + ": ";
            const auto plain = runEnd(role, end, Side::None);
            check(plain.outcome != RoleLoopProbeOutcome::ConfigChanged && plain.outcome != RoleLoopProbeOutcome::Cancelled
                    && !plain.overriddenOutcome.has_value(),
                tag + "the plain run reaches its own end");
            for (const Side side : {Side::Model, Side::Provider}) {
                const auto changed = runEnd(role, end, side);
                check(changed.outcome == RoleLoopProbeOutcome::ConfigChanged && changed.code == "role_probe.config_changed",
                    tag + (side == Side::Model ? "a model edit in the turn -> ConfigChanged" : "a provider edit in the turn -> ConfigChanged"));
                check(changed.overriddenOutcome == plain.outcome && changed.overriddenCode == plain.code && !changed.verified(),
                    tag + "the replaced end stays visible");
                check(sameFacts(changed, plain), tag + "the facts of the turn are kept");
            }
            for (const Side side : {Side::Stop, Side::StopAndModel}) {
                const auto stopped = runEnd(role, end, side);
                check(stopped.outcome == RoleLoopProbeOutcome::Cancelled && stopped.code.empty() && stopped.overriddenOutcome == plain.outcome,
                    tag + (side == Side::Stop ? "a stop in the turn -> Cancelled" : "a stop and an edit -> Cancelled (the stop outranks)"));
                check(sameFacts(stopped, plain), tag + "the facts of the turn are kept (stop)");
            }
        }
    }
}

void factoryEndIsRecheckedTests()
{
    {   // the factory refuses while the model is edited
        World world;
        world.factory.failWith = common::Error {"agent_admission.not_admitted", "free text"};
        world.factory.onCreate = [&] { touchModel(world); };
        const auto result = world.run(RoleLoopProbeRole::Worker);
        check(result.outcome == RoleLoopProbeOutcome::ConfigChanged && result.overriddenOutcome == RoleLoopProbeOutcome::NotStarted
                && result.overriddenCode == "agent_admission.not_admitted" && world.nothingBegan(),
            "A15: a factory refusal during an edit -> ConfigChanged, the refusal stays visible");
    }
    {   // the factory refuses after a stop
        World world;
        std::stop_source source;
        world.factory.failWith = common::Error {"agent_admission.not_admitted", "free text"};
        world.factory.onCreate = [&] { source.request_stop(); };
        const auto result = world.run(RoleLoopProbeRole::Worker, source.get_token());
        check(result.outcome == RoleLoopProbeOutcome::Cancelled && result.overriddenOutcome == RoleLoopProbeOutcome::NotStarted && world.nothingBegan(),
            "A15: a factory refusal after a stop -> Cancelled");
    }
    {   // a plain Verified keeps no replaced end
        World world;
        const auto result = world.run(RoleLoopProbeRole::Planner);
        check(result.verified() && !result.overriddenOutcome.has_value() && result.overriddenCode.empty(), "A15: Verified replaces nothing");
    }
}

void partA()
{
    happyPathTests();
    requestRefusalTests();
    stopBeforeTests();
    busyGateTests();
    unusableTargetTests();
    gateMovementTests();
    stopDuringTests();
    failedTurnTests();
    finishReasonTests();
    firstTurnMismatchTests();
    finalMismatchTests();
    everyEndIsRecheckedTests();
    factoryEndIsRecheckedTests();
}

// =====================================================================================================================================
// PART B: the protocol with the REAL adapter and the REAL admitting factory
// =====================================================================================================================================
class ScriptedHttp final : public http::IHttpClient {
public:
    std::vector<http::HttpRequest> requests;
    std::deque<std::function<http::HttpResponse(const http::HttpRequest&)>> script;
    int unexpected {0};

    http::HttpResponse send(const http::HttpRequest& request) override
    {
        requests.push_back(request);
        if (script.empty()) {
            ++unexpected;
            http::HttpResponse refused;
            refused.errorMessage = "unexpected send";
            refused.transportFailure = http::TransportFailure::Other;
            return refused;
        }
        auto next = std::move(script.front());
        script.pop_front();
        return next(request);
    }
    void reply(const std::string& body)
    {
        script.push_back([body](const http::HttpRequest&) {
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = body;
            return response;
        });
    }
    void replyWith(std::function<std::string(const http::HttpRequest&)> make)
    {
        script.push_back([make = std::move(make)](const http::HttpRequest& request) {
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = make(request);
            return response;
        });
    }
    // The transport ends without a usable response (statusCode stays 0, the text is what a transport would put in errorMessage).
    void replyTransportFailure(http::TransportFailure failure, const std::string& message)
    {
        script.push_back([failure, message](const http::HttpRequest&) {
            http::HttpResponse response;
            response.errorMessage = message;
            response.transportFailure = failure;
            return response;
        });
    }
    void replyStatus(int status, const std::string& body)
    {
        script.push_back([status, body](const http::HttpRequest&) {
            http::HttpResponse response;
            response.statusCode = status;
            response.body = body;
            return response;
        });
    }
};

json usageObject() { return json {{"prompt_tokens", 10}, {"completion_tokens", 5}, {"total_tokens", 15}}; }

std::string toolCallAnswer(const std::string& id, const std::string& name, const std::string& arguments, bool withUsage = true)
{
    json call = {{"id", id}, {"type", "function"}, {"function", {{"name", name}, {"arguments", arguments}}}};
    json message = {{"role", "assistant"}, {"content", nullptr}, {"tool_calls", json::array({call})}};
    json body = {{"id", "x"}, {"model", "echo"},
        {"choices", json::array({json {{"index", 0}, {"message", message}, {"finish_reason", "tool_calls"}}})}};
    if (withUsage) body["usage"] = usageObject();
    return body.dump();
}

// A reply cut at the output limit of the request.
std::string lengthAnswer(bool withUsage = true)
{
    json body = {{"choices", json::array({json {{"index", 0}, {"message", {{"role", "assistant"}, {"content", "partial"}}}, {"finish_reason", "length"}}})}};
    if (withUsage) body["usage"] = usageObject();
    return body.dump();
}

// The terminal reply, built FROM the tool message of the request it answers (so the content really travelled over the wire).
std::string secondReplyFrom(const http::HttpRequest& request, RoleLoopProbeRole role, const std::string& callId, bool withSchemaVersion)
{
    const json body = json::parse(request.body);
    const json& last = body.at("messages").back();
    const json resultContent = json::parse(last.at("content").get<std::string>());
    return toolCallAnswer(callId, terminalNameOf(role), finalTextFor(role, resultContent.at("content").get<std::string>(), withSchemaVersion));
}

std::string textAnswer(const std::string& text)
{
    json body = {{"choices", json::array({json {{"index", 0}, {"message", {{"role", "assistant"}, {"content", text}}}, {"finish_reason", "stop"}}})},
        {"usage", {{"prompt_tokens", 10}, {"completion_tokens", 5}, {"total_tokens", 15}}}};
    return body.dump();
}

// The factory the admitting factory wraps: the REAL adapter over the scripted transport, with the application-side schema validation.
class TransportFactory final : public providers::IProviderAgentSessionFactory {
public:
    explicit TransportFactory(std::shared_ptr<ScriptedHttp> http) : http_(std::move(http)) {}
    int calls {0};

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(const ProviderId&, const std::string& kind) override
    {
        ++calls;
        return common::Result<std::unique_ptr<IProviderAgentSession>>::ok(std::make_unique<providers::OpenAICompatibleAgentSession>(
            kind, "http://127.0.0.1:11434/v1/chat/completions", std::nullopt, http_,
            providers::CompatibleToolSchemaPolicy::ValidateInApplication));
    }

private:
    std::shared_ptr<ScriptedHttp> http_;
};

struct RealWorld {
    Catalog catalog;
    std::shared_ptr<ScriptedHttp> http {std::make_shared<ScriptedHttp>()};
    TransportFactory* inner {nullptr};
    std::unique_ptr<providers::ModelAdmittingAgentSessionFactory> factory;
    std::unique_ptr<RoleLoopProbeRunner> runner;

    RealWorld()
    {
        auto transport = std::make_unique<TransportFactory>(http);
        inner = transport.get();
        factory = std::make_unique<providers::ModelAdmittingAgentSessionFactory>(std::move(transport), catalog.service);
        runner = std::make_unique<RoleLoopProbeRunner>(catalog.service, *factory);
    }

    RoleLoopProbeResult run(RoleLoopProbeRole role, std::stop_token stop = {})
    {
        return runner->run(catalog.requestFor(role), std::move(stop));
    }

    // The first answer: the one allowed read. The second one is built FROM the tool message of the request it answers.
    void scriptFirst(const std::string& readId = "call_77")
    {
        http->reply(toolCallAnswer(readId, kRoleLoopProbeReadToolName, kReadArguments));
    }
    // `during` runs INSIDE the second send, before the answer is produced (an edit or a stop that happens while the request is in flight).
    void scriptSecond(RoleLoopProbeRole role, bool withSchemaVersion, const std::string& callId = "call_88", std::function<void()> during = {})
    {
        http->replyWith([role, withSchemaVersion, callId, during = std::move(during)](const http::HttpRequest& request) {
            if (during) during();
            return secondReplyFrom(request, role, callId, withSchemaVersion);
        });
    }
    void scriptTwoTurns(RoleLoopProbeRole role, bool withSchemaVersion, const std::string& readId = "call_77")
    {
        scriptFirst(readId);
        scriptSecond(role, withSchemaVersion);
    }
};

std::vector<std::string> toolNamesOf(const json& body)
{
    std::vector<std::string> names;
    if (!body.contains("tools")) return names;
    for (const json& tool : body.at("tools")) names.push_back(tool.at("function").at("name").get<std::string>());
    return names;
}

void protocolTests(RoleLoopProbeRole role)
{
    const std::string tag = std::string("B1 ") + roleLoopProbeRoleToken(role) + ": ";
    const std::string terminal = terminalNameOf(role);
    RealWorld world;
    world.scriptTwoTurns(role, true);
    const auto result = world.run(role);

    check(result.outcome == RoleLoopProbeOutcome::Verified && result.code.empty(), tag + "the real adapter and the real factory end in Verified");
    check(world.http->requests.size() == 2 && world.http->unexpected == 0 && world.inner->calls == 1, tag + "exactly two POSTs and one session");
    if (world.http->requests.size() != 2) return;
    const json first = json::parse(world.http->requests[0].body);
    const json second = json::parse(world.http->requests[1].body);

    check(world.http->requests[0].method == "POST" && world.http->requests[1].method == "POST", tag + "both are POSTs");
    check(jeq(first.at("model"), Catalog::kApiModel) && jeq(second.at("model"), Catalog::kApiModel), tag + "the stored apiModelId is on the wire");
    check(jeq(first.at("tool_choice"), "required") && first.value("parallel_tool_calls", true) == false, tag + "turn 0: tool_choice required, one call");
    check((toolNamesOf(first) == std::vector<std::string> {kRoleLoopProbeReadToolName, terminal}), tag + "turn 0 declares the read tool and the terminal tool");
    check(jeq(second.at("tool_choice").at("type"), "function") && jeq(second.at("tool_choice").at("function").at("name"), terminal),
        tag + "turn 1: the named terminal tool");
    check((toolNamesOf(second) == std::vector<std::string> {terminal}) && second.value("parallel_tool_calls", true) == false,
        tag + "turn 1 declares only the terminal tool, one call");
    check(first.at("max_tokens").get<std::uint64_t>() == roleLoopProbeOutputCeiling(role, Catalog::kStoredMaxOutput), tag + "max_tokens is the role's limit");

    // The history of the second request: the model's own call, then the tool message under the SAME id with the exact result content.
    const json& messages = second.at("messages");
    check(messages.size() == 4 && jeq(messages[0].at("role"), "system") && jeq(messages[1].at("role"), "user"), tag + "turn 1 resends the whole conversation");
    if (messages.size() == 4) {
        check(jeq(messages[2].at("role"), "assistant") && jeq(messages[2].at("tool_calls").at(0).at("id"), "call_77")
                && jeq(messages[2].at("tool_calls").at(0).at("function").at("arguments"), kReadArguments),
            tag + "the assistant message keeps the call id and the exact argument text");
        RoleLoopProbeInputs inputs;
        inputs.role = role;
        inputs.marker = kMarker;
        inputs.modelMaxOutputTokens = Catalog::kStoredMaxOutput;
        inputs.roleTurnTimeout = kTimeout;
        const auto plan = buildRoleLoopProbePlan(inputs);
        check(plan.success(), tag + "setup: the plan");
        if (plan.success()) {
            const AgentToolResult expected = makeRoleLoopProbeToolResult(plan.value(), callOf("call_77", kRoleLoopProbeReadToolName, kReadArguments));
            check(jeq(messages[3].at("role"), "tool") && jeq(messages[3].at("tool_call_id"), "call_77") && jeq(messages[3].at("content"), expected.contentJson),
                tag + "the tool message has the same call id and exactly the result content");
        }
    }
    check(!has(world.http->requests[0].body, kMarker) && has(world.http->requests[1].body, kMarker),
        tag + "the marker is on the wire only after the result");
    check(result.turns[0].usage.has_value() && result.turns[0].usage->inputTokens == 10 && result.turns[1].usage.has_value()
            && result.turns[0].mayHaveReachedTheServer() && result.turns[1].mayHaveReachedTheServer(),
        tag + "usage and dispatch come from the real adapter");
    check(result.firstTurn == RoleLoopFirstTurnKind::Accepted && result.final == RoleLoopFinalKind::FieldsMatch, tag + "both evaluations recorded");
}

void schemaRefusalTests(RoleLoopProbeRole role)
{
    const std::string tag = std::string("B2 ") + roleLoopProbeRoleToken(role) + ": ";
    {   // correct fields, no schemaVersion: the adapter refuses it, the runner never reports Verified
        RealWorld world;
        world.scriptTwoTurns(role, false);
        const auto result = world.run(role);
        check(!result.verified() && result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "agent_session.arguments_schema_mismatch",
            tag + "correct fields without schemaVersion -> the adapter's arguments_schema_mismatch, not Verified");
        check(world.http->requests.size() == 2 && result.turns[1].attempted && result.turns[1].mayHaveReachedTheServer(), tag + "the refused turn was sent");
        check(result.diagnostic.available && result.diagnostic.turnIndex == 1 && result.diagnostic.afterToolResult
                && result.diagnostic.toolName == terminalNameOf(role) && result.diagnostic.violation != providers::ToolArgumentViolationKind::None,
            tag + "the diagnostic names the turn, the declared tool and the violation");
        check(!result.final.has_value() && !resultMentions(result, kMarker) && !resultMentions(result, "call_"), tag + "no verdict on fields, and nothing from the reply in the result");
    }
    {   // the server ignores tool_choice on the first turn and answers with text
        RealWorld world;
        world.http->reply(textAnswer("I will not call a tool"));
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "agent_session.tool_policy_violation" && world.http->requests.size() == 1,
            tag + "text instead of the required call is a failed turn of the adapter");
    }
    {   // the revoked admission: nothing is sent
        RealWorld world;
        mustVoid(world.catalog.service.setModelAgentToolAdmission(world.catalog.modelId, false), "revoke");
        world.scriptTwoTurns(role, true);
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::NotStarted && has(result.code, "agent_admission.") && world.http->requests.empty() && world.inner->calls == 0,
            tag + "a revoked admission is refused by the factory: no session, no POST");
    }
    {   // a model edit between the two POSTs
        RealWorld world;
        world.http->script.push_back([&world](const http::HttpRequest&) {
            mustVoid(world.catalog.service.setModelEnabled(world.catalog.modelId, true), "touch model");
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = toolCallAnswer("call_77", kRoleLoopProbeReadToolName, kReadArguments);
            return response;
        });
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::ConfigChanged && world.http->requests.size() == 1,
            tag + "a model edit during the first POST: the second POST is never sent");
    }
    {   // a provider edit between the two POSTs
        RealWorld world;
        world.http->script.push_back([&world](const http::HttpRequest&) {
            mustVoid(world.catalog.service.setProviderEnabled(world.catalog.localId, true), "touch provider");
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = toolCallAnswer("call_77", kRoleLoopProbeReadToolName, kReadArguments);
            return response;
        });
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::ConfigChanged && world.http->requests.size() == 1,
            tag + "a provider edit during the first POST: the second POST is never sent");
    }
}

// Replies and refusals of the REAL adapter that the runner must report as they are: text after the tool result, a forbidden or undeclared
// call, a reused call id, a reply cut at the output limit, a reply without usage, a transport that ends without an answer on either turn,
// and a disabled provider or model that the REAL admitting factory refuses before any POST.
void adapterEndTests(RoleLoopProbeRole role)
{
    const std::string tag = std::string("B3 ") + roleLoopProbeRoleToken(role) + ": ";
    const std::string terminal = terminalNameOf(role);
    const std::string readArguments = kReadArguments;

    {   // text after the tool result
        RealWorld world;
        world.scriptFirst();
        world.http->reply(textAnswer("all done"));
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "agent_session.tool_policy_violation" && world.http->requests.size() == 2,
            tag + "text after the tool result -> the adapter's tool_policy_violation");
        check(result.firstTurn == RoleLoopFirstTurnKind::Accepted && !result.final.has_value() && result.turns[1].attempted
                && result.turns[1].mayHaveReachedTheServer(),
            tag + "the first reply stays recorded, the second turn was sent");
        check(result.turns[1].usage.has_value() && result.turns[1].usage->inputTokens == 10, tag + "the usage of the refused answer is kept");
    }
    {   // an undeclared tool on turn 0
        RealWorld world;
        world.http->reply(toolCallAnswer("call_1", "workspace_write_file", R"({"path":"x","content":"y"})"));
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "provider.invalid_response" && world.http->requests.size() == 1
                && !result.turns[1].attempted && !result.firstTurn.has_value(),
            tag + "an undeclared tool on turn 0 -> the adapter's invalid_response, no second POST");
    }
    {   // the read tool again on turn 1 (declared, not allowed there)
        RealWorld world;
        world.scriptFirst();
        world.http->reply(toolCallAnswer("call_99", kRoleLoopProbeReadToolName, readArguments));
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "agent_session.tool_policy_violation" && world.http->requests.size() == 2,
            tag + "a declared but forbidden call on turn 1 -> tool_policy_violation");
    }
    {   // an undeclared tool on turn 1
        RealWorld world;
        world.scriptFirst();
        world.http->reply(toolCallAnswer("call_99", "workspace_write_file", "{}"));
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "provider.invalid_response" && world.http->requests.size() == 2,
            tag + "an undeclared tool on turn 1 -> invalid_response");
    }
    {   // the terminal tool BEFORE the result, with valid arguments: the adapter allows it, the runner does not
        RealWorld world;
        world.http->reply(toolCallAnswer("call_55", terminal, finalTextFor(role, kContent)));
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::FirstTurnRejected && result.firstTurn == RoleLoopFirstTurnKind::PrematureTerminal
                && world.http->requests.size() == 1 && !result.turns[1].attempted,
            tag + "a premature terminal call is the runner's FirstTurnRejected, no second POST");
    }
    {   // a reused call id on turn 1 (the arguments are valid)
        RealWorld world;
        world.scriptFirst("call_77");
        world.scriptSecond(role, true, "call_77");
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == "provider.invalid_response" && world.http->requests.size() == 2
                && !result.verified() && !result.final.has_value(),
            tag + "a reused call id -> the adapter's invalid_response, never Verified");
    }
    {   // the output limit on turn 0, and on turn 1
        RealWorld first;
        first.http->reply(lengthAnswer());
        const auto cutFirst = first.run(role);
        check(cutFirst.outcome == RoleLoopProbeOutcome::OutputLimit && cutFirst.code.empty() && first.http->requests.size() == 1
                && cutFirst.turns[0].usage.has_value() && !cutFirst.firstTurn.has_value() && !cutFirst.turns[1].attempted,
            tag + "a first reply cut at the output limit -> OutputLimit with its usage");
        RealWorld second;
        second.scriptFirst();
        second.http->reply(lengthAnswer());
        const auto cutSecond = second.run(role);
        check(cutSecond.outcome == RoleLoopProbeOutcome::OutputLimit && second.http->requests.size() == 2 && cutSecond.turns[1].usage.has_value()
                && cutSecond.firstTurn == RoleLoopFirstTurnKind::Accepted && !cutSecond.final.has_value(),
            tag + "a terminal reply cut at the output limit -> OutputLimit, not a field mismatch");
    }
    {   // no usage: turn 0, turn 1, and a cut reply
        RealWorld first;
        first.http->reply(toolCallAnswer("call_77", kRoleLoopProbeReadToolName, readArguments, false));
        const auto noneFirst = first.run(role);
        check(noneFirst.outcome == RoleLoopProbeOutcome::TurnFailed && noneFirst.code == "provider.usage_unavailable" && first.http->requests.size() == 1
                && noneFirst.turns[0].mayHaveReachedTheServer() && !noneFirst.turns[0].usage.has_value(),
            tag + "no usage on turn 0 -> usage_unavailable, the usage stays unknown (not zero)");
        RealWorld second;
        second.scriptFirst();
        second.http->replyWith([role](const http::HttpRequest& request) {
            const json body = json::parse(request.body);
            const json resultContent = json::parse(body.at("messages").back().at("content").get<std::string>());
            return toolCallAnswer("call_88", terminalNameOf(role), finalTextFor(role, resultContent.at("content").get<std::string>()), false);
        });
        const auto noneSecond = second.run(role);
        check(noneSecond.outcome == RoleLoopProbeOutcome::TurnFailed && noneSecond.code == "provider.usage_unavailable" && second.http->requests.size() == 2
                && !noneSecond.turns[1].usage.has_value() && noneSecond.turns[0].usage.has_value() && !noneSecond.verified(),
            tag + "no usage on turn 1 -> usage_unavailable even though the fields were right, never Verified");
        RealWorld cut;
        cut.http->reply(lengthAnswer(false));
        const auto noneCut = cut.run(role);
        check(noneCut.outcome == RoleLoopProbeOutcome::TurnFailed && noneCut.code == "provider.usage_unavailable" && !noneCut.turns[0].usage.has_value(),
            tag + "a cut reply without usage -> usage_unavailable");
    }
    {   // a transport that ends without an answer, on each turn
        struct Refusal {
            http::TransportFailure failure;
            const char* code;
            bool provedNotSent;
        };
        const Refusal refusals[] = {
            {http::TransportFailure::ConnectFailed, "provider.network_error", false},
            {http::TransportFailure::RefusedByPolicy, "provider.address_policy_refused", true},
            {http::TransportFailure::TimedOut, "provider.timeout", false},
            {http::TransportFailure::Other, "provider.network_error", false},
        };
        for (const int turn : {0, 1}) {
            for (const Refusal& refusal : refusals) {
                RealWorld world;
                if (turn == 1) world.scriptFirst();
                world.http->replyTransportFailure(refusal.failure, std::string("down ") + kNoLeak);
                const auto result = world.run(role);
                const std::string what = tag + "transport " + refusal.code + " on turn " + std::to_string(turn) + ": ";
                check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == refusal.code && world.http->requests.size() == static_cast<std::size_t>(turn + 1),
                    what + "TurnFailed with the adapter's code");
                const auto& failed = result.turns[static_cast<std::size_t>(turn)];
                check(failed.attempted && failed.mayHaveReachedTheServer() == !refusal.provedNotSent && !failed.usage.has_value(),
                    what + "the dispatch fact is kept and the usage stays unknown");
                check(result.turns[0].attempted && result.turns[1].attempted == (turn == 1) && !resultMentions(result, "SECRET"),
                    what + "the other turn is untouched and no transport text is kept");
            }
            for (const int status : {500, 429}) {
                RealWorld world;
                if (turn == 1) world.scriptFirst();
                world.http->replyStatus(status, std::string("{\"error\":\"") + kNoLeak + "\"}");
                const auto result = world.run(role);
                check(result.outcome == RoleLoopProbeOutcome::TurnFailed && result.code == (status == 429 ? "provider.rate_limited" : "provider.request_failed")
                        && world.http->requests.size() == static_cast<std::size_t>(turn + 1) && !resultMentions(result, "SECRET"),
                    tag + "status " + std::to_string(status) + " on turn " + std::to_string(turn) + " -> its adapter code, no body text kept");
            }
        }
    }
    {   // a disabled provider: refused by the real admitting factory before any POST
        RealWorld world;
        mustVoid(world.catalog.service.setProviderEnabled(world.catalog.localId, false), "disable provider");
        world.scriptTwoTurns(role, true);
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::NotStarted && result.code == "provider.disabled" && world.http->requests.empty()
                && world.inner->calls == 0 && !result.turns[0].attempted,
            tag + "a disabled provider -> refused by the factory, no session, no POST");
    }
    {   // a disabled model (a second, non-default one)
        RealWorld world;
        const ModelId second = world.catalog.addModel(world.catalog.localId, "other:7b");
        world.catalog.grant(second);
        mustVoid(world.catalog.service.setModelEnabled(second, false), "disable model");
        world.scriptTwoTurns(role, true);
        auto request = world.catalog.requestFor(role);
        request.modelId = second;
        const auto result = world.runner->run(request, {});
        check(result.outcome == RoleLoopProbeOutcome::NotStarted && result.code == "model.disabled" && world.http->requests.empty()
                && world.inner->calls == 0 && !result.turns[0].attempted,
            tag + "a disabled model -> refused by the factory, no session, no POST");
    }
}

// The reviewer's case through the real adapter: the model is edited while the second POST is in flight and its answer fails the schema; the
// status is ConfigChanged (or Cancelled for a stop), the failed turn's facts are kept and the replaced end stays visible.
void adapterRecheckTests(RoleLoopProbeRole role)
{
    const std::string tag = std::string("B4 ") + roleLoopProbeRoleToken(role) + ": ";
    for (const bool schemaOk : {false, true}) {
        const std::string answerKind = schemaOk ? "a right final reply" : "a final reply that fails the schema";
        {   // a model edit during the second POST
            RealWorld world;
            world.scriptFirst();
            world.scriptSecond(role, schemaOk, "call_88", [&world] { mustVoid(world.catalog.service.setModelEnabled(world.catalog.modelId, true), "touch model"); });
            const auto result = world.run(role);
            check(result.outcome == RoleLoopProbeOutcome::ConfigChanged && result.code == "role_probe.config_changed" && !result.verified()
                    && world.http->requests.size() == 2,
                tag + answerKind + " + a model edit in the second POST -> ConfigChanged");
            check(result.overriddenOutcome == (schemaOk ? RoleLoopProbeOutcome::Verified : RoleLoopProbeOutcome::TurnFailed)
                    && result.overriddenCode == (schemaOk ? std::string {} : std::string("agent_session.arguments_schema_mismatch")),
                tag + answerKind + ": the replaced end stays visible");
            check(result.turns[1].attempted && result.turns[1].mayHaveReachedTheServer(), tag + answerKind + ": the second turn's dispatch is kept");
            if (!schemaOk) {
                check(result.diagnostic.available && result.diagnostic.turnIndex == 1 && result.diagnostic.afterToolResult
                        && result.diagnostic.toolName == terminalNameOf(role),
                    tag + "the diagnostic of the failed turn is kept");
            }
        }
        {   // a provider edit during the second POST
            RealWorld world;
            world.scriptFirst();
            world.scriptSecond(role, schemaOk, "call_88", [&world] { mustVoid(world.catalog.service.setProviderEnabled(world.catalog.localId, true), "touch provider"); });
            const auto result = world.run(role);
            check(result.outcome == RoleLoopProbeOutcome::ConfigChanged && !result.verified(),
                tag + answerKind + " + a provider edit in the second POST -> ConfigChanged");
        }
        {   // a stop during the second POST (the adapter still reports a refused answer as a refusal)
            RealWorld world;
            std::stop_source source;
            world.scriptFirst();
            world.scriptSecond(role, schemaOk, "call_88", [&source] { source.request_stop(); });
            const auto result = world.run(role, source.get_token());
            // A complete valid answer that arrives with a stop comes back from the adapter as StopRequested (already Cancelled); a refused one is a
            // failed turn that the runner replaces, and the refusal stays visible.
            check(result.outcome == RoleLoopProbeOutcome::Cancelled && !result.verified() && (schemaOk || result.overriddenOutcome.has_value()),
                tag + answerKind + " + a stop in the second POST -> Cancelled, never Verified");
        }
    }
    {   // an edit during the FIRST POST whose answer is a refusal of the adapter
        RealWorld world;
        world.http->script.push_back([&world](const http::HttpRequest&) {
            mustVoid(world.catalog.service.setModelEnabled(world.catalog.modelId, true), "touch model");
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = textAnswer("no tool today");
            return response;
        });
        const auto result = world.run(role);
        check(result.outcome == RoleLoopProbeOutcome::ConfigChanged && result.overriddenOutcome == RoleLoopProbeOutcome::TurnFailed
                && result.overriddenCode == "agent_session.tool_policy_violation" && world.http->requests.size() == 1,
            tag + "a model edit in the first POST whose answer is refused -> ConfigChanged, the refusal stays visible");
    }
}

void partB()
{
    for (const RoleLoopProbeRole role : kRoles) {
        protocolTests(role);
        schemaRefusalTests(role);
        adapterEndTests(role);
        adapterRecheckTests(role);
    }
}

void facadeTicketTests()
{
    World world;
    RoleLoopProbeService service(world.catalog.service, world.factory);
    const RoleLoopProbeKey planner {world.catalog.localId, world.catalog.modelId, RoleLoopProbeRole::Planner};
    const RoleLoopProbeKey worker {world.catalog.localId, world.catalog.modelId, RoleLoopProbeRole::Worker};
    check(service.snapshot(planner).freshness == RoleLoopProbeFreshness::NotChecked && service.list().empty(),
        "Facade: no result before a user request");

    auto old = must(service.start(planner), "accept Planner");
    const auto invalid = service.start({planner.providerId, {}, planner.role});
    check(!invalid.success() && invalid.error()->code == "role_probe.target_invalid"
            && service.snapshot(planner).generation == old.generation(),
        "Facade: an incomplete selection does not supersede an accepted ticket");
    check(service.snapshot(planner).freshness == RoleLoopProbeFreshness::Running && world.factory.calls == 0,
        "Facade: acceptance alone does not create a session");
    auto newer = must(service.start(worker), "accept Worker");
    check(service.run(old).status == RoleLoopProbeRunStatus::Superseded
            && service.snapshot(planner).freshness == RoleLoopProbeFreshness::NotChecked,
        "Facade: the newest request supersedes and removes the old record");
    check(service.cancel(newer) && service.run(newer).status == RoleLoopProbeRunStatus::Abandoned
            && service.list().empty() && world.factory.calls == 0,
        "Facade: cancelling the pending ticket leaves no result or session");

    auto changed = must(service.start(planner), "accept before model change");
    touchModel(world);
    const auto stale = service.run(changed);
    check(stale.status == RoleLoopProbeRunStatus::CompletedStale && stale.result.has_value()
            && stale.result->outcome == RoleLoopProbeOutcome::ConfigChanged
            && service.snapshot(planner).freshness == RoleLoopProbeFreshness::Stale && world.factory.calls == 0,
        "Facade: a catalog edit after acceptance is found before session creation");

    world.factory.failWith = common::Error {"provider.factory_refused", "private factory error"};
    auto refused = must(service.start(planner), "accept before factory refusal");
    const auto refusal = service.run(refused);
    const auto view = service.snapshot(planner);
    check(refusal.status == RoleLoopProbeRunStatus::Completed && refusal.result.has_value()
            && refusal.result->outcome == RoleLoopProbeOutcome::NotStarted && view.result.has_value()
            && view.result->code == "provider.factory_refused" && !view.verified() && world.state.begins == 0,
        "Facade: factory refusal is visible without starting a turn");
}

void facadeProtocolTests()
{
    RealWorld world;
    RoleLoopProbeService service(world.catalog.service, *world.factory);
    std::string previousMarker;
    for (const RoleLoopProbeRole role : kRoles) {
        const RoleLoopProbeKey key {world.catalog.localId, world.catalog.modelId, role};
        const auto firstIndex = world.http->requests.size();
        world.scriptTwoTurns(role, true);
        auto ticket = must(service.start(key), "accept facade protocol check");
        check(world.http->requests.size() == firstIndex, "Facade: no HTTP until the ticket is run");
        const auto report = service.run(ticket);
        const auto view = service.snapshot(key);
        check(report.status == RoleLoopProbeRunStatus::Completed && view.verified() && view.generation == ticket.generation()
                && view.result.has_value() && view.result->turns[0].usage.has_value() && view.result->turns[1].usage.has_value(),
            "Facade: the adapter's verified result and both usage reports are visible");
        check(world.http->requests.size() == firstIndex + 2, "Facade: both roles use the two-turn adapter");
        if (world.http->requests.size() != firstIndex + 2) return;
        const auto& first = world.http->requests[firstIndex];
        const auto& second = world.http->requests[firstIndex + 1];
        const auto firstBody = json::parse(first.body);
        const auto secondBody = json::parse(second.body);
        const auto toolResult = json::parse(secondBody.at("messages").back().at("content").get<std::string>());
        const auto content = toolResult.at("content").get<std::string>();
        const auto marker = content.substr(kRoleLoopProbeContentPrefix.size());
        check(content.starts_with(kRoleLoopProbeContentPrefix) && isValidRoleLoopProbeMarker(marker)
                && marker != previousMarker && !has(first.body, marker),
            "Facade: a new marker only enters the second request");
        previousMarker = marker;
        check(jeq(firstBody.at("model"), Catalog::kApiModel)
                && firstBody.at("max_tokens").get<std::uint64_t>() == roleLoopProbeOutputCeiling(role, Catalog::kStoredMaxOutput),
            "Facade: the stored model and the real role output limit reach the adapter");
        const auto expectedTimeout = role == RoleLoopProbeRole::Planner ? std::chrono::milliseconds {60'000} : kRoleLoopProbeDeadline;
        check(first.totalTimeout == expectedTimeout && second.totalTimeout == expectedTimeout,
            "Facade: the Planner timeout and the capped Worker timeout reach both requests");
    }

    const auto views = service.list();
    check(views.size() == 2 && views[0].verified() && views[1].verified()
            && views[0].key.role != views[1].key.role,
        "Facade: the list keeps both roles and resolves each role's current settings");

    mustVoid(world.catalog.service.setModelAgentToolAdmission(world.catalog.modelId, false), "revoke admission");
    check(service.snapshot({world.catalog.localId, world.catalog.modelId, RoleLoopProbeRole::Planner}).freshness == RoleLoopProbeFreshness::Stale,
        "Facade: a saved admission edit makes the old result stale");
    const RoleLoopProbeKey worker {world.catalog.localId, world.catalog.modelId, RoleLoopProbeRole::Worker};
    auto denied = must(service.start(worker), "accept check without admission");
    const auto refusal = service.run(denied);
    check(refusal.status == RoleLoopProbeRunStatus::Completed && refusal.result.has_value()
            && refusal.result->outcome == RoleLoopProbeOutcome::NotStarted && world.http->requests.size() == 4,
        "Facade: the real admission factory refuses before HTTP");
}

} // namespace

int main()
{
    try {
        partA();
        partB();
        facadeTicketTests();
        facadeProtocolTests();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    }
    std::cout << "RoleLoopProbeRunner_tests: " << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
