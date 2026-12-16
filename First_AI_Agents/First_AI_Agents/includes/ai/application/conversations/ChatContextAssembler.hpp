#pragma once

#include "ai/application/conversations/ChatTypes.hpp"
#include "ai/common/Result.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ai::application {

struct ChatContextAssemblyRequest {
    std::string systemPrompt;
    std::vector<ChatMessage> messages;
    ChatMessageId stopBeforeMessageId;
    std::vector<ChatMemorySegment> memorySegments;
    std::uint32_t historyLimit {200};
    std::uint64_t inputTokenBudget {0};
};

struct ChatContextAssembly {
    std::string systemPrompt;
    std::string userContent;
    std::vector<ChatMessageId> includedMessageIds;
    std::vector<ChatMemorySegmentId> includedMemorySegmentIds;
    std::uint64_t estimatedInputTokens {0};
};

// Conservative provider-neutral estimate. Provider-reported usage remains
// authoritative for billing; this estimate exists only to keep a request
// safely inside the selected model's context window.
[[nodiscard]] std::uint64_t estimateChatTokens(std::string_view text);

// The same estimate for a known number of bytes: 8 + max(1, ceil(bytes / 3)), computed without the `bytes + 2` step so it is defined for
// every uint64 (the largest input gives about MAX/3, which never overflows). Identical to estimateChatTokens(text) for text.size() == bytes.
// A heuristic on wire bytes, not a tokenization and not an upper bound.
[[nodiscard]] std::uint64_t estimateChatTokensForBytes(std::uint64_t bytes) noexcept;

[[nodiscard]] common::Result<ChatContextAssembly> assembleChatContext(
    ChatContextAssemblyRequest request);

} // namespace ai::application
