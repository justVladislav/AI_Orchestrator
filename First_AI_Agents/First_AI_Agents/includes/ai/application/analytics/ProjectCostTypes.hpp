#pragma once

#include "ai/application/analytics/ExecutionAnalyticsTypes.hpp"
#include "ai/application/conversations/CompactionCoverageTypes.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace ai::application {

// A1-min: the project cost estimate is a COMPOSITION, at read time, of two owners that are never merged or rewritten:
//   - the execution ledger (model_executions), summarised by ExecutionAnalyticsService exactly as it is today, and
//   - the stored memory-compaction records (project_memory_compaction_records), classified only by the accepted
//     compactionPriceState - never revalued from the catalog.
// These are the types and the algebra of that composition. Pure: no I/O, no Qt.

// Errors this composition raises itself. A failed required read keeps its ORIGINAL code and message instead.
inline constexpr const char* kProjectCostDuplicateCompactionRecordCode = "project_cost.duplicate_compaction_record";
inline constexpr const char* kProjectCostDuplicateCompactionRecordMessage =
    "The memory compaction history contains duplicate record IDs.";
inline constexpr const char* kProjectCostInvalidDateRangeCode = "project_cost.invalid_date_range";
inline constexpr const char* kProjectCostInvalidDateRangeMessage = "The project cost date range is invalid.";

// What the stored compaction records of one scope add up to. A record counts in exactly ONE of known/partial/unknown/none, so
// recordCount == knownCount + partialCount + unknownCount + noneCount. The money and tokens are those of the STORED records:
// a record whose price state is none carries no cost and no tokens by definition, so it adds nothing to either.
struct CompactionCostAggregate {
    std::uint64_t recordCount {0};
    std::uint64_t knownCount {0};
    std::uint64_t partialCount {0};
    std::uint64_t unknownCount {0};
    // Records without any price data (a failed or cancelled attempt that never received a response). NOT "free", and NOT
    // evidence of a price: they are counted here and nowhere else.
    std::uint64_t noneCount {0};
    std::uint64_t completedCount {0};
    std::uint64_t failedCount {0};
    std::uint64_t cancelledCount {0};
    std::uint64_t inputTokens {0};
    std::uint64_t outputTokens {0};
    std::uint64_t costMicros {0};
};

// One level (total, provider or model) of the composed estimate: the ledger aggregate exactly as the analytics service returned
// it, next to the compaction aggregate. The ledger part is never recomputed or widened here.
struct ProjectCostAggregate {
    ExecutionAggregate ledger;
    CompactionCostAggregate compaction;

    [[nodiscard]] constexpr std::uint64_t costMicros() const noexcept { return ledger.costMicros + compaction.costMicros; }
    [[nodiscard]] constexpr std::uint64_t inputTokens() const noexcept { return ledger.inputTokens + compaction.inputTokens; }
    [[nodiscard]] constexpr std::uint64_t outputTokens() const noexcept { return ledger.outputTokens + compaction.outputTokens; }

    // Ledger rows only. A compaction record is not a ModelExecution and not a "call"; it never enters the execution count or
    // the latency.
    [[nodiscard]] constexpr std::uint64_t ledgerExecutionCount() const noexcept { return ledger.executionCount; }
    [[nodiscard]] constexpr std::uint64_t ledgerAverageLatencyMs() const noexcept { return ledger.averageLatencyMs; }
    [[nodiscard]] constexpr std::uint64_t compactionRecordCount() const noexcept { return compaction.recordCount; }
    [[nodiscard]] constexpr std::uint64_t compactionNoneCount() const noexcept { return compaction.noneCount; }

    // How many items carry any evidence about their price (a none record does not), and how many of those have an incomplete one.
    [[nodiscard]] constexpr std::uint64_t pricingEvidenceCount() const noexcept
    {
        return ledger.executionCount + compaction.knownCount + compaction.partialCount + compaction.unknownCount;
    }
    [[nodiscard]] constexpr std::uint64_t incompletePriceCount() const noexcept
    {
        return ledger.unknownPriceExecutionCount + compaction.partialCount + compaction.unknownCount;
    }

