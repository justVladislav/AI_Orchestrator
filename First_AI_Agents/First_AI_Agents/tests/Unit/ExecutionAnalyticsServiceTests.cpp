#include "ai/application/analytics/ExecutionAnalyticsService.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace ai::application;

void requireAnalytics(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

constexpr const char* kRunId = "run-analytics";

// $2 / $10 per million tokens, flat (no tier).
Model flatModel(const char* id = "flat-model")
{
    Model model;
    model.id = id;
    model.providerId = "provider-1";
    model.apiModelId = id;
    model.displayName = id;
    model.contextWindowTokens = 1'050'000;
    model.maxOutputTokens = 4096;
    model.inputPriceMicrosPerMillionTokens = 2'000'000;
    model.outputPriceMicrosPerMillionTokens = 10'000'000;
    return model;
}

// The same prices with a long-context tier above 272,000 input tokens.
Model tierModel(const char* id = "tier-model")
{
    Model model = flatModel(id);
    model.cacheWritePriceMicrosPerMillionTokens = 2'500'000;
    model.cacheReadPriceMicrosPerMillionTokens = 200'000;
    model.longContextPricing = LongContextPricing {272'000, 4'000'000, 15'000'000, 5'000'000, 400'000};
    return model;
}

ModelExecution row(const char* id, const ModelId& modelId, std::uint64_t input, std::uint64_t output,
    std::uint64_t costMicros, bool costPriceKnown)
{
    ModelExecution execution;
    execution.id = id;
    execution.source = ModelExecutionSource::Run;
    execution.sourceId = kRunId;
    execution.projectId = "project-1";
    execution.providerId = "provider-1";
    execution.modelId = modelId;
    execution.role = "worker";
    execution.status = ModelExecutionStatus::Completed;
    execution.inputTokens = input;
    execution.outputTokens = output;
    execution.costMicros = costMicros;
    execution.costPriceKnown = costPriceKnown;
    execution.createdAt = std::chrono::system_clock::now();
    return execution;
}

// The analytics projection of `rows` over a catalog holding `models`, through the public service.
ExecutionAnalyticsSnapshot snapshotOf(
    const std::vector<ModelExecution>& rows, const std::vector<Model>& models)
{
    InMemoryModelExecutionRepository executions;
    InMemoryModelRepository catalog;
    for (const auto& model : models) {
        requireAnalytics(catalog.insert(model).success(), "Could not insert the analytics model");
    }
    std::uint32_t position = 0;
    for (auto execution : rows) {
        // The ledger keeps (source, source id, position, attempt) unique.
        execution.position = position++;
        requireAnalytics(executions.insertExecution(execution).success(),
            "Could not insert the analytics execution");
    }
    const ExecutionAnalyticsService service {executions, catalog};
    const auto snapshot = service.sourceSnapshot(ModelExecutionSource::Run, kRunId);
    requireAnalytics(snapshot.success(), "The analytics snapshot must be produced");
    return snapshot.value();
}

// L4-h B2 (T2, the RED counterexample): a stored row that lost usage (unrecordedUsageTurns > 0) with a stored known zero cost and
// real recorded tokens is NOT a legacy row. Its tokens are only what was recorded, so today's catalog rates must never turn them into a
// "known" amount: the stored (0, known) pair stays, and because a usage gap makes the total unknowable the state must not read as Known.
// Uses only the public API that exists before the projection work (ModelExecution::unrecordedUsageTurns is the B1 field).
void testAStoredRowWithAUsageGapIsNeverRevaluedFromTheCatalog()
{
    auto gapRow = row("e1", "flat-model", 100'000, 1'000, 0, true);
    gapRow.unrecordedUsageTurns = 1;
    const auto gap = snapshotOf({gapRow}, {flatModel()});
    requireAnalytics(gap.totals.costMicros == 0,
        "A row with a usage gap and a stored zero cost must keep the stored zero and never be repriced from today's flat rates");
    requireAnalytics(gap.totals.priceState() == ExecutionPriceState::Unknown,
        "A usage gap with no stored amount is an unknown total, never a known one");

    // the control: the SAME row without a gap is a legacy-style row and keeps the old recompute (flat $2/$10 -> 200,000 + 10,000)
    const auto control = snapshotOf({row("e1", "flat-model", 100'000, 1'000, 0, true)}, {flatModel()});
    requireAnalytics(control.totals.costMicros == 210'000 && control.totals.priceState() == ExecutionPriceState::Known,
        "Without a gap the existing legacy recompute is unchanged");
}

// ---- L4-h B2: the usage gap is its own fact, next to (and independent of) an unset price ------------------------------------------------
// Every expected number below is a literal of the fixture, never recomputed with the formulas under test.
ModelExecution gapRow(const char* id, const ModelId& modelId, std::uint64_t input, std::uint64_t output, std::uint64_t costMicros,
    bool costPriceKnown, std::uint64_t lostTurns)
{
    auto execution = row(id, modelId, input, output, costMicros, costPriceKnown);
    execution.unrecordedUsageTurns = lostTurns;
    return execution;
}

void requireGap(const ExecutionAggregate& aggregate, std::uint64_t gapExecutions, std::uint64_t gapTurns, std::uint64_t unknownPrice,
    std::uint64_t incompleteUnion, const char* label)
{
    const std::string text = label;
    requireAnalytics(aggregate.unrecordedUsageExecutionCount == gapExecutions, (text + ": unrecordedUsageExecutionCount").c_str());
    requireAnalytics(aggregate.unrecordedUsageTurns == gapTurns, (text + ": unrecordedUsageTurns").c_str());
    requireAnalytics(aggregate.unknownPriceExecutionCount == unknownPrice, (text + ": unknownPriceExecutionCount (price only)").c_str());
    requireAnalytics(aggregate.incompleteCostExecutionCount == incompleteUnion, (text + ": incompleteCostExecutionCount (the union)").c_str());
    requireAnalytics(!aggregate.usageCountersSaturated, (text + ": no saturation").c_str());
}

// T1: one stored row with a gap of 2 turns, a KNOWN price and a positive cost is a partial total at every level; the recorded sum and
// tokens are exactly what was stored, and the price counter does NOT move.
void testAGapWithAKnownPriceIsPartialAtEveryLevel()
{
    const auto snapshot = snapshotOf({gapRow("e1", "flat-model", 100, 50, 500, true, 2)}, {flatModel()});
    requireGap(snapshot.totals, 1, 2, 0, 1, "T1 total");
    requireAnalytics(snapshot.totals.usageIncomplete() && snapshot.totals.priceState() == ExecutionPriceState::Partial,
        "T1: a gap is a partial total even though the stored price is known");
    requireAnalytics(snapshot.totals.costMicros == 500 && snapshot.totals.inputTokens == 100 && snapshot.totals.outputTokens == 50,
        "T1: the recorded amount and tokens are exactly the stored ones");
    requireAnalytics(snapshot.providers.size() == 1 && snapshot.providers[0].models.size() == 1, "T1: one provider with one model");
    requireGap(snapshot.providers[0].totals, 1, 2, 0, 1, "T1 provider");
    requireGap(snapshot.providers[0].models[0].totals, 1, 2, 0, 1, "T1 model");
    requireAnalytics(snapshot.providers[0].totals.priceState() == ExecutionPriceState::Partial
            && snapshot.providers[0].models[0].totals.priceState() == ExecutionPriceState::Partial,
        "T1: provider and model carry the same state");
}

// T2 (the part after the RED): all rows incomplete and a stored zero is UNKNOWN, never a known zero; the control row without a gap
// is untouched.
void testAGapOnlyRowWithAStoredZeroIsUnknownAndNotPriced()
{
    auto expensive = flatModel();
    expensive.inputPriceMicrosPerMillionTokens = 900'000'000;   // today's rates are large: a recompute would be loud
    const auto unknown = snapshotOf({gapRow("e1", "flat-model", 100'000, 1'000, 0, true, 1)}, {expensive});
    requireAnalytics(unknown.totals.costMicros == 0 && unknown.totals.priceState() == ExecutionPriceState::Unknown,
        "T2: a gap row with a stored zero is unknown and is not repriced from today's rates");
    requireGap(unknown.totals, 1, 1, 0, 1, "T2");
}

// T3: both reasons on one row count ONCE in the union; a full zero-priced row and a positive-cost mix; a price-only row has no gap.
void testBothReasonsOnOneRowAreOneIncompleteRow()
{
    const auto both = snapshotOf({gapRow("e1", "flat-model", 100, 50, 0, false, 1)}, {flatModel()});
    requireGap(both.totals, 1, 1, 1, 1, "T3 both reasons");
    requireAnalytics(both.totals.priceState() == ExecutionPriceState::Unknown, "T3: both reasons with no amount is unknown");

    const auto withFull = snapshotOf({gapRow("e1", "flat-model", 100, 50, 0, false, 1), row("e2", "flat-model", 0, 0, 0, true)}, {flatModel()});
    requireGap(withFull.totals, 1, 1, 1, 1, "T3 with a full zero row");
    requireAnalytics(withFull.totals.executionCount == 2 && withFull.totals.priceState() == ExecutionPriceState::Partial,
        "T3: a full (zero-cost) row next to an incomplete one makes it partial, not unknown");

    const auto positive = snapshotOf(
        {gapRow("e1", "flat-model", 100, 50, 300, false, 1), row("e2", "flat-model", 100, 50, 100, true)}, {flatModel()});
    requireGap(positive.totals, 1, 1, 1, 1, "T3 positive mix");
    requireAnalytics(positive.totals.costMicros == 400 && positive.totals.priceState() == ExecutionPriceState::Partial,
        "T3: the recorded part of a positive mix is shown as partial");

    // the control: price-only incomplete has NO usage gap
    const auto priceOnly = snapshotOf({row("e1", "flat-model", 100, 50, 0, false)}, {flatModel()});
    requireGap(priceOnly.totals, 0, 0, 1, 1, "T3 price-only control");
    requireAnalytics(!priceOnly.totals.usageIncomplete(), "T3: an unset price alone is not a usage gap");

    // a hand-built aggregate with only the OLD counter keeps its previous meaning
    ExecutionAggregate legacy;
    legacy.executionCount = 2;
    legacy.unknownPriceExecutionCount = 1;
    legacy.costMicros = 7;
    requireAnalytics(legacy.priceState() == ExecutionPriceState::Partial && !legacy.usageIncomplete() && legacy.incompleteCostCount() == 1,
        "T3: an aggregate that only knows the old counter behaves as before");
}

// T4: a filter that excludes the gap row leaves nothing incomplete; another provider/model never inherits the flag; group counters are the
// independent sum of the fixture.
void testAFilterAndGroupsKeepTheGapWhereItBelongs()
{
    InMemoryModelExecutionRepository executions;
    InMemoryModelRepository catalog;
    auto modelB = flatModel("flat-b");
    modelB.providerId = "provider-2";
    requireAnalytics(catalog.insert(flatModel("flat-a")).success() && catalog.insert(modelB).success(), "T4: seed the catalog");
    const auto base = std::chrono::system_clock::time_point {} + std::chrono::hours(24 * 365 * 30);
    auto early = gapRow("e1", "flat-a", 100, 50, 500, true, 3);
    early.createdAt = base;
    auto late = row("e2", "flat-b", 10, 5, 50, true);
    late.providerId = "provider-2";
    late.createdAt = base + std::chrono::hours(48);
    auto lateGap = gapRow("e3", "flat-a", 1, 1, 5, true, 4);
    lateGap.createdAt = base + std::chrono::hours(49);
    std::uint32_t position = 0;
    for (auto execution : {early, late, lateGap}) {
        execution.position = position++;
        requireAnalytics(executions.insertExecution(execution).success(), "T4: seed the ledger");
    }
    const ExecutionAnalyticsService service {executions, catalog};

    const auto all = service.projectSnapshot("project-1");
    requireAnalytics(all.success(), "T4: the unfiltered snapshot");
    requireGap(all.value().totals, 2, 7, 0, 2, "T4 total");   // 3 + 4 lost turns over two rows
    std::uint64_t providerOneGaps = 0;
    for (const auto& provider : all.value().providers) {
        if (provider.providerId == "provider-1") {
            providerOneGaps = provider.totals.unrecordedUsageExecutionCount;
            requireGap(provider.totals, 2, 7, 0, 2, "T4 provider-1");
        } else {
            requireGap(provider.totals, 0, 0, 0, 0, "T4 provider-2 (does not inherit the flag)");
            requireAnalytics(!provider.totals.usageIncomplete() && provider.totals.priceState() == ExecutionPriceState::Known,
                "T4: a clean provider stays a known, complete total");
        }
    }
    requireAnalytics(providerOneGaps == 2, "T4: provider-1 holds both gap rows");

    // window [base+24h, base+72h): the first (early) gap row is out; the third (lateGap) is in
    const auto windowed = service.projectSnapshot("project-1", base + std::chrono::hours(24), base + std::chrono::hours(72));
    requireAnalytics(windowed.success(), "T4: the windowed snapshot");
    requireGap(windowed.value().totals, 1, 4, 0, 1, "T4 window keeps only the in-window gap");
    // a window with only the clean row: known, not incomplete
    const auto clean = service.projectSnapshot("project-1", base + std::chrono::hours(40), base + std::chrono::hours(48) + std::chrono::minutes(1));
    requireAnalytics(clean.success() && clean.value().totals.executionCount == 1, "T4: the clean-only window");
    requireGap(clean.value().totals, 0, 0, 0, 0, "T4 clean window");
    requireAnalytics(!clean.value().totals.usageIncomplete() && clean.value().totals.priceState() == ExecutionPriceState::Known,
        "T4: a filter that excluded the gap row is known and complete");
}

// T5 (analytics): saturation comes from real stored turn counters, not from writing the flag by hand. Two rows at the largest storable
// value plus a third push the sum past UINT64_MAX: the counter stays at the ceiling, the flag is set and the total is never Known.
void testTheNewCountersSaturateAndNeverWrap()
{
    const auto largest = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    const auto snapshot = snapshotOf({gapRow("e1", "flat-model", 1, 1, 10, true, largest), gapRow("e2", "flat-model", 1, 1, 10, true, largest),
                                         gapRow("e3", "flat-model", 1, 1, 10, true, 2)},
        {flatModel()});
    requireAnalytics(snapshot.totals.unrecordedUsageTurns == std::numeric_limits<std::uint64_t>::max(), "T5: the turn counter stays at the ceiling");
    requireAnalytics(snapshot.totals.usageCountersSaturated && snapshot.totals.usageIncomplete(), "T5: saturation is reported");
    requireAnalytics(snapshot.totals.unrecordedUsageExecutionCount == 3, "T5: the row counter is exact while the turn counter saturated");
    requireAnalytics(snapshot.totals.priceState() != ExecutionPriceState::Known, "T5: a saturated total is never Known");
    // a saturated aggregate with no other incomplete reason is still not a complete total
    ExecutionAggregate onlySaturated;
    onlySaturated.executionCount = 1;
    onlySaturated.usageCountersSaturated = true;
    requireAnalytics(onlySaturated.priceState() == ExecutionPriceState::Partial && onlySaturated.usageIncomplete(),
        "T5: saturation alone is partial, not known");
}

// A stored cost with a stored price state is authoritative: it is reported as it was recorded and
// the catalog is never consulted, so a later catalog edit cannot rewrite history.
void testStoredCostAndStoredPriceStateAreAuthoritative()
{
    // Known: the stored amount, exactly known. The catalog price (flat $2/$10) would give 1,000,
    // the stored amount is deliberately different to prove the stored value wins.
    const auto known = snapshotOf({row("e1", "flat-model", 100, 50, 777, true)}, {flatModel()});
    requireAnalytics(known.totals.costMicros == 777 && known.totals.unknownPriceExecutionCount == 0
            && known.totals.priceState() == ExecutionPriceState::Known,
        "A stored known cost must be reported as stored");

    // Unknown with a positive lower bound: the stored lower bound, flagged, never revalued.
    const auto lowerBound = snapshotOf({row("e1", "flat-model", 100, 50, 777, false)}, {flatModel()});
    requireAnalytics(lowerBound.totals.costMicros == 777 && lowerBound.totals.unknownPriceExecutionCount == 1
            && lowerBound.totals.priceState() == ExecutionPriceState::Partial,
        "A stored unknown-price cost must stay a flagged lower bound");

    // Unknown with a ZERO lower bound: an unpriced execution is not free and not repriced from a
    // catalog that may have changed since - even though the flat model WOULD price this usage.
    const auto unknownZero = snapshotOf({row("e1", "flat-model", 100'000, 1'000, 0, false)}, {flatModel()});
    requireAnalytics(unknownZero.totals.costMicros == 0 && unknownZero.totals.unknownPriceExecutionCount == 1
            && unknownZero.totals.priceState() == ExecutionPriceState::Unknown,
        "A stored unknown zero must never be recomputed and must not read as a known zero");
}

// A zero cost with a known price and NO usage is an exact zero (a row that never reached a provider).
void testAnExecutionWithoutUsageIsAnExactZero()
{
    const auto exact = snapshotOf({row("e1", "tier-model", 0, 0, 0, true)}, {tierModel()});
    requireAnalytics(exact.totals.costMicros == 0 && exact.totals.unknownPriceExecutionCount == 0
            && exact.totals.priceState() == ExecutionPriceState::Known,
        "A priced execution with no usage must be an exact, known zero");
}

// Only a historical row - zero cost, price "known" by default, but real usage - on a FLAT model may
// be re-derived with the flat formula; the result is as precise as the model's prices are complete.
void testLegacyFlatRowIsRecomputedWithTheFlatFormula()
{
    // 1,000 * $2 + 500 * $10 = 7,000 micros.
    const auto legacy = snapshotOf({row("e1", "flat-model", 1'000, 500, 0, true)}, {flatModel()});
    requireAnalytics(legacy.totals.costMicros == 7'000 && legacy.totals.unknownPriceExecutionCount == 0
            && legacy.totals.priceState() == ExecutionPriceState::Known,
        "A legacy flat row must be recomputed with the flat formula");

    // A flat model whose prices were never entered cannot price the row: unknown, not a free call.
    Model unpriced = flatModel();
    unpriced.inputPriceMicrosPerMillionTokens = 0;
    unpriced.outputPriceMicrosPerMillionTokens = 0;
    const auto unpricedLegacy = snapshotOf({row("e1", "flat-model", 1'000, 500, 0, true)}, {unpriced});
    requireAnalytics(unpricedLegacy.totals.costMicros == 0 && unpricedLegacy.totals.unknownPriceExecutionCount == 1
            && unpricedLegacy.totals.priceState() == ExecutionPriceState::Unknown,
        "A legacy row on a model without entered prices must be unknown");
}

void testModernKnownZeroWithCacheAuditIsNeverRevaluedAsPlainInput()
{
    Model model = flatModel();
    model.cacheReadPriceMicrosPerMillionTokens = 200'000;
    auto modern = row("e1", "flat-model", 1, 0, 0, true);
    modern.cacheReadInputTokens = 1;
    const auto snapshot = snapshotOf({modern}, {model});
    requireAnalytics(snapshot.totals.costMicros == 0
            && snapshot.totals.unknownPriceExecutionCount == 0
            && snapshot.totals.priceState() == ExecutionPriceState::Known,
        "A durable sub-micro cache cost was revalued as plain input");
}

// A zero cost with real usage on a TIER model (or a model that is gone) can no longer be derived: a
// single aggregated input says nothing about which Responses were long. It is unknown, never a
// known zero.
void testATierOrMissingModelNeverTurnsALegacyRowIntoAKnownZero()
{
    const auto tiered = snapshotOf({row("e1", "tier-model", 300'000, 1'000, 0, true)}, {tierModel()});
    requireAnalytics(tiered.totals.costMicros == 0 && tiered.totals.unknownPriceExecutionCount == 1
            && tiered.totals.priceState() == ExecutionPriceState::Unknown,
        "A zero-cost row with usage on a tier model must be unknown, not a known zero");

    const auto missing = snapshotOf({row("e1", "deleted-model", 1'000, 500, 0, true)}, {flatModel()});
    requireAnalytics(missing.totals.costMicros == 0 && missing.totals.unknownPriceExecutionCount == 1
            && missing.totals.priceState() == ExecutionPriceState::Unknown,
        "A zero-cost row whose model is gone must be unknown, not a known zero");
}

// Ten short Responses of 50,000 input tokens sum to 500,000 > 272,000, but not one of them was
// long. The stored cost (ten short Responses at the flat price: 500,000 * $2 = 1,000,000) must be
// reported as stored - never reclassified from the aggregated input as one long Response.
void testAnAggregateAboveTheThresholdIsNeverClassifiedAsLong()
{
    const auto aggregate = snapshotOf({row("e1", "tier-model", 500'000, 0, 1'000'000, true)}, {tierModel()});
    requireAnalytics(aggregate.totals.costMicros == 1'000'000 && aggregate.totals.unknownPriceExecutionCount == 0
            && aggregate.totals.priceState() == ExecutionPriceState::Known,
        "A stored aggregate cost above the threshold must not be reclassified as long");
}

// The state is carried at every level of the projection (totals, provider, model) and combines the
// way the Manifest member projection does: Known / Partial / Unknown / None.
void testPriceStateIsProjectedAtEveryLevelAndCombinesLikeTheManifestProjection()
{
    const auto none = snapshotOf({}, {flatModel()});
    requireAnalytics(none.totals.priceState() == ExecutionPriceState::None, "No execution has no price state");

    const std::vector<ModelExecution> rows {
        row("e1", "flat-model", 100, 50, 100, true),
        row("e2", "flat-model", 100, 50, 0, false),
    };
    const auto mixed = snapshotOf(rows, {flatModel()});
    requireAnalytics(mixed.totals.executionCount == 2 && mixed.totals.costMicros == 100
            && mixed.totals.unknownPriceExecutionCount == 1
            && mixed.totals.priceState() == ExecutionPriceState::Partial,
        "A known and an unknown execution together are a partial total");
    requireAnalytics(mixed.providers.size() == 1 && mixed.providers[0].models.size() == 1,
        "The mixed rows must form one provider with one model");
    requireAnalytics(mixed.providers[0].totals.unknownPriceExecutionCount == 1
            && mixed.providers[0].totals.priceState() == ExecutionPriceState::Partial,
        "The provider aggregate must carry the same price state");
    requireAnalytics(mixed.providers[0].models[0].totals.unknownPriceExecutionCount == 1
            && mixed.providers[0].models[0].totals.priceState() == ExecutionPriceState::Partial,
        "The model aggregate must carry the same price state");

    // An exact zero next to an unknown one with no amount: something WAS priced, so it is a lower
    // bound of zero (partial), not "nothing could be priced" (unknown).
    const auto exactAndUnknown = snapshotOf(
        {row("e1", "tier-model", 0, 0, 0, true), row("e2", "tier-model", 300'000, 1'000, 0, true)},
        {tierModel()});
    requireAnalytics(exactAndUnknown.totals.costMicros == 0 && exactAndUnknown.totals.unknownPriceExecutionCount == 1
            && exactAndUnknown.totals.priceState() == ExecutionPriceState::Partial,
        "An exact zero and an unknown execution together are a partial total");

    const auto allUnknown = snapshotOf(
        {row("e1", "flat-model", 100, 50, 0, false), row("e2", "flat-model", 100, 50, 0, false)}, {flatModel()});
    requireAnalytics(allUnknown.totals.priceState() == ExecutionPriceState::Unknown,
        "Only unknown executions with no amount at all are an unknown total");
}

// L2-1 (GREEN after the declaration; it was the one RED written against the API that existed BEFORE it): an execution that finished
// at a zero price with real tokens (no cache fields, no usage gap) is stored as (cost 0, known). A later catalog price RISE must not turn
// that durable zero into an amount. The current effectiveCost() cannot tell this row from a historical one and revalues it at today's
// flat rates ($2/$10: 1,000 * $2 + 500 * $10 = 7,000). The expected literal is the stored zero, never a recomputation.
void testADurableKnownZeroIsNotRevaluedAfterACatalogPriceRise()
{
    auto freeRow = row("e1", "flat-model", 1'000, 500, 0, true);
    freeRow.priceDeclaration = ModelPriceDeclaration::ExplicitFree;   // the durable marker this scenario could not express before
    const auto snapshot = snapshotOf({freeRow}, {flatModel()});
    requireAnalytics(snapshot.totals.costMicros == 0,
        "L2-1 RED: a durable known zero was revalued from today's catalog rates");
    requireAnalytics(snapshot.totals.priceState() == ExecutionPriceState::Known && snapshot.totals.unknownPriceExecutionCount == 0,
        "L2-1 RED: a durable known zero must stay known");
}

} // namespace

int runExecutionAnalyticsServiceTests()
{
    testADurableKnownZeroIsNotRevaluedAfterACatalogPriceRise();
    testAStoredRowWithAUsageGapIsNeverRevaluedFromTheCatalog();
    testAGapWithAKnownPriceIsPartialAtEveryLevel();
    testAGapOnlyRowWithAStoredZeroIsUnknownAndNotPriced();
    testBothReasonsOnOneRowAreOneIncompleteRow();
    testAFilterAndGroupsKeepTheGapWhereItBelongs();
    testTheNewCountersSaturateAndNeverWrap();
    testStoredCostAndStoredPriceStateAreAuthoritative();
    testAnExecutionWithoutUsageIsAnExactZero();
    testLegacyFlatRowIsRecomputedWithTheFlatFormula();
    testModernKnownZeroWithCacheAuditIsNeverRevaluedAsPlainInput();
    testATierOrMissingModelNeverTurnsALegacyRowIntoAKnownZero();
    testAnAggregateAboveTheThresholdIsNeverClassifiedAsLong();
    testPriceStateIsProjectedAtEveryLevelAndCombinesLikeTheManifestProjection();
    return 0;
}
