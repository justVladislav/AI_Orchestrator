// R1-B/C 3a: contract tests of the PURE role-loop scenario (RoleLoopProbeScenario) and of the shared output-limit formulas
// (ExecutionOutputLimits). No Qt, no HTTP, no SQLite, no file system, no threads, no sleeps, no session, no catalog, no Run.
//
// Every number, marker, path and argument text below is a LITERAL written here, never produced by walking the code under test. The REAL
// Planner and Worker terminal schemas are only built in memory (by the scenario) and are used through the pure validator that this target
// compiles in, so the literal "expected" final arguments are proved to be acceptable to the schema a model would really be given. What the
// scenario does NOT cover (real JSON on the wire, a text answer, a policy violation, a repeated call id inside a session, transport faults,
// cancellation, the deadline, configuration changes) belongs to the real-adapter and coordinator matrices of the next packages.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/application/execution/ExecutionOutputLimits.hpp"
#include "ai/application/providers/RoleLoopProbeScenario.hpp"
#include "ai/providers/IProviderAgentSession.hpp"
#include "ai/providers/ToolArgumentValidation.hpp"

#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace ai::application;
namespace providers = ai::providers;
using namespace std::chrono_literals;

namespace {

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

constexpr std::uint64_t kU64Max = std::numeric_limits<std::uint64_t>::max();

// The markers of the tests. kMarkerA is the marker of the run under test; kMarkerOld belongs to an earlier run.
const std::string kMarkerA = "mk-0123456789abcdeffedcba9876543210";
const std::string kMarkerOld = "mk-00000000000000000000000000000001";
const std::string kContentA = "probe-marker mk-0123456789abcdeffedcba9876543210";
const std::string kContentOld = "probe-marker mk-00000000000000000000000000000001";

RoleLoopProbePlan planFor(RoleLoopProbeRole role, const std::string& marker = kMarkerA, std::uint64_t modelMax = 0,
    std::chrono::milliseconds timeout = 240'000ms)
{
    RoleLoopProbeInputs inputs;
    inputs.role = role;
    inputs.marker = marker;
    inputs.modelMaxOutputTokens = modelMax;
    inputs.roleTurnTimeout = timeout;
    auto built = buildRoleLoopProbePlan(inputs);
    check(built.success(), "setup: the plan of a valid input is built");
    if (!built.success()) throw std::runtime_error("setup: plan not built");
    return built.value();
}

AgentToolCall callOf(const std::string& id, const std::string& tool, const std::string& arguments)
{
    AgentToolCall call;
    call.callId = id;
    call.toolName = tool;
    call.argumentsJson = arguments;
    return call;
}

std::vector<AgentToolCall> one(const std::string& id, const std::string& tool, const std::string& arguments)
{
    return {callOf(id, tool, arguments)};
}

// JSON string escaping for the test's own literals (quote, backslash and line feed: every other test character is printable ASCII).
std::string jsonString(const std::string& text)
{
    std::string out = "\"";
    for (const char c : text) {
        if (c == '\n') {
            out += std::string(1, '\\') + 'n';
            continue;
        }
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

const RoleLoopSchemaCheck kRealSchema = [](std::string_view schema, std::string_view arguments) {
    return providers::validateToolArguments(schema, arguments).success();
};

// ---- literal terminal arguments ---------------------------------------------------------------------------------------------------
std::string plannerTask(const std::string& objective, const std::string& assignee = "probe-worker",
    const std::string& criteriaJson = "[]")
{
    return std::string(R"J({"id":"t1","objective":)J") + jsonString(objective) + R"J(,"role":"worker","assigneeMemberId":)J"
        + jsonString(assignee) + R"J(,"dependencies":[],"writePaths":[],"baselineRequiredReadPaths":[],"proposedDependencyReadPaths":[],)J"
        + R"J("referencePaths":[],"excludedPaths":[],"deferredPaths":[],"acceptanceCriteria":)J" + criteriaJson
        + R"J(,"contextReferences":[],"requestedCapability":"inspect","acceptanceContract":{"schemaVersion":"execution-acceptance.v1",)J"
        + R"J("requirements":[{"id":"r1","description":"probe","requiredOutputs":[],"verificationKind":"inspect_paths",)J"
        + R"J("verificationProfileId":null,"verificationBuildProfileId":null,"verificationTargetId":null,"verificationArguments":[],)J"
        + R"J("required":true,"verificationBootstrapPending":false}]}})J";
}

std::string plannerFinal(const std::string& tasksJson, const std::string& coordinationJson = "[]")
{
    return std::string(R"J({"schemaVersion":"execution-manifest-draft.v1","coordinationTasks":)J") + coordinationJson
        + R"J(,"workTasks":[)J" + tasksJson
        + R"J(],"requestedMaxParallelism":1,"requestedTokenBudget":null,"requestedCostMicros":null,"bootstrapDeclaration":null})J";
}

std::string workerChange(const std::string& operation, const std::string& path, const std::string& sourceJson, const std::string& contentJson)
{
    return std::string(R"J({"change_id":"c1","operation":)J") + jsonString(operation) + R"J(,"relative_path":)J" + jsonString(path)
        + R"J(,"source_path":)J" + sourceJson + R"J(,"proposed_content":)J" + contentJson + "}";
}

std::string workerFinal(const std::string& changesJson, const std::string& summary = "probe")
{
    return std::string(R"J({"schemaVersion":"proposal-submission.v2","summary":)J") + jsonString(summary) + R"J(,"changes":[)J"
        + changesJson + "]}";
}

std::string goodPlannerFinal(const std::string& content = kContentA) { return plannerFinal(plannerTask(content)); }
std::string goodWorkerFinal(const std::string& content = kContentA)
{
    return workerFinal(workerChange("create", "probe/copy.txt", "null", jsonString(content)));
}

RoleLoopFinalKind finalKind(const RoleLoopProbePlan& plan, const std::string& arguments, bool withSchema = true)
{
    const auto calls = one("c9", plan.terminalToolName, arguments);
    return evaluateRoleLoopFinal(plan, calls, withSchema ? kRealSchema : RoleLoopSchemaCheck {}).kind;
}

// ---- tests ------------------------------------------------------------------------------------------------------------------------
void limitTests()
{
    // Planner: not configured (0) is the fixed 4096 and the Run budget is NOT applied to it; configured is min(model, budget, uint32 max).
    check(plannerSessionOutputCeiling(0, 64'000) == 4096, "planner limit: 0 -> 4096");
    check(plannerSessionOutputCeiling(0, 1000) == 4096, "planner limit: 0 with a budget below 4096 still gives 4096");
    check(plannerSessionOutputCeiling(8192, 64'000) == 8192, "planner limit: the model value below the budget");
    check(plannerSessionOutputCeiling(8192, 4000) == 4000, "planner limit: the budget below the model value");
    check(plannerSessionOutputCeiling(200'000, 128'000) == 128'000, "planner limit: the model value above the budget");
    check(plannerSessionOutputCeiling(1, 5) == 1, "planner limit: the smallest model value");
    check(plannerSessionOutputCeiling(5, 1) == 1, "planner limit: a budget of 1");
    check(plannerSessionOutputCeiling(kU64Max, kU64Max) == 4294967295U, "planner limit: capped at the 32-bit field");

    // Worker: the model value (or 4096) is raised to 16384 first, then capped by the Run budget.
    check(workerOutputCeiling(0, 64'000) == 16'384, "worker limit: 0 -> the floor 16384");
    check(workerOutputCeiling(4096, 64'000) == 16'384, "worker limit: 4096 is raised to 16384");
    check(workerOutputCeiling(20'000, 64'000) == 20'000, "worker limit: a model value above the floor");
    check(workerOutputCeiling(20'000, 10'000) == 10'000, "worker limit: the budget below the model value");
    check(workerOutputCeiling(0, 8000) == 8000, "worker limit: a budget below the floor wins");
    check(workerOutputCeiling(100'000, 128'000) == 100'000, "worker limit: a large model value under the hard ceiling");
    check(workerOutputCeiling(16'384, 16'384) == 16'384, "worker limit: model, floor and budget equal");
    check(workerOutputCeiling(16'384, 16'383) == 16'383, "worker limit: a budget one below the floor wins");

    // Without a Run the Backend's absolute ceiling 128000 stands in for the Run budget; the requested number is what is recorded.
    check(roleLoopProbeOutputCeiling(RoleLoopProbeRole::Planner, 0) == 4096, "probe limit: planner 0 -> 4096");
    check(roleLoopProbeOutputCeiling(RoleLoopProbeRole::Planner, 8192) == 8192, "probe limit: planner 8192");
    check(roleLoopProbeOutputCeiling(RoleLoopProbeRole::Planner, 128'000) == 128'000, "probe limit: planner 128000");
    check(roleLoopProbeOutputCeiling(RoleLoopProbeRole::Planner, 200'000) == 128'000, "probe limit: planner above the ceiling is capped");
    check(roleLoopProbeOutputCeiling(RoleLoopProbeRole::Worker, 0) == 16'384, "probe limit: worker 0 -> 16384");
    check(roleLoopProbeOutputCeiling(RoleLoopProbeRole::Worker, 4096) == 16'384, "probe limit: worker 4096 -> 16384");
    check(roleLoopProbeOutputCeiling(RoleLoopProbeRole::Worker, 30'000) == 30'000, "probe limit: worker 30000");
    check(roleLoopProbeOutputCeiling(RoleLoopProbeRole::Worker, 200'000) == 128'000, "probe limit: worker above the ceiling is capped");
    check(roleLoopProbeOutputCeiling(RoleLoopProbeRole::Worker, 128'000) == 128'000, "probe limit: worker 128000");
}

void markerTests()
{
    check(formatRoleLoopProbeMarker(0x0123456789abcdefULL, 0xfedcba9876543210ULL) == kMarkerA, "marker: golden format, hi first");
    check(formatRoleLoopProbeMarker(0, 1) == kMarkerOld, "marker: zero-padded to 32 digits");
    check(formatRoleLoopProbeMarker(0, 0) == "mk-00000000000000000000000000000000", "marker: all zero");
    check(formatRoleLoopProbeMarker(kU64Max, kU64Max) == "mk-ffffffffffffffffffffffffffffffff", "marker: all ones");
    check(kMarkerA.size() == 35 && kMarkerOld.size() == 35, "marker: 3 + 32 bytes");

    check(isValidRoleLoopProbeMarker(kMarkerA), "marker valid: golden");
    check(isValidRoleLoopProbeMarker(kMarkerOld), "marker valid: zero padded");
    check(!isValidRoleLoopProbeMarker(""), "marker invalid: empty");
    check(!isValidRoleLoopProbeMarker("mk-"), "marker invalid: prefix only");
    check(!isValidRoleLoopProbeMarker("mk-0123456789abcdeffedcba987654321"), "marker invalid: 31 digits");
    check(!isValidRoleLoopProbeMarker("mk-0123456789abcdeffedcba98765432100"), "marker invalid: 33 digits");
    check(!isValidRoleLoopProbeMarker("mk-0123456789ABCDEFfedcba9876543210"), "marker invalid: upper case");
    check(!isValidRoleLoopProbeMarker("mk-0123456789abcdeffedcba987654321g"), "marker invalid: a non-hex digit");
    check(!isValidRoleLoopProbeMarker("xx-0123456789abcdeffedcba9876543210"), "marker invalid: another prefix");
    check(!isValidRoleLoopProbeMarker("mk_0123456789abcdeffedcba9876543210"), "marker invalid: another separator");
    check(!isValidRoleLoopProbeMarker(std::string_view("mk-0123456789abcdeffedcba987654321\0", 35)), "marker invalid: a NUL byte");
}

void planRefusalTests()
{
    RoleLoopProbeInputs inputs;
    inputs.role = RoleLoopProbeRole::Planner;
    inputs.marker = kMarkerA;
    inputs.roleTurnTimeout = 60'000ms;

    auto badMarker = inputs;
    badMarker.marker = "mk-1";
    const auto badMarkerResult = buildRoleLoopProbePlan(badMarker);
    check(!badMarkerResult.success() && badMarkerResult.error()->code == "role_probe.marker_invalid", "plan refused: an invalid marker");

    auto noTimeout = inputs;
    noTimeout.roleTurnTimeout = 0ms;
    const auto noTimeoutResult = buildRoleLoopProbePlan(noTimeout);
    check(!noTimeoutResult.success() && noTimeoutResult.error()->code == "role_probe.timeout_invalid", "plan refused: a zero timeout");

    auto negative = inputs;
    negative.roleTurnTimeout = -5ms;
    const auto negativeResult = buildRoleLoopProbePlan(negative);
    check(!negativeResult.success() && negativeResult.error()->code == "role_probe.timeout_invalid", "plan refused: a negative timeout");

    check(buildRoleLoopProbePlan(inputs).success(), "plan built: the same inputs with a valid marker and timeout");
}

bool containsAnywhere(const RoleLoopProbePlan& plan, const std::string& needle)
{
    const auto& request = plan.sessionRequest;
    if (request.systemPrompt.find(needle) != std::string::npos || request.userContent.find(needle) != std::string::npos) return true;
    for (const auto& tool : request.tools) {
        if (tool.name.find(needle) != std::string::npos || tool.description.find(needle) != std::string::npos
            || tool.inputSchemaJson.find(needle) != std::string::npos)
            return true;
    }
    return false;
}

void planShapeTests(RoleLoopProbeRole role)
{
    const bool planner = role == RoleLoopProbeRole::Planner;
    const std::string who = planner ? "planner plan: " : "worker plan: ";
    auto plan = planFor(role);
    const auto& request = plan.sessionRequest;

    // The identity is the caller's: the plan leaves it empty, and the session contract accepts the plan once it is filled.
    check(request.providerId.empty() && request.modelId.empty() && request.apiModelId.empty(), who + "the model identity is left to the caller");
    plan.sessionRequest.providerId = "p1";
    plan.sessionRequest.modelId = "m1";
    plan.sessionRequest.apiModelId = "api-1";
    check(providers::validateSessionRequest(plan.sessionRequest).success(), who + "the session contract accepts it once the identity is set");

    check(plan.role == role, who + "the role is recorded");
    check(plan.terminalToolName == (planner ? "submit_execution_manifest_draft" : "propose_change_set"), who + "the terminal tool is the role's real one");
    check(request.tools.size() == 2, who + "exactly two tools");
    check(request.tools.size() == 2 && request.tools[0].name == "workspace_read_file", who + "the read tool comes first");
    check(request.tools.size() == 2 && request.tools[1].name == plan.terminalToolName, who + "the terminal tool comes second");
    check(request.tools.size() == 2 && request.tools[1].inputSchemaJson == plan.terminalSchemaJson, who + "the recorded schema is the advertised one");
    check(request.tools.size() == 2 && request.tools[0].readOnly && request.tools[1].readOnly, who + "every tool is read-only for the session contract");
    check(planner ? plan.terminalSchemaJson.find(R"J("enum":["probe-worker"])J") != std::string::npos
                  : plan.terminalSchemaJson.find(R"J("enum":["probe/copy.txt"])J") != std::string::npos,
        who + "the real schema carries the one synthetic assignee / the one allowed path");

    check(request.maxTurns == 2, who + "two turns");
    check(request.maxTotalToolCalls == 2, who + "two tool calls");
    check(request.maxToolCallsPerTurn == 1, who + "one call per turn");
    check(request.disallowParallelToolCalls, who + "parallel calls are not requested");

    check(request.firstTurnToolPolicy.has_value(), who + "the first turn has a policy");
    if (request.firstTurnToolPolicy.has_value()) {
        const auto& first = *request.firstTurnToolPolicy;
        check(first.allowedToolNames.size() == 2 && first.allowedToolNames[0] == "workspace_read_file"
                && first.allowedToolNames[1] == plan.terminalToolName,
            who + "the first turn names both tools (the adapter then sends tool_choice required)");
        check(first.disallowParallelToolCalls, who + "the first turn allows one call");
    }
    check(plan.secondTurnPolicy.allowedToolNames == std::vector<std::string> {plan.terminalToolName}, who + "the second turn names only the terminal tool");
    check(plan.secondTurnPolicy.disallowParallelToolCalls, who + "the second turn allows one call");

    check(plan.fileContent == kContentA, who + "the synthetic line is the fixed prefix plus the marker");
    check(request.systemPrompt.find("synthetic") != std::string::npos, who + "the system prompt says the data is synthetic");

    // The marker is hidden until the result: it is nowhere in anything the model is given before the read result.
    check(!containsAnywhere(plan, kMarkerA), who + "the marker is absent from the prompts and the tool definitions");
    check(!containsAnywhere(plan, "probe-marker"), who + "the line prefix is absent from the prompts and the tool definitions");

    // Both prompts say outright what the compared field must hold.
    const auto& user = request.userContent;
    check(user.find("workspace_read_file") != std::string::npos && user.find("\"probe/note.txt\"") != std::string::npos,
        who + "the prompt names the read tool and the exact path");
    check(user.find("ENTIRE value of the content field") != std::string::npos, who + "the prompt demands the ENTIRE content value");
    check(user.find("character for character") != std::string::npos, who + "the prompt demands a character-for-character copy");
    check(user.find(plan.terminalToolName) != std::string::npos, who + "the prompt names the terminal tool");
    check(planner ? (user.find("objective") != std::string::npos && user.find("probe-worker") != std::string::npos)
                  : (user.find("proposed_content") != std::string::npos && user.find("probe/copy.txt") != std::string::npos
                        && user.find("\"create\"") != std::string::npos),
        who + "the prompt names the compared field and the agreed synthetic action");
}

void planLimitTests()
{
    // Output limit: the probe's own formula, recorded as the requested number and carried into the session request.
    auto plannerDefault = planFor(RoleLoopProbeRole::Planner, kMarkerA, 0);
    check(plannerDefault.requestedOutputTokens == 4096 && plannerDefault.sessionRequest.maxOutputTokens == 4096, "limit: planner without a stored value asks 4096");
    auto plannerSet = planFor(RoleLoopProbeRole::Planner, kMarkerA, 32'768);
    check(plannerSet.requestedOutputTokens == 32'768 && plannerSet.sessionRequest.maxOutputTokens == 32'768, "limit: planner asks the stored value");
    auto plannerHuge = planFor(RoleLoopProbeRole::Planner, kMarkerA, 500'000);
    check(plannerHuge.requestedOutputTokens == 128'000 && plannerHuge.sessionRequest.maxOutputTokens == 128'000, "limit: planner is capped at 128000");
    auto workerLow = planFor(RoleLoopProbeRole::Worker, kMarkerA, 4096);
    check(workerLow.requestedOutputTokens == 16'384 && workerLow.sessionRequest.maxOutputTokens == 16'384, "limit: a worker with a stored 4096 asks 16384");
    auto workerNone = planFor(RoleLoopProbeRole::Worker, kMarkerA, 0);
    check(workerNone.requestedOutputTokens == 16'384, "limit: a worker without a stored value asks 16384");
    auto workerHigh = planFor(RoleLoopProbeRole::Worker, kMarkerA, 65'536);
    check(workerHigh.requestedOutputTokens == 65'536 && workerHigh.sessionRequest.maxOutputTokens == 65'536, "limit: a worker asks a stored value above the floor");

    // Turn timeout: the role's effective timeout, never above the 180 second bound of the whole check.
    check(planFor(RoleLoopProbeRole::Worker, kMarkerA, 0, 240'000ms).turnTimeout == 180'000ms, "timeout: 240 s is bounded to 180 s");
    check(planFor(RoleLoopProbeRole::Worker, kMarkerA, 0, 300'000ms).sessionRequest.turnTimeout == 180'000ms, "timeout: 300 s is bounded in the request");
    check(planFor(RoleLoopProbeRole::Planner, kMarkerA, 0, 60'000ms).turnTimeout == 60'000ms, "timeout: 60 s stays 60 s");
    check(planFor(RoleLoopProbeRole::Planner, kMarkerA, 0, 180'000ms).turnTimeout == 180'000ms, "timeout: 180 s stays 180 s");
    check(planFor(RoleLoopProbeRole::Planner, kMarkerA, 0, 1ms).sessionRequest.turnTimeout == 1ms, "timeout: 1 ms stays 1 ms");
    check(kRoleLoopProbeDeadline == 180'000ms, "the whole-check deadline is 180 s");
}

void planMarkerTests()
{
    const auto a = planFor(RoleLoopProbeRole::Planner, kMarkerA);
    const auto old = planFor(RoleLoopProbeRole::Planner, kMarkerOld);
    check(a.fileContent == kContentA && old.fileContent == kContentOld, "marker: each plan carries its own line");
    check(a.sessionRequest.userContent == old.sessionRequest.userContent && a.terminalSchemaJson == old.terminalSchemaJson,
        "marker: the model-facing text and schema do not depend on the marker");

    const auto resultA = makeRoleLoopProbeToolResult(a, callOf("c1", "workspace_read_file", R"J({"path":"probe/note.txt"})J"));
    const auto resultOld = makeRoleLoopProbeToolResult(old, callOf("c1", "workspace_read_file", R"J({"path":"probe/note.txt"})J"));
    check(resultA.contentJson != resultOld.contentJson, "marker: the result differs per run");
    check(resultA.contentJson.find(kMarkerA) != std::string::npos && resultOld.contentJson.find(kMarkerA) == std::string::npos,
        "marker: the marker first appears in the read result");
}

void firstTurnTests(RoleLoopProbeRole role)
{
    const std::string who = role == RoleLoopProbeRole::Planner ? "planner first turn: " : "worker first turn: ";
    const auto plan = planFor(role);
    const std::string read = "workspace_read_file";
    const std::string goodArguments = R"J({"path":"probe/note.txt"})J";

    const auto accepted = evaluateRoleLoopFirstTurn(plan, one("call_77", read, goodArguments));
    check(accepted.kind == RoleLoopFirstTurnKind::Accepted && accepted.callId == "call_77", who + "one correct read is accepted with its call id");
    check(evaluateRoleLoopFirstTurn(plan, one("x", read, R"J({"path":"probe/note.txt","extra":1})J")).kind == RoleLoopFirstTurnKind::Accepted,
        who + "extra keys are the adapter's schema check, not the scenario's");

    check(evaluateRoleLoopFirstTurn(plan, {}).kind == RoleLoopFirstTurnKind::NoToolCall, who + "no call");
    check(evaluateRoleLoopFirstTurn(plan, {callOf("a", read, goodArguments), callOf("b", read, goodArguments)}).kind
            == RoleLoopFirstTurnKind::MultipleCalls,
        who + "two reads");
    check(evaluateRoleLoopFirstTurn(plan, {callOf("a", read, goodArguments), callOf("b", plan.terminalToolName, "{}")}).kind
            == RoleLoopFirstTurnKind::MultipleCalls,
        who + "a read and the terminal in one reply");
    check(evaluateRoleLoopFirstTurn(plan, one("a", plan.terminalToolName, "{}")).kind == RoleLoopFirstTurnKind::PrematureTerminal,
        who + "the terminal tool before any result");
    check(evaluateRoleLoopFirstTurn(plan, one("a", "workspace_list_directory", R"J({"path":"probe"})J")).kind == RoleLoopFirstTurnKind::UnexpectedTool,
        who + "another read tool");
    check(evaluateRoleLoopFirstTurn(plan, one("a", "no_such_tool", "{}")).kind == RoleLoopFirstTurnKind::UnexpectedTool, who + "an unknown tool");

    const char* const wrongPaths[] = {R"J({"path":"probe/other.txt"})J", R"J({"path":"./probe/note.txt"})J", R"J({"path":"Probe/note.txt"})J",
        R"J({"path":"probe/note.txt "})J", R"J({"path":""})J", R"J({"path":1})J", R"J({"path":null})J", R"J({})J", "{", "[]", R"J("probe/note.txt")J", ""};
    for (const char* arguments : wrongPaths)
        check(evaluateRoleLoopFirstTurn(plan, one("a", read, arguments)).kind == RoleLoopFirstTurnKind::WrongReadPath,
            who + "a read with a wrong path or unreadable arguments is refused: '" + arguments + "'");
}

void toolResultTests()
{
    const auto plan = planFor(RoleLoopProbeRole::Worker);
    const std::string longId(200, 'k');
    for (const std::string& id : {std::string("call_1"), longId, std::string("a.b-c_d:9")}) {
        const auto result = makeRoleLoopProbeToolResult(plan, callOf(id, "workspace_read_file", R"J({"path":"probe/note.txt"})J"));
        check(result.callId == id, "result: the call id is copied unchanged (" + std::to_string(id.size()) + " bytes)");
        check(result.toolName == "workspace_read_file" && result.success && result.errorCode.empty() && !result.truncated,
            "result: tool name, success, no error, not truncated");
        check(result.returnedBytes == result.contentJson.size(), "result: returnedBytes is the content size");
    }
    const auto result = makeRoleLoopProbeToolResult(plan, callOf("c", "workspace_read_file", R"J({"path":"probe/note.txt"})J"));
    check(result.contentJson
            == R"J({"content":"probe-marker mk-0123456789abcdeffedcba9876543210","encoding":"utf-8","relativePath":"probe/note.txt","sizeBytes":48,"truncated":false})J",
        "result: the content JSON has the shape of the real workspace_read_file result (golden)");
    check(plan.fileContent.size() == 48, "result: the synthetic line is 48 bytes");
}

void finalGenericTests(RoleLoopProbeRole role)
{
    const bool planner = role == RoleLoopProbeRole::Planner;
    const std::string who = planner ? "planner final: " : "worker final: ";
    const auto plan = planFor(role);
    const std::string good = planner ? goodPlannerFinal() : goodWorkerFinal();

    // The expected final arguments are acceptable to the REAL schema. The pure scenario only reports that the fields match; "verified" is
    // the runner's verdict after the adapter's schema check (3c), so no result of this function is called verified.
    check(providers::validateToolArguments(plan.terminalSchemaJson, good).success(), who + "the literal expected arguments pass the real schema");
    check(finalKind(plan, good) == RoleLoopFinalKind::FieldsMatch, who + "fields match with the real schema checker");
    check(finalKind(plan, good, false) == RoleLoopFinalKind::FieldsMatch, who + "fields match without a checker (the schema is not checked here)");

    check(evaluateRoleLoopFinal(plan, {}, kRealSchema).kind == RoleLoopFinalKind::NoToolCall, who + "no call");
    check(evaluateRoleLoopFinal(plan, {callOf("a", plan.terminalToolName, good), callOf("b", plan.terminalToolName, good)}, kRealSchema).kind
            == RoleLoopFinalKind::MultipleCalls,
        who + "two terminal calls");
    check(evaluateRoleLoopFinal(plan, one("a", "workspace_read_file", R"J({"path":"probe/note.txt"})J"), kRealSchema).kind == RoleLoopFinalKind::WrongTool,
        who + "a second read instead of the terminal");
    check(evaluateRoleLoopFinal(plan, one("a", planner ? "propose_change_set" : "submit_execution_manifest_draft", good), kRealSchema).kind
            == RoleLoopFinalKind::WrongTool,
        who + "the other role's terminal tool");

    const char* const notJson[] = {"{", "", "[]", R"J("x")J", "1", "null", "true"};
    for (const char* arguments : notJson)
        check(finalKind(plan, arguments) == RoleLoopFinalKind::ArgumentsNotJson, who + "arguments that are not a JSON object: '" + arguments + "'");

    // The old marker of an earlier run, the right line in a neighbouring field and a marker-only value are not the line.
    check(finalKind(plan, planner ? goodPlannerFinal(kContentOld) : goodWorkerFinal(kContentOld)) == RoleLoopFinalKind::FieldMismatch,
        who + "the marker of an earlier run");
    check(finalKind(plan, planner ? goodPlannerFinal(kMarkerA) : goodWorkerFinal(kMarkerA)) == RoleLoopFinalKind::FieldMismatch,
        who + "the marker without the line prefix");
    check(finalKind(plan, planner ? goodPlannerFinal(kContentA + " ") : goodWorkerFinal(kContentA + " ")) == RoleLoopFinalKind::FieldMismatch,
        who + "the line plus a trailing space");
    check(finalKind(plan, planner ? goodPlannerFinal(" " + kContentA) : goodWorkerFinal(" " + kContentA)) == RoleLoopFinalKind::FieldMismatch,
        who + "the line behind a leading space");
    check(finalKind(plan, planner ? goodPlannerFinal("PROBE-MARKER MK-0123456789ABCDEFFEDCBA9876543210")
                                  : goodWorkerFinal("PROBE-MARKER MK-0123456789ABCDEFFEDCBA9876543210"))
            == RoleLoopFinalKind::FieldMismatch,
        who + "the line in upper case");
    check(finalKind(plan, planner ? goodPlannerFinal(kContentA.substr(0, kContentA.size() - 1)) : goodWorkerFinal(kContentA.substr(0, kContentA.size() - 1)))
            == RoleLoopFinalKind::FieldMismatch,
        who + "the line without its last character");
    check(finalKind(plan, planner ? goodPlannerFinal(kContentA + "\n") : goodWorkerFinal(kContentA + "\n")) == RoleLoopFinalKind::FieldMismatch,
        who + "the line plus a line break");
}

void plannerFinalTests()
{
    const auto plan = planFor(RoleLoopProbeRole::Planner);

    // The marker is right but sits in a neighbouring field: the objective is what is compared.
    const std::string neighbour = plannerFinal(plannerTask("a different objective", "probe-worker", "[" + jsonString(kContentA) + "]"));
    check(providers::validateToolArguments(plan.terminalSchemaJson, neighbour).success(), "planner final: the neighbour-field draft is schema-valid");
    check(finalKind(plan, neighbour) == RoleLoopFinalKind::FieldMismatch, "planner final: the right line in acceptanceCriteria does not count");

    const std::string roleField = plannerFinal(std::string(R"J({"id":"t1","objective":"x","role":)J") + jsonString(kContentA)
        + plannerTask("x").substr(plannerTask("x").find(R"J(,"assigneeMemberId")J")));
    check(finalKind(plan, roleField) == RoleLoopFinalKind::FieldMismatch, "planner final: the right line in the role field does not count");

    // Shape: exactly one work task for the synthetic member, no coordination tasks.
    check(finalKind(plan, plannerFinal(plannerTask(kContentA) + "," + plannerTask(kContentA))) == RoleLoopFinalKind::ShapeMismatch,
        "planner final: two work tasks");
    const std::string coordination = R"J([{"id":"k1","objective":"o","role":"r","dependencies":[]}])J";
    check(providers::validateToolArguments(plan.terminalSchemaJson, plannerFinal(plannerTask(kContentA), coordination)).success(),
        "planner final: the coordination draft is schema-valid");
    check(finalKind(plan, plannerFinal(plannerTask(kContentA), coordination)) == RoleLoopFinalKind::ShapeMismatch, "planner final: a coordination task");
    const std::string otherMember = plannerFinal(plannerTask(kContentA, "other-member"));
    check(finalKind(plan, otherMember) == RoleLoopFinalKind::SchemaRejected, "planner final: another assignee is refused by the real schema enum");
    check(finalKind(plan, otherMember, false) == RoleLoopFinalKind::ShapeMismatch, "planner final: another assignee is a shape mismatch without a checker");

    // The real schema refuses a draft without a required field, before the shape and field checks.
    const std::string missing = R"J({"schemaVersion":"execution-manifest-draft.v1","coordinationTasks":[],"workTasks":[],"requestedMaxParallelism":1})J";
    check(finalKind(plan, missing) == RoleLoopFinalKind::SchemaRejected, "planner final: a draft that misses required fields is schema-rejected");
    check(finalKind(plan, missing, false) == RoleLoopFinalKind::ShapeMismatch, "planner final: the same draft is a shape mismatch without a checker");

    // R1 3a review: the right objective and assignee but NO required schemaVersion. With an empty checker the pure scenario cannot see
    // the missing field, so it reports only a field match (never a verdict); the real checker refuses the very same arguments, which is
    // exactly the check the runner must make (3c) before it may call the result verified.
    const std::string noSchemaVersion = std::string(R"J({"coordinationTasks":[],"workTasks":[)J") + plannerTask(kContentA)
        + R"J(],"requestedMaxParallelism":1,"requestedTokenBudget":null,"requestedCostMicros":null,"bootstrapDeclaration":null})J";
    check(!providers::validateToolArguments(plan.terminalSchemaJson, noSchemaVersion).success(),
        "planner final: the draft without schemaVersion is refused by the real schema");
    check(finalKind(plan, noSchemaVersion, false) == RoleLoopFinalKind::FieldsMatch,
        "planner final: without a checker the draft without schemaVersion is only a field match, not a verdict");
    check(finalKind(plan, noSchemaVersion) == RoleLoopFinalKind::SchemaRejected,
        "planner final: with the real checker the draft without schemaVersion is schema-rejected");
}

void workerFinalTests()
{
    const auto plan = planFor(RoleLoopProbeRole::Worker);
    const std::string content = jsonString(kContentA);

    // The marker is right but sits in the summary: the proposed content is what is compared.
    const std::string neighbour = workerFinal(workerChange("create", "probe/copy.txt", "null", jsonString("something else")), kContentA);
    check(providers::validateToolArguments(plan.terminalSchemaJson, neighbour).success(), "worker final: the neighbour-field submission is schema-valid");
    check(finalKind(plan, neighbour) == RoleLoopFinalKind::FieldMismatch, "worker final: the right line in the summary does not count");
    check(finalKind(plan, workerFinal(workerChange("create", "probe/copy.txt", "null", "null"))) == RoleLoopFinalKind::FieldMismatch,
        "worker final: a null proposed content");

    // A model that copies the whole read result object instead of its content field.
    const std::string wholeResult = makeRoleLoopProbeToolResult(plan, callOf("c", "workspace_read_file", R"J({"path":"probe/note.txt"})J")).contentJson;
    check(finalKind(plan, workerFinal(workerChange("create", "probe/copy.txt", "null", jsonString(wholeResult)))) == RoleLoopFinalKind::FieldMismatch,
        "worker final: the whole read result as the content");

    // Shape: exactly one create of the agreed path with a null source.
    check(finalKind(plan, workerFinal(workerChange("modify", "probe/copy.txt", "null", content))) == RoleLoopFinalKind::ShapeMismatch,
        "worker final: a modify instead of a create");
    check(finalKind(plan, workerFinal(workerChange("create", "probe/copy.txt", jsonString("probe/copy.txt"), content))) == RoleLoopFinalKind::ShapeMismatch,
        "worker final: a create with a source path");
    check(finalKind(plan, workerFinal(workerChange("create", "probe/other.txt", "null", content))) == RoleLoopFinalKind::SchemaRejected,
        "worker final: another path is refused by the real schema enum");
    check(finalKind(plan, workerFinal(workerChange("create", "probe/other.txt", "null", content)), false) == RoleLoopFinalKind::ShapeMismatch,
        "worker final: another path is a shape mismatch without a checker");
    check(finalKind(plan, workerFinal(workerChange("create", "probe/copy.txt", "null", content) + "," + workerChange("create", "probe/copy.txt", "null", content)))
            == RoleLoopFinalKind::ShapeMismatch,
        "worker final: two changes");
    check(finalKind(plan, workerFinal("")) == RoleLoopFinalKind::ShapeMismatch, "worker final: no change at all");

    const std::string missing = R"J({"schemaVersion":"proposal-submission.v2","summary":"probe"})J";
    check(finalKind(plan, missing) == RoleLoopFinalKind::SchemaRejected, "worker final: a submission without changes is schema-rejected");
    check(finalKind(plan, missing, false) == RoleLoopFinalKind::ShapeMismatch, "worker final: the same submission is a shape mismatch without a checker");

    // R1 3a review: the right change but NO required schemaVersion (same reasoning as for the planner draft).
    const std::string noSchemaVersion = std::string(R"J({"summary":"probe","changes":[)J")
        + workerChange("create", "probe/copy.txt", "null", content) + "]}";
    check(!providers::validateToolArguments(plan.terminalSchemaJson, noSchemaVersion).success(),
        "worker final: the submission without schemaVersion is refused by the real schema");
    check(finalKind(plan, noSchemaVersion, false) == RoleLoopFinalKind::FieldsMatch,
        "worker final: without a checker the submission without schemaVersion is only a field match, not a verdict");
    check(finalKind(plan, noSchemaVersion) == RoleLoopFinalKind::SchemaRejected,
        "worker final: with the real checker the submission without schemaVersion is schema-rejected");
}

} // namespace

int main()
{
    try {
        limitTests();
        markerTests();
        planRefusalTests();
        planShapeTests(RoleLoopProbeRole::Planner);
        planShapeTests(RoleLoopProbeRole::Worker);
        planLimitTests();
        planMarkerTests();
        firstTurnTests(RoleLoopProbeRole::Planner);
        firstTurnTests(RoleLoopProbeRole::Worker);
        toolResultTests();
        finalGenericTests(RoleLoopProbeRole::Planner);
        finalGenericTests(RoleLoopProbeRole::Worker);
        plannerFinalTests();
        workerFinalTests();
        std::cout << "checks=" << checks << " failures=" << failures << '\n';
        return failures == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    } catch (...) {
        std::cerr << "UNKNOWN EXCEPTION\n";
        return 3;
    }
}
