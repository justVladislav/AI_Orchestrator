#include "ai/application/agents/AgentRequestSizeAdvisory.hpp"

#include "ai/application/conversations/ChatContextAssembler.hpp"

#include <limits>
#include <utility>

namespace ai::application {

AgentRequestSizeAssessment assessAgentRequestSize(
    const providers::RequestSizeFacts& facts, std::uint64_t reservedOutputTokens, std::uint64_t configuredWindowTokens) noexcept
{
    AgentRequestSizeAssessment assessment;
    assessment.reservedOutputTokens = reservedOutputTokens;
    assessment.configuredWindowTokens = configuredWindowTokens;
    if (!facts.available) return assessment;   // Unknown: no number of the fact is read

    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    assessment.bodyBytes = facts.bodyBytes;
    assessment.inputEstimateTokens = estimateChatTokensForBytes(facts.bodyBytes);
    if (assessment.inputEstimateTokens > kMax - reservedOutputTokens) {
        assessment.totalOverflowed = true;
        assessment.totalEstimateTokens = kMax;
    } else {
        assessment.totalEstimateTokens = assessment.inputEstimateTokens + reservedOutputTokens;
    }

    if (configuredWindowTokens == 0) {
        assessment.state = AgentRequestSizeState::WindowUnknown;
    } else if (assessment.totalOverflowed || assessment.totalEstimateTokens > configuredWindowTokens) {
        assessment.state = AgentRequestSizeState::Exceeds;
    } else if (assessment.totalEstimateTokens >= configuredWindowTokens - configuredWindowTokens / 5) {
        assessment.state = AgentRequestSizeState::Near;
    } else {
        assessment.state = AgentRequestSizeState::Within;
    }
    return assessment;
}

std::string describeAgentRequestSize(const AgentRequestSizeAssessment& assessment)
{
    if (assessment.state != AgentRequestSizeState::Near && assessment.state != AgentRequestSizeState::Exceeds) return {};
    const bool exceeds = assessment.state == AgentRequestSizeState::Exceeds;
    std::string line = exceeds ? "Estimated request size exceeds the configured context window: input ~"
                               : "Estimated request size is near the configured context window: input ~";
    line += std::to_string(assessment.inputEstimateTokens);
    line += " tokens + reserved output ";
    line += std::to_string(assessment.reservedOutputTokens);
    line += " = ";
    if (assessment.totalOverflowed) line += "at least ";
    line += std::to_string(assessment.totalEstimateTokens);
    line += " of ";
    line += std::to_string(assessment.configuredWindowTokens);
    line += " (bytes/3 estimate, not measured; the server window may differ). Not blocked.";
    return line;
}

std::optional<std::string> AgentRequestSizeAdvisor::observe(
    const providers::RequestSizeFacts& facts, std::uint64_t reservedOutputTokens, std::uint64_t configuredWindowTokens)
{
    const auto assessment = assessAgentRequestSize(facts, reservedOutputTokens, configuredWindowTokens);
    int severity = 0;
    if (assessment.state == AgentRequestSizeState::Near) severity = 1;
    if (assessment.state == AgentRequestSizeState::Exceeds) severity = 2;
    if (severity <= highest_) return std::nullopt;
    highest_ = severity;
    return describeAgentRequestSize(assessment);
}

} // namespace ai::application
