#pragma once

// D3-1: an INFORMATION-ONLY estimate of how large one agent request is against the CONFIGURED context window of the model.
//
// What it is: the adapter reports the exact byte length of the request body of a turn (providers::RequestSizeFacts: numbers only); this
// component turns those bytes into an APPROXIMATE token figure with the fixed heuristic below, adds the output the request reserves
// (max_tokens of that very request) and compares the sum with the window the owner DECLARED for the model. The outcome is a bounded English
// line for the Run report. Nothing here blocks, shortens, repairs, retries or re-sends anything, and nothing here is stored anywhere but the
// report line.
//
// What it is NOT: a tokenization, a measured token count, an upper bound, the window the server really uses (a local server may run with a
// smaller or larger one) or a promise that a request that is "Within" fits. An unavailable fact (an adapter that does not report it) and a
// window of 0 ("not declared") are their own states and are never read as "0 tokens", "fits" or a default window.
//
// Heuristic: kAgentRequestSizeEstimatorVersion = "bytes3-v1" = estimateChatTokensForBytes(bodyBytes) = 8 + max(1, ceil(bodyBytes / 3)).

#include "ai/providers/ProviderAgentSessionTypes.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace ai::application {

inline constexpr const char* kAgentRequestSizeEstimatorVersion = "bytes3-v1";

enum class AgentRequestSizeState {
    Unknown,         // the adapter reported no size fact for the call
    WindowUnknown,   // a fact exists, the configured window is 0 (not declared)
    Within,          // below the Near threshold
    Near,            // estimated total >= window - window/5 (the exact window is Near too)
    Exceeds          // estimated total strictly greater than the window, or the sum overflowed uint64
};

struct AgentRequestSizeAssessment {
    AgentRequestSizeState state {AgentRequestSizeState::Unknown};
    std::uint64_t bodyBytes {0};
    std::uint64_t inputEstimateTokens {0};     // estimateChatTokensForBytes(bodyBytes); 0 when Unknown
    std::uint64_t reservedOutputTokens {0};
    std::uint64_t configuredWindowTokens {0};
    std::uint64_t totalEstimateTokens {0};     // input + reserved output, saturated at UINT64_MAX
    bool totalOverflowed {false};              // true only when the real sum did not fit (an exact UINT64_MAX is NOT an overflow)
};

// Pure and total over all uint64 inputs.
[[nodiscard]] AgentRequestSizeAssessment assessAgentRequestSize(
    const providers::RequestSizeFacts& facts, std::uint64_t reservedOutputTokens, std::uint64_t configuredWindowTokens) noexcept;

// The report line of a Near or Exceeds assessment (fixed English text and numbers only, never request content; at most 280 bytes for any
// numbers). Empty for every other state: a Within/Unknown/WindowUnknown result never produces a reassuring line.
[[nodiscard]] std::string describeAgentRequestSize(const AgentRequestSizeAssessment& assessment);

// One FRESH session's accumulator. observe() is called once per real begin/submit; it returns a line only when the highest severity seen so
// far RISES (None -> Near -> Exceeds, or None -> Exceeds), so one session yields at most two lines. A smaller later request, a missing fact
// or a Within result neither repeats nor resets anything (a request may shrink when the tool set changes). A new session starts with a new
// accumulator.
class AgentRequestSizeAdvisor {
public:
    [[nodiscard]] std::optional<std::string> observe(
        const providers::RequestSizeFacts& facts, std::uint64_t reservedOutputTokens, std::uint64_t configuredWindowTokens);

private:
    int highest_ {0};   // 0 none, 1 Near, 2 Exceeds
};

} // namespace ai::application
