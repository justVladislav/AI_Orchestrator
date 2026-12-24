#pragma once

#include <cstdint>

namespace ai::application {

/**
 * R1-B/C 3a: the ONE place of the output-token ceilings that a Planner session and a Worker route ask a provider for.
 *
 * Pure arithmetic over two plain numbers: no catalog, no Run, no clock, no I/O. `modelMaxOutputTokens` is the stored
 * Model::maxOutputTokens (0 means "not configured"); `runMaxOutputTokens` is the frozen Run provider budget's output ceiling
 * (for a check that runs without a Run, the Backend's absolute ceiling, kProviderBudgetHardMaxOutputTokens).
 *
 * These functions only MOVED the formulas that ManifestWorkflowRunner (Planner session, Worker execution request) and
 * TaskRouteResolver (Worker route) had spelled out inline; the numbers they return are unchanged.
 */

// Planner session. Not configured (0): the fixed fallback kAgentToolTurnLoopMaxOutputTokens (4096), and the Run budget is NOT
// applied to it (a Run budget below 4096 still gets 4096, exactly as before). Configured: the minimum of the model value, the
// Run budget and the largest std::uint32_t, because the session request carries a 32-bit field.
[[nodiscard]] std::uint32_t plannerSessionOutputCeiling(
    std::uint64_t modelMaxOutputTokens, std::uint64_t runMaxOutputTokens) noexcept;

// Worker route and execution request. The model value (not configured: kAgentToolTurnLoopMaxOutputTokens) is raised to the worker
// floor kWorkerProposeMinOutputTokens (16384) FIRST, and only then capped by the Run budget, so a budget below the floor still wins.
[[nodiscard]] std::uint64_t workerOutputCeiling(
    std::uint64_t modelMaxOutputTokens, std::uint64_t runMaxOutputTokens) noexcept;

} // namespace ai::application
