#pragma once

#include "ai/models/TokenUsage.hpp"

#include <string>
#include <string_view>

namespace ai::providers::chat_completions_detail {

/**
 * @brief The pure reading of ONE successful (HTTP 2xx) non-streaming Chat Completions body.
 *
 * No HTTP, no catalog, no Qt: a deterministic function of the body text. `errorCode` is empty exactly when the body is a
 * complete, usable answer; then `text` is the assistant content and `usage` the provider-reported counters. Otherwise
 * `errorCode` is one of the closed codes below and `text`/`usage` stay empty: a refused body never publishes content.
 *
 * Success needs ALL of: exactly one choice; message.role == "assistant"; no tool call (a null member or an EMPTY tool_calls
 * list holds none; a non-empty tool_calls or any non-null function_call is one); finish_reason
 * "stop"; a non-empty string content (reasoning_content is never content); usage.prompt_tokens and usage.completion_tokens
 * present as non-negative integers that fit std::uint64_t (a real 0 is a value, an absent field is not and nothing is
 * defaulted to 0); total_tokens, when present, an integer equal to prompt + completion (checked without overflow).
 * Fractions, negatives, strings, booleans, null and values above the uint64 range are never converted.
 *
 * Several defects are reported in ONE fixed order: structure -> tools -> finish_reason -> content -> usage.
 *
 * Codes: provider.invalid_response (broken JSON, wrong shape, zero or several choices, wrong role, unknown or missing
 * finish_reason, empty or non-string content), provider.tools_unsupported (tool_calls / function_call present, or finish_reason
 * "tool_calls" / "function_call"), provider.max_output_tokens (finish_reason "length", whatever else the body holds),
 * provider.usage_unavailable (usage absent or incomplete or malformed).
 *
 * The provider, model and any echoed strings of the server are NOT read: the caller takes both from its own trusted request.
 */
struct ChatCompletionReading {
    std::string text;
    models::TokenUsage usage;
    std::string errorCode;

    [[nodiscard]] bool success() const noexcept { return errorCode.empty(); }
};

[[nodiscard]] ChatCompletionReading readChatCompletionResponse(std::string_view body);

} // namespace ai::providers::chat_completions_detail
