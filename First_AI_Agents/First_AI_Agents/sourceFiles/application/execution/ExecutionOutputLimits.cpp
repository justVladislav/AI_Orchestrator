#include "ai/application/execution/ExecutionOutputLimits.hpp"

#include "ai/application/agents/AgentToolTurnLoopRunner.hpp"

#include <algorithm>
#include <limits>

namespace ai::application {

std::uint32_t plannerSessionOutputCeiling(
    std::uint64_t modelMaxOutputTokens, std::uint64_t runMaxOutputTokens) noexcept
{
    if (modelMaxOutputTokens == 0) return kAgentToolTurnLoopMaxOutputTokens;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(
        {modelMaxOutputTokens, runMaxOutputTokens, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())}));
}

std::uint64_t workerOutputCeiling(
    std::uint64_t modelMaxOutputTokens, std::uint64_t runMaxOutputTokens) noexcept
{
    const std::uint64_t modelCeiling = modelMaxOutputTokens > 0
        ? modelMaxOutputTokens
        : static_cast<std::uint64_t>(kAgentToolTurnLoopMaxOutputTokens);
    return std::min<std::uint64_t>(
        std::max<std::uint64_t>(modelCeiling, kWorkerProposeMinOutputTokens), runMaxOutputTokens);
}

} // namespace ai::application
