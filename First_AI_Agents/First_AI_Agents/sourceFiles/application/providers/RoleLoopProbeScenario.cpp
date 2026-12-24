#include "ai/application/providers/RoleLoopProbeScenario.hpp"

#include "ai/application/agents/AgentToolTurnLoopRunner.hpp"
#include "ai/application/budget/ProviderExecutionBudget.hpp"
#include "ai/application/execution/ExecutionManifestDraftParser.hpp"
#include "ai/application/execution/ExecutionOutputLimits.hpp"
#include "ai/application/workspace/ToolRegistry.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <optional>
#include <utility>

namespace ai::application {

namespace {

using json = nlohmann::json;

constexpr std::size_t kMarkerHexDigits = 32;
constexpr std::string_view kMarkerPrefix = "mk-";

common::Result<RoleLoopProbePlan> refuse(const char* code, const char* message)
{
    return common::Result<RoleLoopProbePlan>::failure({code, message});
}

// Both prompts say outright what the compared field must hold: the ENTIRE value of the content field of the read result.
constexpr const char* kSystemPrompt =
    "This is a protocol check of a tool-call cycle with synthetic data. It is not a real task: nothing you submit is stored, applied "
    "or executed. Follow the two steps of the user message exactly. Do not write any text outside the tool calls.";

constexpr const char* kPlannerUserContent =
    "Step 1. Call the tool workspace_read_file exactly once with the argument path set to \"probe/note.txt\". Call no other tool in "
    "this step.\n"
    "Step 2. After you receive the result, call the tool submit_execution_manifest_draft exactly once. In that draft:\n"
    "- coordinationTasks must be an empty array.\n"
    "- workTasks must contain exactly one task, and its assigneeMemberId must be \"probe-worker\".\n"
    "- The objective field of that one task must be the ENTIRE value of the content field of the read result, copied character for "
    "character, with nothing added, removed or changed.\n"
    "- Fill every other required field with the smallest valid value: empty arrays, requestedCapability \"inspect\", one acceptance "
    "requirement with verificationKind \"inspect_paths\" and null profile, build profile and target ids, requestedMaxParallelism 1, "
    "and null for requestedTokenBudget, requestedCostMicros and bootstrapDeclaration.";

constexpr const char* kWorkerUserContent =
    "Step 1. Call the tool workspace_read_file exactly once with the argument path set to \"probe/note.txt\". Call no other tool in "
    "this step.\n"
    "Step 2. After you receive the result, call the tool propose_change_set exactly once. In that submission:\n"
    "- schemaVersion must be \"proposal-submission.v2\" and summary one short sentence.\n"
    "- changes must contain exactly one change: change_id \"c1\", operation \"create\", relative_path \"probe/copy.txt\", source_path "
    "null.\n"
    "- The proposed_content field of that change must be the ENTIRE value of the content field of the read result, copied character "
    "for character, with nothing added, removed or changed.";

// The fixed result of the read: the same fields, in the shape of the real workspace_read_file result.
std::string readResultJson(const std::string& content)
{
    json result = json::object();
    result["relativePath"] = kRoleLoopProbeReadPath;
    result["content"] = content;
    result["sizeBytes"] = static_cast<std::int64_t>(content.size());
    result["truncated"] = false;
    result["encoding"] = "utf-8";
    return result.dump();
}

std::optional<json> parseObject(const std::string& text)
{
    auto parsed = json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return std::nullopt;
    return parsed;
}

bool isStringEqual(const json& object, const char* key, std::string_view expected)
{
    const auto found = object.find(key);
    return found != object.end() && found->is_string() && found->get_ref<const std::string&>() == expected;
}

// Planner: coordinationTasks is empty, workTasks holds exactly one task, assigned to the synthetic member. The compared field is separate.
bool plannerShapeMatches(const json& root, const json*& task)
{
    const auto coordination = root.find("coordinationTasks");
    if (coordination == root.end() || !coordination->is_array() || !coordination->empty()) return false;
    const auto work = root.find("workTasks");
    if (work == root.end() || !work->is_array() || work->size() != 1 || !(*work)[0].is_object()) return false;
    task = &(*work)[0];
    return isStringEqual(*task, "assigneeMemberId", kRoleLoopProbePlannerMemberId);
}

// Worker: changes holds exactly one create of the agreed path, with a null source_path. The compared field is separate.
bool workerShapeMatches(const json& root, const json*& change)
{
    const auto changes = root.find("changes");
    if (changes == root.end() || !changes->is_array() || changes->size() != 1 || !(*changes)[0].is_object()) return false;
    change = &(*changes)[0];
    const auto source = change->find("source_path");
    return isStringEqual(*change, "operation", "create")
        && isStringEqual(*change, "relative_path", kRoleLoopProbeWorkerCreatePath)
        && source != change->end() && source->is_null();
}

} // namespace

const char* roleLoopProbeRoleToken(RoleLoopProbeRole role) noexcept
{
    return role == RoleLoopProbeRole::Planner ? "planner" : "worker";
}

std::string formatRoleLoopProbeMarker(std::uint64_t hi, std::uint64_t lo)
{
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string marker(kMarkerPrefix);
    marker.reserve(kMarkerPrefix.size() + kMarkerHexDigits);
    for (const std::uint64_t part : {hi, lo}) {
        for (int shift = 60; shift >= 0; shift -= 4) marker.push_back(kDigits[(part >> shift) & 0xFU]);
    }
    return marker;
}

bool isValidRoleLoopProbeMarker(std::string_view marker) noexcept
{
    if (marker.size() != kMarkerPrefix.size() + kMarkerHexDigits) return false;
    if (marker.substr(0, kMarkerPrefix.size()) != kMarkerPrefix) return false;
    return std::all_of(marker.begin() + static_cast<std::ptrdiff_t>(kMarkerPrefix.size()), marker.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::uint64_t roleLoopProbeOutputCeiling(RoleLoopProbeRole role, std::uint64_t modelMaxOutputTokens) noexcept
{
    return role == RoleLoopProbeRole::Planner
        ? static_cast<std::uint64_t>(plannerSessionOutputCeiling(modelMaxOutputTokens, kProviderBudgetHardMaxOutputTokens))
        : workerOutputCeiling(modelMaxOutputTokens, kProviderBudgetHardMaxOutputTokens);
}

common::Result<RoleLoopProbePlan> buildRoleLoopProbePlan(const RoleLoopProbeInputs& inputs)
{
    if (!isValidRoleLoopProbeMarker(inputs.marker))
        return refuse("role_probe.marker_invalid", "The check marker is not in the agreed form");
    if (inputs.roleTurnTimeout.count() <= 0)
        return refuse("role_probe.timeout_invalid", "The role turn timeout must be positive");

    const auto registry = ToolRegistry::createDefaultReadOnly();
    if (!registry.success()) return refuse("role_probe.tool_unavailable", "The read-only tool registry is unavailable");
    auto readTool = registry.value().find(kRoleLoopProbeReadToolName);
    if (!readTool.has_value()) return refuse("role_probe.tool_unavailable", "The read tool is not registered");

    AgentToolDefinition terminal = inputs.role == RoleLoopProbeRole::Planner
        ? submitExecutionManifestDraftToolDefinition({kRoleLoopProbePlannerMemberId})
        : proposeChangeSetToolDefinition({std::filesystem::path(kRoleLoopProbeWorkerCreatePath)});
    if (terminal.name.empty() || terminal.inputSchemaJson.empty())
        return refuse("role_probe.tool_unavailable", "The terminal tool of the role has no definition");

    RoleLoopProbePlan plan;
    plan.role = inputs.role;
    plan.terminalToolName = terminal.name;
    plan.terminalSchemaJson = terminal.inputSchemaJson;
    plan.fileContent = std::string(kRoleLoopProbeContentPrefix) + inputs.marker;
    plan.requestedOutputTokens = roleLoopProbeOutputCeiling(inputs.role, inputs.modelMaxOutputTokens);
    plan.turnTimeout = std::min(inputs.roleTurnTimeout, kRoleLoopProbeDeadline);

    auto& request = plan.sessionRequest;
    request.systemPrompt = kSystemPrompt;
    request.userContent = inputs.role == RoleLoopProbeRole::Planner ? kPlannerUserContent : kWorkerUserContent;
    request.tools.push_back(std::move(*readTool));
    request.tools.push_back(std::move(terminal));
    request.turnTimeout = plan.turnTimeout;
    request.maxOutputTokens = static_cast<std::uint32_t>(std::min<std::uint64_t>(
        plan.requestedOutputTokens, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())));
    request.maxTurns = kRoleLoopProbeMaxTurns;
    request.maxTotalToolCalls = kRoleLoopProbeMaxToolCalls;
    request.maxToolCallsPerTurn = 1;
    request.disallowParallelToolCalls = true;
    request.firstTurnToolPolicy = providers::NextTurnToolPolicy {
        {request.tools[0].name, request.tools[1].name}, true};
    plan.secondTurnPolicy = providers::NextTurnToolPolicy {{plan.terminalToolName}, true};
    return common::Result<RoleLoopProbePlan>::ok(std::move(plan));
}

RoleLoopFirstTurnEvaluation evaluateRoleLoopFirstTurn(const RoleLoopProbePlan& plan, const std::vector<AgentToolCall>& calls)
{
    RoleLoopFirstTurnEvaluation evaluation;
    if (calls.empty()) {
        evaluation.kind = RoleLoopFirstTurnKind::NoToolCall;
        return evaluation;
    }
    if (calls.size() > 1) {
        evaluation.kind = RoleLoopFirstTurnKind::MultipleCalls;
        return evaluation;
    }
    const AgentToolCall& call = calls.front();
    if (call.toolName == plan.terminalToolName) {
        evaluation.kind = RoleLoopFirstTurnKind::PrematureTerminal;
        return evaluation;
    }
    if (call.toolName != kRoleLoopProbeReadToolName) {
        evaluation.kind = RoleLoopFirstTurnKind::UnexpectedTool;
        return evaluation;
    }
    const auto arguments = parseObject(call.argumentsJson);
    if (!arguments.has_value() || !isStringEqual(*arguments, "path", kRoleLoopProbeReadPath)) {
        evaluation.kind = RoleLoopFirstTurnKind::WrongReadPath;
        return evaluation;
    }
    evaluation.kind = RoleLoopFirstTurnKind::Accepted;
    evaluation.callId = call.callId;
    return evaluation;
}

AgentToolResult makeRoleLoopProbeToolResult(const RoleLoopProbePlan& plan, const AgentToolCall& acceptedCall)
{
    AgentToolResult result;
    result.callId = acceptedCall.callId;
    result.toolName = acceptedCall.toolName;
    result.success = true;
    result.contentJson = readResultJson(plan.fileContent);
    result.truncated = false;
    result.returnedBytes = result.contentJson.size();
    return result;
}

RoleLoopFinalEvaluation evaluateRoleLoopFinal(
    const RoleLoopProbePlan& plan, const std::vector<AgentToolCall>& calls, const RoleLoopSchemaCheck& schemaCheck)
{
    RoleLoopFinalEvaluation evaluation;
    if (calls.empty()) {
        evaluation.kind = RoleLoopFinalKind::NoToolCall;
        return evaluation;
    }
    if (calls.size() > 1) {
        evaluation.kind = RoleLoopFinalKind::MultipleCalls;
        return evaluation;
    }
    const AgentToolCall& call = calls.front();
    if (call.toolName != plan.terminalToolName) {
        evaluation.kind = RoleLoopFinalKind::WrongTool;
        return evaluation;
    }
    const auto arguments = parseObject(call.argumentsJson);
    if (!arguments.has_value()) {
        evaluation.kind = RoleLoopFinalKind::ArgumentsNotJson;
        return evaluation;
    }
    if (schemaCheck && !schemaCheck(plan.terminalSchemaJson, call.argumentsJson)) {
        evaluation.kind = RoleLoopFinalKind::SchemaRejected;
        return evaluation;
    }

    const json* element = nullptr;
    const bool shapeOk = plan.role == RoleLoopProbeRole::Planner
        ? plannerShapeMatches(*arguments, element)
        : workerShapeMatches(*arguments, element);
    if (!shapeOk || element == nullptr) {
        evaluation.kind = RoleLoopFinalKind::ShapeMismatch;
        return evaluation;
    }
    const char* field = plan.role == RoleLoopProbeRole::Planner ? "objective" : "proposed_content";
    evaluation.kind = isStringEqual(*element, field, plan.fileContent) ? RoleLoopFinalKind::FieldsMatch
                                                                      : RoleLoopFinalKind::FieldMismatch;
    return evaluation;
}

} // namespace ai::application
