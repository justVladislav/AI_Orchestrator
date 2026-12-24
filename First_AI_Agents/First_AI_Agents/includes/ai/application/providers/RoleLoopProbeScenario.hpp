#pragma once

#include "ai/application/agents/AgentToolTypes.hpp"
#include "ai/common/Result.hpp"
#include "ai/providers/ProviderAgentSessionTypes.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ai::application {

/**
 * R1-B/C 3a: the PURE part of the role-loop check - the synthetic tool cycle that shows whether one local model can, in one
 * role, call a read-only tool, receive its result under the same call id and then submit the role's real terminal tool.
 *
 * Nothing here talks to a provider, a catalog, a clock, a thread, a workspace, a database or a random source. The caller supplies
 * the marker (formatRoleLoopProbeMarker over its own entropy), the stored model's output limit and the role's effective turn
 * timeout, and later drives a real session with the plan. Everything below is a deterministic function of those inputs.
 *
 * The cycle (one call per turn is a restriction of THIS check; a real Worker may batch calls):
 *   turn 0  tools = workspace_read_file + the role's terminal tool, tool_choice required (a first-turn policy naming both). Exactly one
 *           call is accepted: workspace_read_file with path == kRoleLoopProbeReadPath.
 *   result  the application answers with a fixed result under the SAME call id; its content field is the synthetic line, which holds
 *           the marker. The marker appears nowhere before this result.
 *   turn 1  only the terminal tool is allowed (a named tool_choice). Planner: workTasks[0].objective equals the WHOLE synthetic line.
 *           Worker: changes[0].proposed_content equals the WHOLE synthetic line, as one create of kRoleLoopProbeWorkerCreatePath.
 * A marker found in any other field does not count. The check proves the protocol and the synthetic action only.
 */

enum class RoleLoopProbeRole : std::uint8_t { Planner, Worker };

// "planner" / "worker": the stable token of a role (also a part of any result key).
[[nodiscard]] const char* roleLoopProbeRoleToken(RoleLoopProbeRole role) noexcept;