    // L4-h B2: a usage GAP of the ledger (provider turns whose usage was never recorded) is a different fact from an unset price, and it
    // belongs to the ledger ONLY - a compaction record carries no gap marker, and none is invented here. incompletePriceCount() above keeps
    // meaning "price only".
    [[nodiscard]] constexpr bool usageIncomplete() const noexcept { return ledger.usageIncomplete(); }
    [[nodiscard]] constexpr std::uint64_t unrecordedUsageExecutionCount() const noexcept { return ledger.unrecordedUsageExecutionCount; }
    [[nodiscard]] constexpr std::uint64_t unrecordedUsageTurns() const noexcept { return ledger.unrecordedUsageTurns; }
    // Items whose cost cannot be shown as an exact total for ANY reason: ledger rows with an unset price or a usage gap (a union, a row with
    // both counts once) plus the compaction records that are partial or unknown. This NEW sum is bounded: every addition is checked before it
    // is made, so it stops at UINT64_MAX (and usageCountersSaturated() says so) instead of wrapping to a small number. The older sums of this
    // type (cost, tokens, evidence) are not touched by this.
    [[nodiscard]] constexpr std::uint64_t incompleteCostCount() const noexcept
    {
        bool overflow = false;
        return composedIncompleteCostCount(overflow);
    }

    // Some counter of this level reached the ceiling and stopped counting: the ledger's own new counters (usageCountersSaturated of the
    // ExecutionAggregate) OR the combined count above. Metadata about the COUNTERS - it is not an unset price and it is not a proven gap
    // (usageIncomplete() keeps meaning a ledger gap). Landing exactly on UINT64_MAX is not an overflow; one more is.
    [[nodiscard]] constexpr bool usageCountersSaturated() const noexcept
    {
        bool overflow = false;
        static_cast<void>(composedIncompleteCostCount(overflow));
        return ledger.usageCountersSaturated || overflow;
    }

    // The same four states and the same rules as ExecutionAggregate::priceState(), over the combined counters. With no
    // compaction record they are identical to it; a project with only compactions is NOT "none" just because it has no ledger
    // row. The state is about the PRICE of what was recorded, never about whether every operation was recorded.
    [[nodiscard]] constexpr ExecutionPriceState priceState() const noexcept
    {
        const auto evidence = pricingEvidenceCount();
        const auto incomplete = incompleteCostCount();
        if (evidence == 0) return ExecutionPriceState::None;
        // A known compaction sum never hides a ledger usage gap (or a saturated counter): that is not a complete total.
        if (incomplete == 0 && !usageCountersSaturated()) return ExecutionPriceState::Known;
        if (costMicros() > 0 || evidence > incomplete) return ExecutionPriceState::Partial;
        return ExecutionPriceState::Unknown;
    }

private:
    // One addition that never wraps: past the ceiling it stays at UINT64_MAX and raises the flag.
    [[nodiscard]] static constexpr std::uint64_t addBounded(std::uint64_t sum, std::uint64_t addend, bool& overflow) noexcept
    {
        // Parenthesised: a Windows header included first may define a max() macro.
        constexpr auto ceiling = (std::numeric_limits<std::uint64_t>::max)();
        if (addend > ceiling - sum) {
            overflow = true;
            return ceiling;
        }
        return sum + addend;
    }
    [[nodiscard]] constexpr std::uint64_t composedIncompleteCostCount(bool& overflow) const noexcept
    {
        const auto withPartial = addBounded(ledger.incompleteCostCount(), compaction.partialCount, overflow);
        return addBounded(withPartial, compaction.unknownCount, overflow);
    }
};

struct ModelProjectCost {
    ModelId modelId;
    ProjectCostAggregate totals;
};

struct ProviderProjectCost {
    ProviderId providerId;
    ProjectCostAggregate totals;
    std::vector<ModelProjectCost> models;
};

// One read: the total, and the provider and model rows built from the very same data, so every additive field of a level equals
// the sum of the level below it.
struct ProjectCostSnapshot {
    ProjectCostAggregate totals;
    std::vector<ProviderProjectCost> providers;
    // B3-III: the recording coverage of the compaction intents in the same scope - a SEPARATE statement next to the money. It is not in
    // any aggregate, not in the price state, not in the evidence counts, the provider/model rows or the compaction record count. A
    // default value is Unavailable (the composition itself does not read intents; ProjectCostService attaches the observation).
    CompactionCoverageObservation compactionCoverage;
};

} // namespace ai::application
