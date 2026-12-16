#pragma once

#include "ai/application/agents/ModelExecutionTypes.hpp"

#include <cstdint>
#include <vector>

namespace ai::application {

// How completely the cost of a set of executions is known. The same four states and the same
// derivation as ManifestUsagePriceState, so a surface that shows a Manifest member's cost and one
// that shows an analytics aggregate cannot disagree about what "unknown" means.
enum class ExecutionPriceState {
    None,     // no execution at all
    Known,    // every execution was fully priced: costMicros is a precise total
    Partial,  // some price was unset or unknowable: costMicros is only what was recorded - an INCOMPLETE
              // estimate, never an exact total. It is not promised to be a lower bound either: an
              // unknown flag can also come from usage that was malformed or untrusted, which proves
              // nothing about how the recorded amount relates to the true cost.
    Unknown,  // nothing could be priced (costMicros == 0): there is no amount, and it is NOT zero
};

// The stable vocabulary a presentation layer receives ("none" | "known" | "partial" | "unknown"):
// the same strings as the Manifest member projection's price state.
[[nodiscard]] constexpr const char* toString(ExecutionPriceState state) noexcept
{
    switch (state) {
    case ExecutionPriceState::None: return "none";
    case ExecutionPriceState::Known: return "known";
    case ExecutionPriceState::Partial: return "partial";
    case ExecutionPriceState::Unknown: return "unknown";
    }
    return "none";
}

struct ExecutionAggregate {
    std::uint64_t executionCount {0};
    std::uint64_t pendingCount {0};
    std::uint64_t runningCount {0};
    std::uint64_t completedCount {0};
    std::uint64_t partialCount {0};
    std::uint64_t failedCount {0};
    std::uint64_t cancelledCount {0};
    std::uint64_t inputTokens {0};
    std::uint64_t outputTokens {0};
    std::uint64_t costMicros {0};
    std::uint64_t totalLatencyMs {0};
    std::uint64_t averageLatencyMs {0};
    // Executions whose cost is not a precise amount: the stored price was incomplete
    // (costPriceKnown == false), or the row has real usage but no durable pricing result and
    // none can be derived (a tier model, or a model that is gone). costMicros holds only what
    // was recorded as priced, so with any of these it is an incomplete estimate (not an exact
    // total, and not a proven lower bound). Appended last so no positional initialisation shifts.
    std::uint64_t unknownPriceExecutionCount {0};

    // L4-h B2: a usage GAP is a different fact from a missing price. A row with unrecordedUsageTurns > 0 lost the usage of some provider
    // turns (B1), so its recorded tokens and its recorded cost are only the part that was known - whatever its stored price state says.
    // All of them are appended last (no positional initialisation shifts) and default to "nothing known to be missing".
    //   unrecordedUsageExecutionCount  rows with unrecordedUsageTurns > 0 (a row counts ONCE, however many turns it lost)
    //   unrecordedUsageTurns           the sum of the stored lost turns, saturating at UINT64_MAX
    //   incompleteCostExecutionCount   rows whose cost is incomplete for EITHER reason (price unset OR usage gap): a UNION, not the sum
    //                                  of the two counters above - a row with both reasons is one row
    std::uint64_t unrecordedUsageExecutionCount {0};
    std::uint64_t unrecordedUsageTurns {0};
    std::uint64_t incompleteCostExecutionCount {0};
    // True once any of the three new counters reached UINT64_MAX and stopped counting (they never wrap).
    bool usageCountersSaturated {false};

    // Some provider turn has no recorded usage (or a new counter saturated): every token and cost total of this aggregate is only what
    // was recorded.
    [[nodiscard]] constexpr bool usageIncomplete() const noexcept
    {
        return unrecordedUsageExecutionCount > 0 || unrecordedUsageTurns > 0 || usageCountersSaturated;
    }

    // Rows whose cost cannot be shown as an exact total, for any reason. At least each single counter, so an aggregate built by hand
    // with only the old unknownPriceExecutionCount filled in keeps its previous meaning.
    [[nodiscard]] constexpr std::uint64_t incompleteCostCount() const noexcept
    {
        std::uint64_t count = unknownPriceExecutionCount;
        if (unrecordedUsageExecutionCount > count) count = unrecordedUsageExecutionCount;
        if (incompleteCostExecutionCount > count) count = incompleteCostExecutionCount;
        return count;
    }

    // Whether costMicros is fit to be shown as a COMPLETE total: it is not once a price is unset, a usage gap exists or a counter
    // saturated.
    [[nodiscard]] constexpr ExecutionPriceState priceState() const noexcept
    {
        if (executionCount == 0) return ExecutionPriceState::None;
        const auto incomplete = incompleteCostCount();
        if (incomplete == 0 && !usageCountersSaturated) return ExecutionPriceState::Known;
        // A positive recorded amount is shown as an incomplete estimate even when every execution was incomplete.
        if (costMicros > 0) return ExecutionPriceState::Partial;
        if (incomplete < executionCount) return ExecutionPriceState::Partial;
        // Nothing was priced at all: there is no amount, and it is not zero.
        return ExecutionPriceState::Unknown;
    }
};

struct ProviderExecutionAggregate {
    ProviderId providerId;
    ExecutionAggregate totals;
    struct ModelAggregate {
        ModelId modelId;
        ExecutionAggregate totals;
    };
    std::vector<ModelAggregate> models;
};

struct ExecutionAnalyticsSnapshot {
    ExecutionAggregate totals;
    std::vector<ProviderExecutionAggregate> providers;
};

} // namespace ai::application