inline constexpr const char* kRoleLoopProbeReadToolName = "workspace_read_file";
inline constexpr const char* kRoleLoopProbeReadPath = "probe/note.txt";
inline constexpr const char* kRoleLoopProbeWorkerCreatePath = "probe/copy.txt";
inline constexpr const char* kRoleLoopProbePlannerMemberId = "probe-worker";
// The synthetic line is kRoleLoopProbeContentPrefix + marker, one line of ASCII without a line break.
inline constexpr std::string_view kRoleLoopProbeContentPrefix = "probe-marker ";
// The whole cycle, queue wait for a local request slot included, is bounded by this (counted from the acceptance of the request).
inline constexpr std::chrono::milliseconds kRoleLoopProbeDeadline {180'000};
inline constexpr std::size_t kRoleLoopProbeMaxTurns = 2;
inline constexpr std::size_t kRoleLoopProbeMaxToolCalls = 2;

// The marker: "mk-" followed by exactly 32 lower-case hexadecimal digits (hi first, then lo). The caller owns the entropy.
[[nodiscard]] std::string formatRoleLoopProbeMarker(std::uint64_t hi, std::uint64_t lo);
[[nodiscard]] bool isValidRoleLoopProbeMarker(std::string_view marker) noexcept;

// The output limit a probe REALLY asks for without a Run: the same formulas as the role's real route (ExecutionOutputLimits.hpp), with the
// Backend's absolute ceiling (kProviderBudgetHardMaxOutputTokens, 128000) standing in for the missing Run budget. The result is recorded
// as the requested limit; for a Worker a stored value below 16384 is raised to 16384 first, exactly as in a Run.
[[nodiscard]] std::uint64_t roleLoopProbeOutputCeiling(RoleLoopProbeRole role, std::uint64_t modelMaxOutputTokens) noexcept;

struct RoleLoopProbeInputs {
    RoleLoopProbeRole role {RoleLoopProbeRole::Planner};
    std::string marker;                          // formatRoleLoopProbeMarker output; anything else is refused
    std::uint64_t modelMaxOutputTokens {0};      // the stored Model::maxOutputTokens (0: not configured)
    std::chrono::milliseconds roleTurnTimeout {0}; // the role's effective per-turn timeout, resolved by the caller; must be > 0
};

struct RoleLoopProbePlan {
    RoleLoopProbeRole role {RoleLoopProbeRole::Planner};
    // Complete except for the model identity: providerId, modelId and apiModelId are left empty for the caller (the stored identity of the
    // route that is being checked). firstTurnToolPolicy is set; maxTurns / calls / one call per turn / disallowParallelToolCalls are the
    // limits of the check.
    providers::ProviderAgentSessionRequest sessionRequest;
    // The policy of the one later turn: only the terminal tool, one call.
    providers::NextTurnToolPolicy secondTurnPolicy;
    std::string terminalToolName;
    std::string terminalSchemaJson;              // the exact schema the session advertises for the terminal tool
    std::string fileContent;                     // the synthetic line the result carries and the terminal must repeat
    std::uint64_t requestedOutputTokens {0};     // == sessionRequest.maxOutputTokens, kept as an explicit fact
    std::chrono::milliseconds turnTimeout {0};   // == sessionRequest.turnTimeout: min(roleTurnTimeout, kRoleLoopProbeDeadline)
};

// Failures: "role_probe.marker_invalid", "role_probe.timeout_invalid", "role_probe.tool_unavailable" (the registry or a schema builder
// produced nothing). Never throws for these.
[[nodiscard]] common::Result<RoleLoopProbePlan> buildRoleLoopProbePlan(const RoleLoopProbeInputs& inputs);

// ---- evaluation of the first reply ---------------------------------------------------------------------------------------------
enum class RoleLoopFirstTurnKind : std::uint8_t {
    Accepted,          // exactly one workspace_read_file call with path == kRoleLoopProbeReadPath
    NoToolCall,        // the reply holds no call
    MultipleCalls,     // more than one call
    PrematureTerminal, // the role's terminal tool before any result
    UnexpectedTool,    // any other tool name
    WrongReadPath      // workspace_read_file with another path, an unreadable argument text or a non-string path
};

struct RoleLoopFirstTurnEvaluation {
    RoleLoopFirstTurnKind kind {RoleLoopFirstTurnKind::NoToolCall};
    std::string callId;  // only for Accepted
};

[[nodiscard]] RoleLoopFirstTurnEvaluation evaluateRoleLoopFirstTurn(
    const RoleLoopProbePlan& plan, const std::vector<AgentToolCall>& calls);

// The fixed result for an ACCEPTED first call: the same callId and toolName, success, and a content JSON of the shape of the real
// workspace_read_file result (content, encoding, relativePath, sizeBytes, truncated). The only variable part is plan.fileContent.
[[nodiscard]] AgentToolResult makeRoleLoopProbeToolResult(const RoleLoopProbePlan& plan, const AgentToolCall& acceptedCall);

// ---- evaluation of the terminal reply ------------------------------------------------------------------------------------------
enum class RoleLoopFinalKind : std::uint8_t {
    // Shape and the compared field match. This is NOT a verdict: the pure scenario does not prove that the arguments satisfy the schema
    // (with an empty checker nothing was checked). The runner (3c) sets "verified" only after the adapter's own schema check succeeded.
    FieldsMatch,
    NoToolCall,       // the reply holds no call
    MultipleCalls,    // more than one call
    WrongTool,        // not the role's terminal tool
    ArgumentsNotJson, // the argument text is not a JSON object
    SchemaRejected,   // the supplied schema checker refused the arguments
    ShapeMismatch,    // the arguments differ from the agreed synthetic action (task / change count, operation, path, assignee ...)
    FieldMismatch     // the shape is right but the compared field is not the whole synthetic line
};

struct RoleLoopFinalEvaluation {
    RoleLoopFinalKind kind {RoleLoopFinalKind::NoToolCall};
};

// Returns true when the arguments are valid for the schema. An empty checker means "this function does not check the schema" (the
// application-validated adapter does, and the runner records that); a non-empty one is applied before the shape and field checks.
// Even with a checker the best result is FieldsMatch: the verdict belongs to the runner.
using RoleLoopSchemaCheck = std::function<bool(std::string_view schemaJson, std::string_view argumentsJson)>;

[[nodiscard]] RoleLoopFinalEvaluation evaluateRoleLoopFinal(
    const RoleLoopProbePlan& plan, const std::vector<AgentToolCall>& calls, const RoleLoopSchemaCheck& schemaCheck = {});

} // namespace ai::application
