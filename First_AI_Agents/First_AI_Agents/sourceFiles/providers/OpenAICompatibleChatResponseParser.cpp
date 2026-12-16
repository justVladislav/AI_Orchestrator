#include "ai/providers/OpenAICompatibleChatResponseParser.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace ai::providers::chat_completions_detail {

namespace {

constexpr const char* kInvalid = "provider.invalid_response";
constexpr const char* kTools = "provider.tools_unsupported";
constexpr const char* kLength = "provider.max_output_tokens";
constexpr const char* kUsage = "provider.usage_unavailable";

ChatCompletionReading refused(const char* code)
{
    ChatCompletionReading reading;
    reading.errorCode = code;
    return reading;
}

// A present, non-null member.
const nlohmann::json* member(const nlohmann::json& object, const char* key)
{
    const auto found = object.find(key);
    if (found == object.end() || found->is_null()) return nullptr;
    return &*found;
}

// Only a real non-negative integer that fits std::uint64_t: nlohmann reads fractions, exponents and values above the
// uint64 range as floating point and a negative integer as signed, none of which is converted.
std::optional<std::uint64_t> counter(const nlohmann::json& object, const char* key)
{
    const nlohmann::json* value = member(object, key);
    if (value == nullptr || !value->is_number_unsigned()) return std::nullopt;
    return value->get<std::uint64_t>();
}

} // namespace

ChatCompletionReading readChatCompletionResponse(std::string_view body)
{
    const nlohmann::json root = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
    if (root.is_discarded() || !root.is_object()) return refused(kInvalid);

    // ---- structure ---------------------------------------------------------------------------------------------------
    const nlohmann::json* choices = member(root, "choices");
    if (choices == nullptr || !choices->is_array() || choices->size() != 1) return refused(kInvalid);
    const nlohmann::json& choice = (*choices)[0];
    if (!choice.is_object()) return refused(kInvalid);
    const nlohmann::json* message = member(choice, "message");
    if (message == nullptr || !message->is_object()) return refused(kInvalid);
    const nlohmann::json* role = member(*message, "role");
    if (role == nullptr || !role->is_string() || role->get<std::string>() != "assistant") return refused(kInvalid);

    // ---- tools -------------------------------------------------------------------------------------------------------
    // A null member and an EMPTY tool_calls list hold no call (several servers send them); anything else is a tool call.
    const nlohmann::json* toolCalls = member(*message, "tool_calls");
    if ((toolCalls != nullptr && !(toolCalls->is_array() && toolCalls->empty())) || member(*message, "function_call") != nullptr) {
        return refused(kTools);
    }
    const nlohmann::json* finish = member(choice, "finish_reason");
    if (finish == nullptr || !finish->is_string()) return refused(kInvalid);
    const std::string finishReason = finish->get<std::string>();
    if (finishReason == "tool_calls" || finishReason == "function_call") return refused(kTools);

    // ---- finish_reason -----------------------------------------------------------------------------------------------
    if (finishReason == "length") return refused(kLength);
    if (finishReason != "stop") return refused(kInvalid);

    // ---- content (reasoning_content is never read) ---------------------------------------------------------------------
    const nlohmann::json* content = member(*message, "content");
    if (content == nullptr || !content->is_string() || content->get_ref<const std::string&>().empty()) return refused(kInvalid);

    // ---- usage -------------------------------------------------------------------------------------------------------
    const nlohmann::json* usage = member(root, "usage");
    if (usage == nullptr || !usage->is_object()) return refused(kUsage);
    const std::optional<std::uint64_t> prompt = counter(*usage, "prompt_tokens");
    const std::optional<std::uint64_t> completion = counter(*usage, "completion_tokens");
    if (!prompt.has_value() || !completion.has_value()) return refused(kUsage);
    if (usage->contains("total_tokens")) {
        const std::optional<std::uint64_t> total = counter(*usage, "total_tokens");
        if (!total.has_value()) return refused(kUsage);
        // prompt + completion == total, without ever computing a wrapped sum.
        if (*prompt > std::numeric_limits<std::uint64_t>::max() - *completion || *prompt + *completion != *total) {
            return refused(kUsage);
        }
    }

    ChatCompletionReading reading;
    reading.text = content->get<std::string>();
    reading.usage.inputTokens = *prompt;
    reading.usage.outputTokens = *completion;
    return reading;
}

} // namespace ai::providers::chat_completions_detail
