#pragma once

// Pure JSON <-> provider-neutral conversions for the OpenAI-compatible (Chat Completions) agent session. No HTTP, no state,
// no catalog: every function is a deterministic function of its arguments. Stored messages are SERIALIZED JSON strings, so
// no JSON library type reaches this header or any Application DTO.
//
// Closed failure codes of this component (all fixed text, never a prompt, an argument, a result, a key or raw server text):
//   agent_session.strict_schema_unsupported  a tool asks for provider-enforced strict schemas (not confirmed for these servers); only
//                                            under the default policy (L4-d: ValidateInApplication accepts it and validates instead)
//   agent_session.schema_policy_invalid      the CompatibleToolSchemaPolicy value is none of the two named ones
//   agent_session.invalid_tool_definition    empty tool name, empty / non-JSON / non-object input schema
//   agent_session.invalid_utf8               text that cannot be serialized as UTF-8 JSON
//   provider.invalid_response                the response is not a usable single assistant turn (see decodeResponse)
//   provider.usage_unavailable               complete usage is missing or malformed
//   agent_session.tool_policy_violation      the server ignored the tool policy that was sent

#include "ai/application/agents/AgentToolTypes.hpp"
#include "ai/common/Result.hpp"
#include "ai/providers/CompatibleToolSchemaPolicy.hpp"
#include "ai/providers/ProviderAgentSessionTypes.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ai::providers::agent_compat_detail {

/// The `tools` array: one `{"type":"function","function":{name,description,parameters}}` per definition, in the given
/// order. `allowedNames` empty means "every definition"; otherwise only those names (the caller validated them).
/// This overload is the default policy (PreserveStrictRequirements): a strict definition is refused.
[[nodiscard]] common::Result<std::string> encodeTools(
    const std::vector<application::AgentToolDefinition>& tools, const std::vector<std::string>& allowedNames);

/// The same with an explicit schema policy (L4-d). PreserveStrictRequirements is identical to the overload above. ValidateInApplication
/// does not refuse a strict definition: its schema is sent as the function `parameters` with the SAME JSON content (the text is parsed and
/// serialised again, so whitespace and key order may differ; no constraint is trimmed or normalised,
/// never a provider-side `strict` marker, never `strict:false`) and the application validates every returned call's arguments instead
/// (a different guarantee: see CompatibleToolSchemaPolicy.hpp). An unknown enum value is `agent_session.schema_policy_invalid`.
[[nodiscard]] common::Result<std::string> encodeTools(
    const std::vector<application::AgentToolDefinition>& tools,
    const std::vector<std::string>& allowedNames,
    CompatibleToolSchemaPolicy policy);

/// `{"role":"user","content":...}` as serialized JSON.
[[nodiscard]] common::Result<std::string> encodeUserMessage(const std::string& content);

/// `{"role":"tool","tool_call_id":...,"content":<string>}`. Success: contentJson, empty -> "{}". Failure:
/// "error: <errorCode or 'tool execution failed'>" plus "\n<contentJson>" when there is one. The output is data, never an
/// instruction: it only ever travels as the content of a tool message.
[[nodiscard]] common::Result<std::string> encodeToolResultMessage(const application::AgentToolResult& result);

/// The request body (compact JSON, keys in nlohmann's alphabetical order): `max_tokens`, `messages` (the system prompt first
/// when non-empty, then the stored history), `model`, `stream:false`, `temperature` and - when `toolsJson` is not empty -
/// `tools` and `tool_choice` ("required", or the named function when `forcedTool` is set), plus `parallel_tool_calls:false`
/// when `disableParallel`.
[[nodiscard]] common::Result<std::string> buildRequestBody(
    const std::string& model,
    const std::string& systemPrompt,
    const std::vector<std::string>& historyMessages,
    const std::string& toolsJson,
    const std::optional<std::string>& forcedTool,
    bool disableParallel,
    std::uint32_t maxOutputTokens,
    double temperature);

/// What the session trusts about the turn it just sent; the server's own words never replace any of it.
struct TurnExpectation {
    std::size_t turnIndex {0};
    /// Every tool name advertised at the start of the session (empty: no tools, a plain Stop is the only valid end).
    std::vector<std::string> declaredTools;
    /// The names that were actually sent for THIS turn (a subset of declaredTools; equal to it without a policy).
    std::vector<std::string> allowedTools;
    /// Set when exactly one tool was forced by name.
    std::optional<std::string> forcedTool;
    /// parallel_tool_calls:false was sent: more than one call is a policy violation.
    bool atMostOneCall {false};
    std::uint32_t requestedMaxOutputTokens {0};
};

struct DecodedTurn {
    /// Finish reason, text, calls (turnIndex/ordinal from the expectation), complete usage, diagnostics. Never an Error turn.
    ProviderAgentTurnResponse response;
    /// The assistant message to append to the history (role, content as text or "", tool_calls with the exact argument
    /// strings, string reasoning fields kept for the same server). Empty unless the finish reason is ToolUse.
    std::string assistantMessageJson;
};

/// Reads ONE successful (HTTP 2xx) response. Order of defects: shape and finish_reason -> (length: usage, then
/// MaxOutputTokens, no call is ever released) -> well-formedness of every tool call and of the content -> finish/calls
/// consistency -> usage -> tool policy. Valid tool_calls make a ToolUse even beside finish_reason "stop". Legacy
/// function_call and any other finish_reason are provider.invalid_response; reasoning never becomes assistant text.
/// L4-h B1: what decodeResponse can tell about a refused answer beyond its error. Filled ONLY by the tool-policy refusals, AFTER the
/// strict usage read succeeded (the usage of a policy-violating answer was reported and is real); every earlier defect leaves it empty.
struct DecodeFailureFacts {
    std::optional<models::TokenUsage> reportedUsage;
};

/// `failureFacts` (optional) is cleared first. On success both complete answers carry usageExplicitlyReported == true.
[[nodiscard]] common::Result<DecodedTurn> decodeResponse(
    std::string_view body, const TurnExpectation& expectation, DecodeFailureFacts* failureFacts = nullptr);

} // namespace ai::providers::agent_compat_detail
