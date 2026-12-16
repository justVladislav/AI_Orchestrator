#include "ai/providers/OpenAICompatibleAgentCodec.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <exception>
#include <limits>
#include <set>
#include <utility>

namespace ai::providers::agent_compat_detail {

namespace {

constexpr const char* kInvalidResponse = "provider.invalid_response";
constexpr const char* kUsageUnavailable = "provider.usage_unavailable";
constexpr const char* kPolicyViolation = "agent_session.tool_policy_violation";

template <typename T>
common::Result<T> fail(const char* code, const char* message)
{
    return common::Result<T>::failure({code, message});
}

template <typename T>
common::Result<T> invalidResponse(const char* message = "The server response is not a usable assistant turn")
{
    return fail<T>(kInvalidResponse, message);
}

// A present, non-null member.
const nlohmann::json* member(const nlohmann::json& object, const char* key)
{
    const auto found = object.find(key);
    if (found == object.end() || found->is_null()) return nullptr;
    return &*found;
}

// Only a real non-negative integer that fits std::uint64_t (fractions, exponents, negatives and values above the range are
// never converted, an absent field is never read as 0).
std::optional<std::uint64_t> counter(const nlohmann::json& object, const char* key)
{
    const nlohmann::json* value = member(object, key);
    if (value == nullptr || !value->is_number_unsigned()) return std::nullopt;
    return value->get<std::uint64_t>();
}

std::optional<models::TokenUsage> readUsage(const nlohmann::json& root)
{
    const nlohmann::json* usage = member(root, "usage");
    if (usage == nullptr || !usage->is_object()) return std::nullopt;
    const auto prompt = counter(*usage, "prompt_tokens");
    const auto completion = counter(*usage, "completion_tokens");
    if (!prompt.has_value() || !completion.has_value()) return std::nullopt;
    if (usage->contains("total_tokens")) {
        const auto total = counter(*usage, "total_tokens");
        if (!total.has_value()) return std::nullopt;
        if (*prompt > std::numeric_limits<std::uint64_t>::max() - *completion || *prompt + *completion != *total) return std::nullopt;
    }
    models::TokenUsage result;
    result.inputTokens = *prompt;
    result.outputTokens = *completion;
    return result;
}

bool contains(const std::vector<std::string>& names, const std::string& name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

// One serialized JSON value; invalid UTF-8 in any string throws and is mapped by the callers.
common::Result<std::string> dumpMessage(const nlohmann::json& message)
{
    try {
        return common::Result<std::string>::ok(message.dump());
    } catch (const std::exception&) {
        return fail<std::string>("agent_session.invalid_utf8", "The text is not valid UTF-8 and cannot be sent");
    }
}

} // namespace

common::Result<std::string> encodeTools(
    const std::vector<application::AgentToolDefinition>& tools, const std::vector<std::string>& allowedNames)
{
    return encodeTools(tools, allowedNames, CompatibleToolSchemaPolicy::PreserveStrictRequirements);
}

common::Result<std::string> encodeTools(
    const std::vector<application::AgentToolDefinition>& tools,
    const std::vector<std::string>& allowedNames,
    CompatibleToolSchemaPolicy policy)
{
    if (!isKnownCompatibleToolSchemaPolicy(policy)) {
        return fail<std::string>("agent_session.schema_policy_invalid", "The tool schema policy is not a known guarantee");
    }
    const bool refuseStrict = policy == CompatibleToolSchemaPolicy::PreserveStrictRequirements;
    auto array = nlohmann::json::array();
    for (const auto& definition : tools) {
        if (!allowedNames.empty() && !contains(allowedNames, definition.name)) continue;
        if (refuseStrict && definition.strictInputSchema) {
            return fail<std::string>("agent_session.strict_schema_unsupported",
                "Provider-enforced strict tool schemas are not supported by this adapter");
        }
        if (definition.name.empty() || definition.inputSchemaJson.empty()) {
            return fail<std::string>("agent_session.invalid_tool_definition", "A tool needs a name and a JSON object input schema");
        }
        nlohmann::json schema = nlohmann::json::parse(definition.inputSchemaJson, nullptr, false);
        if (schema.is_discarded() || !schema.is_object()) {
            return fail<std::string>("agent_session.invalid_tool_definition", "A tool needs a name and a JSON object input schema");
        }
        array.push_back({{"type", "function"},
            {"function", {{"name", definition.name}, {"description", definition.description}, {"parameters", std::move(schema)}}}});
    }
    std::string text;
    try {
        text = array.dump();
    } catch (const std::exception&) {
        return fail<std::string>("agent_session.invalid_utf8", "The text is not valid UTF-8 and cannot be sent");
    }
    return common::Result<std::string>::ok(std::move(text));
}

common::Result<std::string> encodeUserMessage(const std::string& content)
{
    return dumpMessage({{"role", "user"}, {"content", content}});
}

common::Result<std::string> encodeToolResultMessage(const application::AgentToolResult& result)
{
    std::string content;
    if (result.success) {
        content = result.contentJson.empty() ? std::string("{}") : result.contentJson;
    } else {
        content = "error: " + (result.errorCode.empty() ? std::string("tool execution failed") : result.errorCode);
        if (!result.contentJson.empty()) content += "\n" + result.contentJson;
    }
    return dumpMessage({{"role", "tool"}, {"tool_call_id", result.callId}, {"content", std::move(content)}});
}

common::Result<std::string> buildRequestBody(
    const std::string& model,
    const std::string& systemPrompt,
    const std::vector<std::string>& historyMessages,
    const std::string& toolsJson,
    const std::optional<std::string>& forcedTool,
    bool disableParallel,
    std::uint32_t maxOutputTokens,
    double temperature)
{
    nlohmann::json body;
    auto messages = nlohmann::json::array();
    if (!systemPrompt.empty()) messages.push_back({{"role", "system"}, {"content", systemPrompt}});
    for (const std::string& stored : historyMessages) {
        nlohmann::json message = nlohmann::json::parse(stored, nullptr, false);
        if (message.is_discarded()) return fail<std::string>("agent_session.invalid_utf8", "The stored history cannot be sent");
        messages.push_back(std::move(message));
    }
    body["model"] = model;
    body["messages"] = std::move(messages);
    body["stream"] = false;
    body["max_tokens"] = maxOutputTokens;
    body["temperature"] = temperature;
    if (!toolsJson.empty()) {
        body["tools"] = nlohmann::json::parse(toolsJson, nullptr, false);
        body["tool_choice"] = forcedTool.has_value()
            ? nlohmann::json {{"type", "function"}, {"function", {{"name", *forcedTool}}}}
            : nlohmann::json("required");
        if (disableParallel) body["parallel_tool_calls"] = false;
    }
    return dumpMessage(body);
}

common::Result<DecodedTurn> decodeResponse(std::string_view body, const TurnExpectation& expectation, DecodeFailureFacts* failureFacts)
{
    using Result = common::Result<DecodedTurn>;
    if (failureFacts != nullptr) *failureFacts = {};
    const nlohmann::json root = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
    if (root.is_discarded() || !root.is_object()) return invalidResponse<DecodedTurn>();

    // ---- shape and finish_reason -------------------------------------------------------------------------------------
    const nlohmann::json* choices = member(root, "choices");
    if (choices == nullptr || !choices->is_array() || choices->size() != 1) return invalidResponse<DecodedTurn>();
    const nlohmann::json& choice = (*choices)[0];
    if (!choice.is_object()) return invalidResponse<DecodedTurn>();
    const nlohmann::json* message = member(choice, "message");
    if (message == nullptr || !message->is_object()) return invalidResponse<DecodedTurn>();
    const nlohmann::json* role = member(*message, "role");
    if (role == nullptr || !role->is_string() || role->get<std::string>() != "assistant") return invalidResponse<DecodedTurn>();
    if (member(*message, "function_call") != nullptr) return invalidResponse<DecodedTurn>();   // legacy form
    const nlohmann::json* finish = member(choice, "finish_reason");
    if (finish == nullptr || !finish->is_string()) return invalidResponse<DecodedTurn>();
    const std::string finishReason = finish->get<std::string>();
    if (finishReason != "stop" && finishReason != "tool_calls" && finishReason != "length") return invalidResponse<DecodedTurn>();

    const nlohmann::json* content = member(*message, "content");
    if (content != nullptr && !content->is_string()) return invalidResponse<DecodedTurn>();
    const std::string text = content != nullptr ? content->get<std::string>() : std::string {};

    DecodedTurn decoded;
    decoded.response.turnIndex = expectation.turnIndex;
    decoded.response.diagnostics.requestedMaxOutputTokens = expectation.requestedMaxOutputTokens;

    // ---- length: a truncated turn releases no call, but it was paid for and must report its usage ---------------------------
    if (finishReason == "length") {
        const auto usage = readUsage(root);
        if (!usage.has_value()) return fail<DecodedTurn>(kUsageUnavailable, "The server did not report complete token usage");
        decoded.response.finishReason = ProviderAgentFinishReason::MaxOutputTokens;
        decoded.response.assistantText = text;
        decoded.response.usage = *usage;
        decoded.response.usageExplicitlyReported = true;
        decoded.response.diagnostics.incompleteReason = "max_output_tokens";
        return Result::ok(std::move(decoded));
    }

    // ---- every tool call, as ONE batch -----------------------------------------------------------------------------------
    std::vector<application::AgentToolCall> calls;
    nlohmann::json storedCalls = nlohmann::json::array();
    if (const nlohmann::json* rawCalls = member(*message, "tool_calls"); rawCalls != nullptr) {
        if (!rawCalls->is_array()) return invalidResponse<DecodedTurn>();
        std::set<std::string> ids;
        for (const nlohmann::json& raw : *rawCalls) {
            if (!raw.is_object()) return invalidResponse<DecodedTurn>();
            const nlohmann::json* type = member(raw, "type");
            const nlohmann::json* id = member(raw, "id");
            const nlohmann::json* function = member(raw, "function");
            if (type == nullptr || !type->is_string() || type->get<std::string>() != "function") return invalidResponse<DecodedTurn>();
            if (id == nullptr || !id->is_string() || id->get<std::string>().empty()) return invalidResponse<DecodedTurn>();
            if (function == nullptr || !function->is_object()) return invalidResponse<DecodedTurn>();
            const nlohmann::json* name = member(*function, "name");
            const nlohmann::json* arguments = member(*function, "arguments");
            if (name == nullptr || !name->is_string() || name->get<std::string>().empty()) return invalidResponse<DecodedTurn>();
            if (arguments == nullptr || !arguments->is_string()) return invalidResponse<DecodedTurn>();
            const std::string argumentText = arguments->get<std::string>();
            const nlohmann::json parsedArguments = nlohmann::json::parse(argumentText, nullptr, false);
            if (parsedArguments.is_discarded() || !parsedArguments.is_object()) return invalidResponse<DecodedTurn>();
            const std::string callId = id->get<std::string>();
            const std::string toolName = name->get<std::string>();
            if (!contains(expectation.declaredTools, toolName)) return invalidResponse<DecodedTurn>();
            if (!ids.insert(callId).second) return invalidResponse<DecodedTurn>();

            application::AgentToolCall call;
            call.callId = callId;
            call.toolName = toolName;
            call.argumentsJson = argumentText;
            call.turnIndex = expectation.turnIndex;
            call.ordinal = calls.size();
            calls.push_back(std::move(call));
            storedCalls.push_back({{"id", callId}, {"type", "function"}, {"function", {{"name", toolName}, {"arguments", argumentText}}}});
        }
    }

    // ---- finish/calls consistency ---------------------------------------------------------------------------------------
    if (finishReason == "tool_calls" && calls.empty()) return invalidResponse<DecodedTurn>();
    if (calls.empty() && expectation.declaredTools.empty() && text.empty()) return invalidResponse<DecodedTurn>();

    // ---- usage ----------------------------------------------------------------------------------------------------------
    const auto usage = readUsage(root);
    if (!usage.has_value()) return fail<DecodedTurn>(kUsageUnavailable, "The server did not report complete token usage");

    // ---- tool policy: the server may ignore what was sent, so the ANSWER is checked ---------------------------------------------
    // The usage above was read strictly, so a refusal here carries it (L4-h B1): the answer was paid for even though nothing of it is used.
    const auto policyViolation = [&](const char* message) {
        if (failureFacts != nullptr) failureFacts->reportedUsage = *usage;
        return fail<DecodedTurn>(kPolicyViolation, message);
    };
    if (!expectation.declaredTools.empty() && calls.empty()) {
        return policyViolation("The server answered with text although a tool call was required");
    }
    for (const auto& call : calls) {
        if (!contains(expectation.allowedTools, call.toolName)) {
            return policyViolation("The server called a tool that was not allowed for this turn");
        }
        if (expectation.forcedTool.has_value() && call.toolName != *expectation.forcedTool) {
            return policyViolation("The server called a different tool than the one that was required");
        }
    }
    if (expectation.atMostOneCall && calls.size() > 1) {
        return policyViolation("The server returned several tool calls although parallel calls were disabled");
    }

    decoded.response.assistantText = text;
    decoded.response.usage = *usage;
    decoded.response.usageExplicitlyReported = true;
    if (calls.empty()) {
        decoded.response.finishReason = ProviderAgentFinishReason::Stop;
        return Result::ok(std::move(decoded));
    }
    decoded.response.finishReason = ProviderAgentFinishReason::ToolUse;
    decoded.response.toolCalls = std::move(calls);

    nlohmann::json assistant = {{"role", "assistant"}, {"content", text}, {"tool_calls", std::move(storedCalls)}};
    for (const char* key : {"reasoning_content", "reasoning"}) {
        if (const nlohmann::json* reasoning = member(*message, key); reasoning != nullptr && reasoning->is_string()) {
            assistant[key] = reasoning->get<std::string>();
        }
    }
    auto serialized = dumpMessage(assistant);
    if (!serialized.success()) return invalidResponse<DecodedTurn>();
    decoded.assistantMessageJson = std::move(serialized.value());
    return Result::ok(std::move(decoded));
}

} // namespace ai::providers::agent_compat_detail
