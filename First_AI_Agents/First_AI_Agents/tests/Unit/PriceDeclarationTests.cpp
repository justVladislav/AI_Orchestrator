// L2-1: the owner's price declaration ("this model's API price is zero") and everything that depends on it, Application-only: the pure rule
// over the TEN rates, the cost calculation, the catalog service command with its single owner, the in-memory port with deterministic
// interleavings, the durable ledger marker and the analytics, the Comparison snapshot boundary and the unchanged Follow-up refusal.
//
// No Qt, HTTP, SQLite, owner database or live provider. Every expected number is a literal of the fixture (never recomputed with the
// functions under test). A failing check or any setup failure makes the process exit non-zero (the checks throw; they stay active under
// NDEBUG).

#include "ai/application/analytics/ExecutionAnalyticsService.hpp"
#include "ai/application/agents/ModelExecutionService.hpp"
#include "ai/application/budget/CostCalculation.hpp"
#include "ai/application/catalog/IModelRepository.hpp"
#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/comparison/ComparisonExecutionManager.hpp"
#include "ai/application/comparison/ComparisonService.hpp"
#include "ai/application/conversations/ChatContextAssembler.hpp"
#include "ai/application/execution/IWorkflowRunner.hpp"
#include "ai/application/inmemory/InMemoryComparisonSessionRepository.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/planning/FollowUpComposerQuote.hpp"
#include "ai/application/projects/ProjectService.hpp"
#include "ai/application/Sha256.hpp"

#include "PriceDeclarationTestSupport.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace ai::application;
namespace common = ai::common;

namespace {

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
T must(const common::Result<T>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code + " / " + result.error()->message);
    return result.value();
}

void mustVoid(const common::Result<void>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code + " / " + result.error()->message);
}

template <typename T>
std::string codeOf(const common::Result<T>& result)
{
    return result.success() ? std::string("<ok>") : result.error()->code;
}

std::string codeOf(const common::Result<void>& result)
{
    return result.success() ? std::string("<ok>") : result.error()->code;
}

// ---- fixtures -----------------------------------------------------------------------------------------------------------------

// All ten rates ZERO, a long-context tier that is enabled (threshold 272,000 < window) but unpriced: the tier threshold is not a rate.
Model zeroModel(const char* id = "model-1")
{
    Model model;
    model.id = id;
    model.providerId = "provider-1";
    model.apiModelId = id;
    model.displayName = id;
    model.contextWindowTokens = 1'050'000;
    model.maxOutputTokens = 4096;
    model.longContextPricing.thresholdInputTokens = 272'000;
    return model;
}

// The same all-zero rates WITHOUT a tier: the shape a legacy row can still be revalued on.
Model flatZeroModel(const char* id = "model-1")
{
    Model model = zeroModel(id);
    model.longContextPricing = {};
    return model;
}

Model freeModel(const char* id = "model-1")
{
    Model model = zeroModel(id);
    model.priceDeclaration = ModelPriceDeclaration::ExplicitFree;
    return model;
}

// $2 / $10 flat, no tier (the analytics fixtures use the same literals).
Model pricedModel(const char* id = "model-1")
{
    Model model = zeroModel(id);
    model.longContextPricing = {};
    model.inputPriceMicrosPerMillionTokens = 2'000'000;
    model.outputPriceMicrosPerMillionTokens = 10'000'000;
    return model;
}

ai::models::TokenUsage usageOf(std::uint64_t input, std::uint64_t output, std::uint64_t cacheWrite = 0, std::uint64_t cacheRead = 0)
{
    ai::models::TokenUsage usage;
    usage.inputTokens = input;
    usage.outputTokens = output;
    usage.cacheCreationInputTokens = cacheWrite;
    usage.cacheReadInputTokens = cacheRead;
    return usage;
}

// The ten rates, one setter each: five flat, five of the long-context tier.
struct RateSetter {
    const char* name;
    std::function<void(Model&)> set;
};

std::vector<RateSetter> tenRates()
{
    return {
        {"flat input", [](Model& m) { m.inputPriceMicrosPerMillionTokens = 1; }},
        {"flat output", [](Model& m) { m.outputPriceMicrosPerMillionTokens = 1; }},
        {"flat cache write", [](Model& m) { m.cacheWritePriceMicrosPerMillionTokens = 1; }},
        {"flat cache read", [](Model& m) { m.cacheReadPriceMicrosPerMillionTokens = 1; }},
        {"flat cache write one hour", [](Model& m) { m.cacheWriteOneHourPriceMicrosPerMillionTokens = 1; }},
        {"long input", [](Model& m) { m.longContextPricing.inputPriceMicrosPerMillionTokens = 1; }},
        {"long output", [](Model& m) { m.longContextPricing.outputPriceMicrosPerMillionTokens = 1; }},
        {"long cache write", [](Model& m) { m.longContextPricing.cacheWritePriceMicrosPerMillionTokens = 1; }},
        {"long cache read", [](Model& m) { m.longContextPricing.cacheReadPriceMicrosPerMillionTokens = 1; }},
        {"long cache write one hour", [](Model& m) { m.longContextPricing.cacheWriteOneHourPriceMicrosPerMillionTokens = 1; }}};
}

// ---- the pure rule ------------------------------------------------------------------------------------------------------------

void testTheTokensAreStrict()
{
    require(std::string(modelPriceDeclarationToken(ModelPriceDeclaration::Unspecified)) == "unspecified", "the unspecified spelling");
    require(std::string(modelPriceDeclarationToken(ModelPriceDeclaration::ExplicitFree)) == "explicit_free", "the free spelling");
    require(parseModelPriceDeclarationToken("unspecified") == ModelPriceDeclaration::Unspecified, "parse unspecified");
    require(parseModelPriceDeclarationToken("explicit_free") == ModelPriceDeclaration::ExplicitFree, "parse free");
    // anything else is neither value: never repaired into Unspecified, never read as free
    for (const std::string text : {std::string {}, std::string {"Explicit_Free"}, std::string {"EXPLICIT_FREE"}, std::string {"free"},
             std::string {" explicit_free"}, std::string {"explicit_free "}, std::string {"unspecified\n"}, std::string {"priced"},
             std::string {"explicit_free\0x", 15}, std::string {"explicit_fre"}}) {
        require(!parseModelPriceDeclarationToken(text).has_value(), "an unknown spelling must not parse: '" + text + "'");
    }
}

void testEachOfTheTenRatesAloneBlocksFreeAndThresholdIsNotARate()
{
    const auto rates = tenRates();
    require(rates.size() == 10, "the rule has exactly ten rates");
    for (const auto& rate : rates) {
        Model model = freeModel();
        rate.set(model);
        require(modelHasNonZeroRate(model), std::string("the rate is seen: ") + rate.name);
        require(checkModelPriceDeclaration(model) == ModelPriceDeclarationProblem::FreeWithNonZeroRate,
            std::string("a declared-free model with ONLY this rate non-zero is contradictory: ") + rate.name);
        require(provenPriceDeclaration(model) == ModelPriceDeclaration::Unspecified,
            std::string("a contradictory declaration is never durable proof: ") + rate.name);
        model.priceDeclaration = ModelPriceDeclaration::Unspecified;
        require(checkModelPriceDeclaration(model) == ModelPriceDeclarationProblem::None,
            std::string("without the declaration a rate is an ordinary price: ") + rate.name);
    }
    Model onlyThreshold = freeModel();
    require(onlyThreshold.longContextPricing.enabled() && !modelHasNonZeroRate(onlyThreshold), "the threshold alone is not a rate");
    require(checkModelPriceDeclaration(onlyThreshold) == ModelPriceDeclarationProblem::None, "free with a threshold and no rate is consistent");
    require(provenPriceDeclaration(onlyThreshold) == ModelPriceDeclaration::ExplicitFree, "a consistent declaration is proven");
    require(provenPriceDeclaration(zeroModel()) == ModelPriceDeclaration::Unspecified, "an undeclared model proves nothing");
}

// ---- the cost calculation -----------------------------------------------------------------------------------------------------

void requireCost(const CostBreakdown& cost, std::uint64_t micros, bool known, const std::string& what)
{
    require(cost.costMicros == micros, what + ": cost " + std::to_string(cost.costMicros) + " != " + std::to_string(micros));
    require(cost.priceKnown == known, what + ": priceKnown is " + (cost.priceKnown ? "true" : "false"));
}

void testWithoutTheDeclarationNothingChanges()
{
    // all rates zero and an undeclared model: a used category with a zero rate is unknown, never free (the pre-L2 behaviour, literals)
    requireCost(computeSingleResponseCostMicros(zeroModel(), usageOf(1'000, 500)), 0, false, "undeclared all-zero model with usage");
    requireCost(computeAggregatedExecutionCostMicros(zeroModel(), usageOf(1'000, 500)), 0, false, "undeclared all-zero, aggregated");
    requireCost(computeSingleResponseCostMicros(zeroModel(), usageOf(0, 0)), 0, true, "undeclared model, no usage: an exact zero");
    // partial rates: an unused category stays unknown only when it is used
    Model partial = zeroModel();
    partial.inputPriceMicrosPerMillionTokens = 2'000'000;
    requireCost(computeSingleResponseCostMicros(partial, usageOf(1'000, 0)), 2'000, true, "only input used and priced");
    requireCost(computeSingleResponseCostMicros(partial, usageOf(1'000, 500)), 2'000, false, "output used, its rate not entered");
    // a priced model is priced as before
    requireCost(computeSingleResponseCostMicros(pricedModel(), usageOf(1'000, 500)), 7'000, true, "priced model");
}

void testAFreeModelPricesEveryValidUsageAtExactlyZero()
{
    const Model free = freeModel();
    requireCost(computeSingleResponseCostMicros(free, usageOf(1'000, 500)), 0, true, "free, plain usage");
    requireCost(computeAggregatedExecutionCostMicros(free, usageOf(1'000, 500)), 0, true, "free, aggregated plain usage");
    requireCost(computeSingleResponseCostMicros(free, usageOf(0, 0)), 0, true, "free, no usage");
    requireCost(computeSingleResponseCostMicros(free, usageOf(1'000, 500, 200, 300)), 0, true, "free, cache write and read");

    auto withDuration = usageOf(1'000, 500, 200, 0);
    withDuration.cacheCreationDuration.known = true;
    withDuration.cacheCreationDuration.fiveMinuteTokens = 150;
    withDuration.cacheCreationDuration.oneHourTokens = 50;
    requireCost(computeSingleResponseCostMicros(free, withDuration), 0, true, "free, a consistent cache-duration partition");

    // a long-context response: classified by the model's own threshold; the partition and every token total stay exactly as they were
    ai::models::TokenUsage total;
    accumulateResponseUsage(total, usageOf(300'000, 1'000, 50'000, 200'000), free.longContextPricing.thresholdInputTokens);
    require(!total.longContext.empty() && total.longContext.inputTokens == 300'000 && total.inputTokens == 300'000
            && total.outputTokens == 1'000 && total.cacheCreationInputTokens == 50'000 && total.cacheReadInputTokens == 200'000,
        "the accumulator built the long partition and kept every total");
    const auto before = total;
    requireCost(computeAggregatedExecutionCostMicros(free, total), 0, true, "free, a valid long-context partition");
    require(total.inputTokens == before.inputTokens && total.outputTokens == before.outputTokens
            && total.longContext.inputTokens == before.longContext.inputTokens && total.accountingTrusted == before.accountingTrusted,
        "pricing a free usage changes no token");
    requireCost(computeAggregatedExecutionCostMicros(zeroModel(), total), 0, false, "the same long usage on an UNDECLARED zero model is unknown");
    requireCost(computeSingleResponseCostMicros(free, usageOf(300'000, 1'000, 50'000, 200'000)), 0, true, "free, one long response");
}

void testAFreeModelNeverRepairsAMalformedUsage()
{
    const Model free = freeModel();
    requireCost(computeSingleResponseCostMicros(free, usageOf(500, 10, 0, 600)), 0, false, "cache read above the input total");
    requireCost(computeSingleResponseCostMicros(free, usageOf(500, 10, 300, 300)), 0, false, "cache write + read above the input total");

    auto untrusted = usageOf(1'000, 500);
    untrusted.accountingTrusted = false;
    requireCost(computeAggregatedExecutionCostMicros(free, untrusted), 0, false, "untrusted accounting");

    auto mismatch = usageOf(1'000, 500, 200, 0);
    mismatch.cacheCreationDuration.known = true;
    mismatch.cacheCreationDuration.fiveMinuteTokens = 100;
    mismatch.cacheCreationDuration.oneHourTokens = 50;   // 150 != 200
    requireCost(computeAggregatedExecutionCostMicros(free, mismatch), 0, false, "a cache-duration partition that does not equal the cache write");

    auto detailWithoutPartition = usageOf(1'000, 500, 200, 0);
    detailWithoutPartition.cacheCreationDuration.known = false;
    detailWithoutPartition.cacheCreationDuration.fiveMinuteTokens = 10;
    requireCost(computeAggregatedExecutionCostMicros(free, detailWithoutPartition), 0, false, "cache-duration detail without a known partition");

    auto invalidPartition = usageOf(100, 10);
    invalidPartition.longContext.inputTokens = 500;   // not a subset of the total
    requireCost(computeAggregatedExecutionCostMicros(free, invalidPartition), 0, false, "a long partition that is not a subset of the totals");

    // a partition on a model whose tier is disabled: the free answer never covers a tariff the model does not have
    ai::models::TokenUsage total;
    accumulateResponseUsage(total, usageOf(300'000, 1'000), 272'000);
    Model noTier = freeModel();
    noTier.longContextPricing = {};
    requireCost(computeAggregatedExecutionCostMicros(noTier, total), 0, false, "a long partition while the free model has no tier");
}

void testADeclarationThatContradictsTheRatesIsNeverHonoured()
{
    Model contradictory = freeModel();
    contradictory.inputPriceMicrosPerMillionTokens = 2'000'000;
    contradictory.outputPriceMicrosPerMillionTokens = 10'000'000;
    // priced exactly as an undeclared model would be (1,000 * $2 + 500 * $10 = 7,000), but never reported as known
    requireCost(computeSingleResponseCostMicros(contradictory, usageOf(1'000, 500)), 7'000, false, "free + rates, single");
    requireCost(computeAggregatedExecutionCostMicros(contradictory, usageOf(1'000, 500)), 7'000, false, "free + rates, aggregated");
}

// ---- the catalog service: single owner, old DTOs, atomic guard ----------------------------------------------------------------

struct Catalog {
    InMemoryProviderRepository providers;
    InMemoryModelRepository models {providers};
    ProviderCatalogService service {providers, models};
    ProviderId providerId;
    ModelId modelId;

    explicit Catalog(const std::string& kind = "local", const std::string& baseUrl = "http://127.0.0.1:11434/v1")
    {
        providerId = must(service.createProvider({"Local", kind, baseUrl, true, std::nullopt}), "create provider");
        CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = "qwen3:8b";
        request.displayName = "Qwen 3";
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        modelId = must(service.createModel(request), "create model");
    }

    [[nodiscard]] Model stored() const
    {
        const auto found = must(models.findById(modelId), "read the model");
        if (!found.has_value()) throw std::runtime_error("the model vanished");
        return *found;
    }
};

UpdateModelRequest updateOf(const Model& m)
{
    UpdateModelRequest request;
    request.id = m.id;
    request.apiModelId = m.apiModelId;
    request.displayName = m.displayName;
    request.contextWindowTokens = m.contextWindowTokens;
    request.maxOutputTokens = m.maxOutputTokens;
    request.inputPriceMicrosPerMillionTokens = m.inputPriceMicrosPerMillionTokens;
    request.outputPriceMicrosPerMillionTokens = m.outputPriceMicrosPerMillionTokens;
    request.cacheWritePriceMicrosPerMillionTokens = m.cacheWritePriceMicrosPerMillionTokens;
    request.cacheReadPriceMicrosPerMillionTokens = m.cacheReadPriceMicrosPerMillionTokens;
    return request;
}

void testANewModelIsUnspecifiedAndOnlyTheCommandDeclaresIt()
{
    Catalog catalog;
    require(catalog.stored().priceDeclaration == ModelPriceDeclaration::Unspecified, "a new model is unspecified");

    // a Model handed to insert with a declaration never stores it
    Model smuggled = zeroModel("smuggled");
    smuggled.providerId = catalog.providerId;
    smuggled.priceDeclaration = ModelPriceDeclaration::ExplicitFree;
    const auto inserted = must(catalog.models.insert(smuggled), "insert");
    require(inserted.priceDeclaration == ModelPriceDeclaration::Unspecified, "insert returns what is stored: unspecified");
    require(must(catalog.models.findById("smuggled"), "read").value().priceDeclaration == ModelPriceDeclaration::Unspecified,
        "insert never stores a given declaration");

    mustVoid(catalog.service.setModelPriceDeclaration(catalog.modelId, ModelPriceDeclaration::ExplicitFree), "declare free");
    require(catalog.stored().priceDeclaration == ModelPriceDeclaration::ExplicitFree, "the command declares it");
    require(catalog.service.setModelPriceDeclaration(catalog.modelId, ModelPriceDeclaration::ExplicitFree).success(), "declaring the same value again succeeds");
    require(codeOf(catalog.service.setModelPriceDeclaration("missing", ModelPriceDeclaration::ExplicitFree)) == "model.not_found", "free: no such model");
    require(codeOf(catalog.service.setModelPriceDeclaration("missing", ModelPriceDeclaration::Unspecified)) == "model.not_found", "unspecified: no such model");
}

void testAnOldEditorNeitherSetsNorWipesTheDeclarationAndAdmissionIsUntouched()
{
    Catalog catalog;
    mustVoid(catalog.service.setModelAgentToolAdmission(catalog.modelId, true), "grant admission");
    const std::string token = catalog.stored().agentToolAdmission;
    require(!token.empty(), "the admission is granted");
    mustVoid(catalog.service.setModelPriceDeclaration(catalog.modelId, ModelPriceDeclaration::ExplicitFree), "declare free");
    require(catalog.stored().agentToolAdmission == token, "declaring free leaves the admission byte for byte");

    // the old DTO (no declaration field) with the same zero rates: the declaration and the admission both survive
    auto edit = updateOf(catalog.stored());
    edit.displayName = "Renamed";
    mustVoid(catalog.service.updateModel(edit), "an ordinary edit");
    const Model afterEdit = catalog.stored();
    require(afterEdit.displayName == "Renamed" && afterEdit.priceDeclaration == ModelPriceDeclaration::ExplicitFree && afterEdit.agentToolAdmission == token,
        "an ordinary edit keeps the declaration and the admission");
    mustVoid(catalog.service.setModelEnabled(catalog.modelId, false), "disable");
    require(catalog.stored().priceDeclaration == ModelPriceDeclaration::ExplicitFree, "enabling/disabling keeps the declaration");

    // a rate under an active declaration is refused, nothing is written
    for (const auto& rate : tenRates()) {
        Model target = catalog.stored();
        rate.set(target);
        // the long-context rates need the tier that the update validates (threshold below the window)
        auto request = updateOf(target);
        request.longContextPricing = target.longContextPricing;
        request.longContextPricing->thresholdInputTokens = 16'000;
        request.cacheWriteOneHourPriceMicrosPerMillionTokens = target.cacheWriteOneHourPriceMicrosPerMillionTokens;
        const auto refused = catalog.service.updateModel(request);
        require(codeOf(refused) == kModelPriceConflictCode, std::string("a rate under an active free declaration is refused: ") + rate.name
            + " (got " + codeOf(refused) + ")");
        const Model unchanged = catalog.stored();
        require(!modelHasNonZeroRate(unchanged) && unchanged.priceDeclaration == ModelPriceDeclaration::ExplicitFree
                && unchanged.longContextPricing.thresholdInputTokens == 0,
            std::string("the refused edit wrote nothing: ") + rate.name);
    }

    // removing the declaration leaves the zero rates: the model is "price not set", never silently priced
    mustVoid(catalog.service.setModelPriceDeclaration(catalog.modelId, ModelPriceDeclaration::Unspecified), "remove the declaration");
    require(catalog.stored().priceDeclaration == ModelPriceDeclaration::Unspecified && !modelHasNonZeroRate(catalog.stored()), "zero rates stay zero");
    require(catalog.stored().agentToolAdmission == token, "removing the declaration leaves the admission");
    requireCost(computeSingleResponseCostMicros(catalog.stored(), usageOf(1'000, 500)), 0, false, "after the removal the model is unknown again");
    // and now a price may be entered; free is refused while it is there
    auto priced = updateOf(catalog.stored());
    priced.inputPriceMicrosPerMillionTokens = 2'000'000;
    priced.outputPriceMicrosPerMillionTokens = 10'000'000;
    mustVoid(catalog.service.updateModel(priced), "enter a price");
    require(codeOf(catalog.service.setModelPriceDeclaration(catalog.modelId, ModelPriceDeclaration::ExplicitFree)) == kModelPriceConflictCode,
        "free is refused while a rate is entered");
    require(catalog.stored().priceDeclaration == ModelPriceDeclaration::Unspecified, "...and nothing was written");

    // revoking admission leaves the declaration
    mustVoid(catalog.service.setModelPriceDeclaration(catalog.modelId, ModelPriceDeclaration::Unspecified), "unspecified again");
    mustVoid(catalog.service.setModelAgentToolAdmission(catalog.modelId, false), "revoke admission");
    require(catalog.stored().agentToolAdmission.empty(), "the admission is revoked");
}

void testEachOfTheTenRatesAloneRefusesTheServiceAndThePortCommand()
{
    for (const auto& rate : tenRates()) {
        Catalog catalog;
        Model target = catalog.stored();
        rate.set(target);
        target.longContextPricing.thresholdInputTokens = 16'000;
        must(catalog.models.update(target), "write the single rate straight into the store");
        require(codeOf(catalog.service.setModelPriceDeclaration(catalog.modelId, ModelPriceDeclaration::ExplicitFree)) == kModelPriceConflictCode,
            std::string("the service refuses free with only this rate: ") + rate.name);
        require(codeOf(catalog.models.setPriceDeclaration(catalog.modelId, ModelPriceDeclaration::ExplicitFree)) == kModelPriceConflictCode,
            std::string("the port refuses free with only this rate: ") + rate.name);
        require(catalog.stored().priceDeclaration == ModelPriceDeclaration::Unspecified, std::string("nothing was written: ") + rate.name);
    }
}

// R1: the C++ enum is closed. Values outside {Unspecified, ExplicitFree} (made with a cast, never produced by the persisted spelling parser)
// are refused by name BEFORE anything is written; they are neither normalised into Unspecified nor stored as they are.
const ModelPriceDeclaration kUnknownDeclarations[] = {
    static_cast<ModelPriceDeclaration>(2),
    static_cast<ModelPriceDeclaration>(-1),
    static_cast<ModelPriceDeclaration>(std::numeric_limits<int>::max())};

// A forwarding repository that counts how many times the declaration command reached the port.
class SpyModelRepository final : public IModelRepository {
public:
    explicit SpyModelRepository(InMemoryModelRepository& inner) : inner_(inner) {}
    int setPriceDeclarationCalls {0};

    common::Result<Model> insert(Model model) override { return inner_.insert(std::move(model)); }
    common::Result<Model> update(Model model) override { return inner_.update(std::move(model)); }
    [[nodiscard]] common::Result<std::optional<Model>> findById(const ModelId& id) const override { return inner_.findById(id); }
    [[nodiscard]] common::Result<std::vector<Model>> listAll(const std::optional<ProviderId>& providerId) const override
    {
        return inner_.listAll(providerId);
    }
    common::Result<void> setDefaultModel(const ProviderId& providerId, const ModelId& modelId) override
    {
        return inner_.setDefaultModel(providerId, modelId);
    }
    common::Result<void> remove(const ModelId& id) override { return inner_.remove(id); }
    common::Result<void> grantAgentToolAdmission(const AgentToolAdmissionGrant& grant) override { return inner_.grantAgentToolAdmission(grant); }
    common::Result<void> revokeAgentToolAdmission(const ModelId& id) override { return inner_.revokeAgentToolAdmission(id); }
    common::Result<void> setPriceDeclaration(const ModelId& id, ModelPriceDeclaration declaration) override
    {
        ++setPriceDeclarationCalls;
        return inner_.setPriceDeclaration(id, declaration);
    }

private:
    InMemoryModelRepository& inner_;
};

// Every field a write could touch, compared one by one (the declaration, the ten rates through the shared predicate, the stamps, the rest).
bool sameModelState(const Model& a, const Model& b)
{
    return a.id == b.id && a.priceDeclaration == b.priceDeclaration && a.updatedAt == b.updatedAt && a.createdAt == b.createdAt
        && a.agentToolAdmission == b.agentToolAdmission && a.displayName == b.displayName && a.apiModelId == b.apiModelId
        && a.enabled == b.enabled && a.isDefault == b.isDefault && a.contextWindowTokens == b.contextWindowTokens
        && modelHasNonZeroRate(a) == modelHasNonZeroRate(b) && a.inputPriceMicrosPerMillionTokens == b.inputPriceMicrosPerMillionTokens
        && a.longContextPricing == b.longContextPricing;
}

void testAnUnknownDeclarationIsRefusedByNameBeforeAnyWrite()
{
    for (const ModelPriceDeclaration unknown : kUnknownDeclarations) {
        for (const bool startFree : {true, false}) {
            Catalog catalog;
            if (startFree) mustVoid(catalog.service.setModelPriceDeclaration(catalog.modelId, ModelPriceDeclaration::ExplicitFree), "declare free");
            const Model before = catalog.stored();
            require(codeOf(catalog.service.setModelPriceDeclaration(catalog.modelId, unknown)) == "model.price_declaration_invalid",
                "the service refuses an unknown declaration by name");
            require(codeOf(catalog.models.setPriceDeclaration(catalog.modelId, unknown)) == "model.price_declaration_invalid",
                "the in-memory port refuses an unknown declaration by name");
            require(sameModelState(catalog.stored(), before) && catalog.stored().priceDeclaration
                        == (startFree ? ModelPriceDeclaration::ExplicitFree : ModelPriceDeclaration::Unspecified),
                "the stored model is exactly as before (a free declaration stands, an unspecified one is not promoted or invented)");
            require(codeOf(catalog.models.setPriceDeclaration("missing", unknown)) == "model.price_declaration_invalid"
                    && codeOf(catalog.service.setModelPriceDeclaration("missing", unknown)) == "model.price_declaration_invalid",
                "an unknown value is refused before the model is even looked up");
        }
    }
    // the service does NOT delegate an unknown value: a spy port sees zero calls, and exactly one for each valid value
    InMemoryProviderRepository providers;
    InMemoryModelRepository inner {providers};
    SpyModelRepository spy {inner};
    ProviderCatalogService service {providers, spy};
    const auto providerId = must(service.createProvider({"Local", "local", "http://127.0.0.1:11434/v1", true, std::nullopt}), "provider");
    CreateModelRequest request;
    request.providerId = providerId;
    request.apiModelId = "m";
    request.displayName = "m";
    request.contextWindowTokens = 32768;
    request.maxOutputTokens = 4096;
    const auto modelId = must(service.createModel(request), "model");
    for (const ModelPriceDeclaration unknown : kUnknownDeclarations) {
        require(codeOf(service.setModelPriceDeclaration(modelId, unknown)) == "model.price_declaration_invalid", "the service refuses it");
    }
    require(spy.setPriceDeclarationCalls == 0, "the service never delegated an unknown declaration to the port");
    mustVoid(service.setModelPriceDeclaration(modelId, ModelPriceDeclaration::ExplicitFree), "control: free");
    mustVoid(service.setModelPriceDeclaration(modelId, ModelPriceDeclaration::Unspecified), "control: unspecified");
    require(spy.setPriceDeclarationCalls == 2, "each valid value is delegated exactly once");
}

void testAnUnknownDeclarationOnAModelGivesNoKnownAmount()
{
    for (const ModelPriceDeclaration unknown : kUnknownDeclarations) {
        Model priced = pricedModel();
        priced.priceDeclaration = unknown;
        Model zero = flatZeroModel();
        zero.priceDeclaration = unknown;
        Model tiered = zeroModel();
        tiered.longContextPricing.inputPriceMicrosPerMillionTokens = 4'000'000;
        tiered.priceDeclaration = unknown;
        for (const Model* model : {&priced, &zero, &tiered}) {
            requireCost(computeSingleResponseCostMicros(*model, usageOf(1'000, 500)), 0, false, "unknown declaration, single");
            requireCost(computeAggregatedExecutionCostMicros(*model, usageOf(1'000, 500)), 0, false, "unknown declaration, aggregated");
            requireCost(computeSingleResponseCostMicros(*model, usageOf(0, 0)), 0, false, "unknown declaration, no usage: still no known zero");
            requireCost(computeSingleResponseCostMicros(*model, usageOf(300'000, 1'000, 50'000, 200'000)), 0, false, "unknown declaration, long-context usage");
        }
    }
    // the two valid values keep their arithmetic (controls)
    requireCost(computeSingleResponseCostMicros(pricedModel(), usageOf(1'000, 500)), 7'000, true, "control: Unspecified priced");
    requireCost(computeSingleResponseCostMicros(freeModel(), usageOf(1'000, 500)), 0, true, "control: ExplicitFree");
    Model contradictory = freeModel();
    contradictory.inputPriceMicrosPerMillionTokens = 2'000'000;
    requireCost(computeSingleResponseCostMicros(contradictory, usageOf(1'000, 0)), 2'000, false, "control: free + a rate is never a known free");
    require(provenPriceDeclaration(pricedModel()) == ModelPriceDeclaration::Unspecified, "control: a priced model proves nothing");
    Model unknownCopy = pricedModel();
    unknownCopy.priceDeclaration = kUnknownDeclarations[0];
    require(provenPriceDeclaration(unknownCopy) == ModelPriceDeclaration::Unspecified, "an unknown declaration proves nothing either");
}

void testAnUnknownFinishMarkerLeavesTheInMemoryRowUntouched()
{
    InMemoryModelExecutionRepository repository;
    ModelExecutionService service {repository};
    CreateModelExecutionRequest create;
    create.source = ModelExecutionSource::Chat;
    create.sourceId = "chat-unknown";
    create.providerId = "provider-1";
    create.modelId = "model-1";
    create.role = "assistant";
    const auto created = must(service.createExecution(create), "create");
    must(service.startExecution(created.id), "start");
    const auto before = must(repository.findExecution(created.id), "read").value();
    for (const ModelPriceDeclaration unknown : kUnknownDeclarations) {
        FinishModelExecutionRequest finish;
        finish.status = ModelExecutionStatus::Completed;
        finish.inputTokens = 10;
        finish.outputTokens = 5;
        finish.costPriceKnown = true;
        finish.priceDeclaration = unknown;
        require(codeOf(service.finishExecution(created.id, finish)) == "model_execution.invalid_price_declaration", "the service refuses an unknown marker by name");
        const auto row = must(repository.findExecution(created.id), "read").value();
        require(row.status == ModelExecutionStatus::Running && before.status == ModelExecutionStatus::Running
                && row.priceDeclaration == before.priceDeclaration && row.priceDeclaration == ModelPriceDeclaration::Unspecified
                && row.inputTokens == before.inputTokens && row.outputTokens == before.outputTokens && row.costMicros == before.costMicros
                && row.costPriceKnown == before.costPriceKnown && row.finishedAt == before.finishedAt && row.startedAt == before.startedAt,
            "the Running row is exactly as it was: not finished, not marked, same tokens and cost");
    }
    FinishModelExecutionRequest valid;
    valid.status = ModelExecutionStatus::Completed;
    valid.inputTokens = 10;
    valid.outputTokens = 5;
    valid.costPriceKnown = true;
    valid.priceDeclaration = ModelPriceDeclaration::Unspecified;
    require(must(service.finishExecution(created.id, valid), "control: Unspecified finishes").priceDeclaration == ModelPriceDeclaration::Unspecified,
        "control: the same row finishes with a valid marker");
}

// A repository that runs a hook ONCE, right after the first findById answered: the deterministic "somebody wrote between the read and the
// write" interleaving. Everything else forwards to the honest in-memory store.
class RacingModelRepository final : public IModelRepository {
public:
    explicit RacingModelRepository(InMemoryModelRepository& inner) : inner_(inner) {}
    mutable std::function<void()> afterFirstFind;   // fired once from the const read, like a writer that lands in between

    common::Result<Model> insert(Model model) override { return inner_.insert(std::move(model)); }
    common::Result<Model> update(Model model) override { return inner_.update(std::move(model)); }
    [[nodiscard]] common::Result<std::optional<Model>> findById(const ModelId& id) const override
    {
        auto result = inner_.findById(id);
        if (afterFirstFind) {
            auto hook = std::move(afterFirstFind);
            afterFirstFind = nullptr;
            hook();
        }
        return result;
    }
    [[nodiscard]] common::Result<std::vector<Model>> listAll(const std::optional<ProviderId>& providerId) const override
    {
        return inner_.listAll(providerId);
    }
    common::Result<void> setDefaultModel(const ProviderId& providerId, const ModelId& modelId) override
    {
        return inner_.setDefaultModel(providerId, modelId);
    }
    common::Result<void> remove(const ModelId& id) override { return inner_.remove(id); }
    common::Result<void> grantAgentToolAdmission(const AgentToolAdmissionGrant& grant) override { return inner_.grantAgentToolAdmission(grant); }
    common::Result<void> revokeAgentToolAdmission(const ModelId& id) override { return inner_.revokeAgentToolAdmission(id); }
    common::Result<void> setPriceDeclaration(const ModelId& id, ModelPriceDeclaration declaration) override
    {
        return inner_.setPriceDeclaration(id, declaration);
    }

private:
    InMemoryModelRepository& inner_;
};

void testTheInterleavingsAreDeterministicallyRefused()
{
    // (1) the service read zero rates, then a price landed, then the declaration is written: the port refuses, the price survives
    {
        InMemoryProviderRepository providers;
        InMemoryModelRepository inner {providers};
        RacingModelRepository racing {inner};
        ProviderCatalogService service {providers, racing};
        const auto providerId = must(service.createProvider({"Local", "local", "http://127.0.0.1:11434/v1", true, std::nullopt}), "provider");
        CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = "m";
        request.displayName = "m";
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        const auto modelId = must(service.createModel(request), "model");
        racing.afterFirstFind = [&] {
            Model priced = must(inner.findById(modelId), "read").value();
            priced.inputPriceMicrosPerMillionTokens = 7;
            must(inner.update(priced), "a price lands between the read and the write");
        };
        require(codeOf(service.setModelPriceDeclaration(modelId, ModelPriceDeclaration::ExplicitFree)) == kModelPriceConflictCode,
            "a price that landed between the read and the grant is not declared free");
        const Model stored = must(inner.findById(modelId), "read").value();
        require(stored.priceDeclaration == ModelPriceDeclaration::Unspecified && stored.inputPriceMicrosPerMillionTokens == 7,
            "the price survived and nothing was declared");
    }
    // (2) the service read an UNSPECIFIED model with zero rates for an edit, the declaration was granted, then the old edit arrives with a rate
    {
        InMemoryProviderRepository providers;
        InMemoryModelRepository inner {providers};
        RacingModelRepository racing {inner};
        ProviderCatalogService service {providers, racing};
        const auto providerId = must(service.createProvider({"Local", "local", "http://127.0.0.1:11434/v1", true, std::nullopt}), "provider");
        CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = "m";
        request.displayName = "m";
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        const auto modelId = must(service.createModel(request), "model");
        racing.afterFirstFind = [&] { mustVoid(inner.setPriceDeclaration(modelId, ModelPriceDeclaration::ExplicitFree), "grant between the read and the write"); };
        auto edit = updateOf(must(inner.findById(modelId), "read").value());
        edit.outputPriceMicrosPerMillionTokens = 9;
        require(codeOf(service.updateModel(edit)) == kModelPriceConflictCode, "an edit that was read before the grant cannot write a rate after it");
        const Model stored = must(inner.findById(modelId), "read").value();
        require(stored.priceDeclaration == ModelPriceDeclaration::ExplicitFree && stored.outputPriceMicrosPerMillionTokens == 0,
            "the declaration stands and the rate was not written");
    }
    // (3) a stale full copy offered to the store's own update after the grant
    {
        Catalog catalog;
        const Model stale = catalog.stored();   // unspecified, zero rates
        mustVoid(catalog.service.setModelPriceDeclaration(catalog.modelId, ModelPriceDeclaration::ExplicitFree), "grant");
        Model priced = stale;
        priced.inputPriceMicrosPerMillionTokens = 5;
        require(codeOf(catalog.models.update(priced)) == kModelPriceConflictCode, "the store itself refuses the stale rate");
        require(catalog.stored().priceDeclaration == ModelPriceDeclaration::ExplicitFree && !modelHasNonZeroRate(catalog.stored()), "nothing changed");
        // the same stale copy with zero rates is a normal edit and does not revoke the declaration
        Model renamed = stale;
        renamed.displayName = "stale rename";
        const auto written = must(catalog.models.update(renamed), "a zero-rate stale copy");
        require(written.priceDeclaration == ModelPriceDeclaration::ExplicitFree && catalog.stored().priceDeclaration == ModelPriceDeclaration::ExplicitFree,
            "a stale copy can neither drop nor restore the declaration");
    }
}

class MinimalModelRepository final : public IModelRepository {
public:
    common::Result<Model> insert(Model model) override { return common::Result<Model>::ok(std::move(model)); }
    common::Result<Model> update(Model model) override { return common::Result<Model>::ok(std::move(model)); }
    [[nodiscard]] common::Result<std::optional<Model>> findById(const ModelId&) const override
    {
        return common::Result<std::optional<Model>>::ok(std::nullopt);
    }
    [[nodiscard]] common::Result<std::vector<Model>> listAll(const std::optional<ProviderId>&) const override
    {
        return common::Result<std::vector<Model>>::ok({});
    }
    common::Result<void> setDefaultModel(const ProviderId&, const ModelId&) override { return common::Result<void>::ok(); }
    common::Result<void> remove(const ModelId&) override { return common::Result<void>::ok(); }
};

void testARepositoryThatDoesNotKnowTheCommandRefusesItHonestly()
{
    MinimalModelRepository repository;
    require(codeOf(repository.setPriceDeclaration("m", ModelPriceDeclaration::ExplicitFree)) == "price_declaration.unsupported", "the default port answers unsupported");
    require(codeOf(repository.setPriceDeclaration("m", ModelPriceDeclaration::Unspecified)) == "price_declaration.unsupported", "...also for the removal");
}

// ---- the ledger marker and the analytics --------------------------------------------------------------------------------------

constexpr const char* kRunId = "run-declaration";

ModelExecution row(const char* id, const ModelId& modelId, std::uint64_t input, std::uint64_t output, std::uint64_t costMicros,
    bool costPriceKnown, ModelPriceDeclaration declaration = ModelPriceDeclaration::Unspecified, std::uint64_t lostTurns = 0)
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
    execution.priceDeclaration = declaration;
    execution.unrecordedUsageTurns = lostTurns;
    execution.createdAt = std::chrono::system_clock::now();
    return execution;
}

ExecutionAnalyticsSnapshot snapshotOf(const std::vector<ModelExecution>& rows, const std::vector<Model>& models,
    const std::vector<ModelId>& declaredFree = {})
{
    InMemoryModelExecutionRepository executions;
    InMemoryModelRepository catalog;
    for (const auto& model : models) must(catalog.insert(model), "insert the analytics model");
    // the live declaration is written through the only command, exactly as an owner would do today
    for (const auto& id : declaredFree) mustVoid(catalog.setPriceDeclaration(id, ModelPriceDeclaration::ExplicitFree), "declare free today");
    std::uint32_t position = 0;
    for (auto execution : rows) {
        execution.position = position++;
        must(executions.insertExecution(execution), "insert the analytics execution");
    }
    const ExecutionAnalyticsService service {executions, catalog};
    return must(service.sourceSnapshot(ModelExecutionSource::Run, kRunId), "the analytics snapshot");
}

void testADurableFreeRowIsNeverRevaluedAfterAPriceRise()
{
    // the model is priced $2/$10 TODAY; the row was priced free when it finished: tokens kept, the stored pair is the answer
    const auto snapshot = snapshotOf({row("e1", "model-1", 1'000, 500, 0, true, ModelPriceDeclaration::ExplicitFree)}, {pricedModel()});
    require(snapshot.totals.costMicros == 0 && snapshot.totals.unknownPriceExecutionCount == 0 && snapshot.totals.priceState() == ExecutionPriceState::Known,
        "a durable free row stays a known zero after a price rise");
    require(snapshot.totals.inputTokens == 1'000 && snapshot.totals.outputTokens == 500, "its tokens are kept");
    // the control: the SAME row WITHOUT the marker is a historical row and is revalued exactly as before (1,000*$2 + 500*$10 = 7,000)
    const auto legacy = snapshotOf({row("e1", "model-1", 1'000, 500, 0, true)}, {pricedModel()});
    require(legacy.totals.costMicros == 7'000 && legacy.totals.priceState() == ExecutionPriceState::Known, "an unmarked row keeps the old legacy rule");
}

void testTodaysFreeDeclarationIsNoEvidenceAboutAnOldRow()
{
    // a historical row (cost 0, "known" by default, positive tokens, no cache, no gap) whose model has all-zero rates and is declared FREE only
    // today: it must stay unknown, exactly as before the declaration existed - never a known zero
    const auto legacy = snapshotOf({row("e1", "model-1", 1'000, 500, 0, true)}, {flatZeroModel()}, {"model-1"});
    require(legacy.totals.costMicros == 0 && legacy.totals.unknownPriceExecutionCount == 1 && legacy.totals.priceState() == ExecutionPriceState::Unknown,
        "a legacy row on a model declared free today is not turned into a known zero");
    const auto undeclared = snapshotOf({row("e1", "model-1", 1'000, 500, 0, true)}, {flatZeroModel()});
    require(undeclared.totals.unknownPriceExecutionCount == 1 && undeclared.totals.priceState() == ExecutionPriceState::Unknown, "the control without the declaration is the same");
    // a stored unknown stays unknown and a positive amount stays as stored, whatever the model says today
    const auto storedUnknown = snapshotOf({row("e1", "model-1", 1'000, 500, 0, false)}, {zeroModel()}, {"model-1"});
    require(storedUnknown.totals.unknownPriceExecutionCount == 1 && storedUnknown.totals.costMicros == 0, "a stored unknown is not turned into a free row by today's declaration");
    const auto storedAmount = snapshotOf({row("e1", "model-1", 1'000, 500, 321, true)}, {zeroModel()}, {"model-1"});
    require(storedAmount.totals.costMicros == 321 && storedAmount.totals.priceState() == ExecutionPriceState::Known, "a stored positive amount is untouched");
}

void testAFreeRowWithAUsageGapKeepsTheGapAndNeverInventsTokens()
{
    const auto snapshot = snapshotOf({row("e1", "model-1", 1'000, 500, 0, true, ModelPriceDeclaration::ExplicitFree, 2)}, {pricedModel()});
    const auto& totals = snapshot.totals;
    require(totals.costMicros == 0 && totals.inputTokens == 1'000 && totals.outputTokens == 500, "the recorded tokens and the stored zero stay as they were");
    require(totals.unrecordedUsageExecutionCount == 1 && totals.unrecordedUsageTurns == 2, "the gap is counted once with its turns");
    require(totals.unknownPriceExecutionCount == 0 && totals.incompleteCostExecutionCount == 1 && totals.usageIncomplete(),
        "the gap is the ONLY reason of incompleteness: price counter unmoved, usage incomplete");
    // the accepted scope of design D2 (B2 unchanged): a roster of ONLY such rows reads as an unknown total, not as an exact zero
    require(totals.priceState() == ExecutionPriceState::Unknown, "D2-A: an all-free-with-gap aggregate stays conservatively incomplete");
}

void testMixedFreePricedUnknownAndGapRowsStayHonest()
{
    const auto snapshot = snapshotOf({row("free", "model-1", 1'000, 500, 0, true, ModelPriceDeclaration::ExplicitFree),
                                       row("priced", "model-2", 100, 50, 500, true),
                                       row("unknown", "model-3", 40, 10, 0, false),
                                       row("freegap", "model-1", 7, 3, 0, true, ModelPriceDeclaration::ExplicitFree, 4)},
        {pricedModel("model-1"), pricedModel("model-2"), zeroModel("model-3")});
    const auto& totals = snapshot.totals;
    require(totals.executionCount == 4 && totals.costMicros == 500, "the sum is the priced amount only");
    require(totals.inputTokens == 1'147 && totals.outputTokens == 563, "every recorded token is summed");
    require(totals.unknownPriceExecutionCount == 1, "only the genuinely unknown row is a price problem (free rows are not)");
    require(totals.unrecordedUsageExecutionCount == 1 && totals.unrecordedUsageTurns == 4, "the gap of the free row is counted");
    require(totals.incompleteCostExecutionCount == 2, "the union: the unknown row and the gap row");
    require(totals.priceState() == ExecutionPriceState::Partial && !totals.usageCountersSaturated, "partial, not saturated");
}

void testSaturationIsNotMaskedByFreeRows()
{
    // the durable maximum of one row is INT64_MAX (the ledger refuses more); the aggregate counter stops at UINT64_MAX, which three such rows pass
    const std::uint64_t durableMaximum = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    const std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max();
    const auto snapshot = snapshotOf({row("a", "model-1", 1, 1, 0, true, ModelPriceDeclaration::ExplicitFree, durableMaximum),
                                       row("b", "model-1", 1, 1, 0, true, ModelPriceDeclaration::ExplicitFree, durableMaximum),
                                       row("c", "model-1", 1, 1, 0, true, ModelPriceDeclaration::ExplicitFree, durableMaximum)},
        {pricedModel()});
    require(snapshot.totals.unrecordedUsageTurns == maximum && snapshot.totals.usageCountersSaturated && snapshot.totals.usageIncomplete(),
        "three free rows with a maximal gap saturate the counter and say so; nothing wraps");
    require(snapshot.totals.priceState() != ExecutionPriceState::Known, "a saturated aggregate is never shown as a known total");
}

void testTheLedgerKeepsTheMarkerAcrossFinishAndRepeat()
{
    InMemoryModelExecutionRepository repository;
    ModelExecutionService service {repository};
    CreateModelExecutionRequest create;
    create.source = ModelExecutionSource::Chat;
    create.sourceId = "chat-1";
    create.providerId = "provider-1";
    create.modelId = "model-1";
    create.role = "assistant";
    const auto created = must(service.createExecution(create), "create");
    require(created.priceDeclaration == ModelPriceDeclaration::Unspecified, "a new execution holds no declaration");
    must(service.startExecution(created.id), "start");
    FinishModelExecutionRequest finish;
    finish.status = ModelExecutionStatus::Completed;
    finish.inputTokens = 10;
    finish.outputTokens = 5;
    finish.costMicros = 0;
    finish.costPriceKnown = true;
    finish.priceDeclaration = ModelPriceDeclaration::ExplicitFree;
    const auto finished = must(service.finishExecution(created.id, finish), "finish");
    require(finished.priceDeclaration == ModelPriceDeclaration::ExplicitFree, "the finish stores the marker");
    const auto read = must(repository.findExecution(created.id), "read").value();
    require(read.priceDeclaration == ModelPriceDeclaration::ExplicitFree && read.inputTokens == 10, "it reads back");
    require(codeOf(service.finishExecution(created.id, finish)) == "model_execution.invalid_transition", "a finished row cannot be rewritten (the marker cannot be changed afterwards)");
    require(must(repository.findExecution(created.id), "read").value().priceDeclaration == ModelPriceDeclaration::ExplicitFree, "and is still marked");
}

// ---- the snapshot boundary: Comparison -----------------------------------------------------------------------------------------

class ScriptedComparisonClient final : public IProviderClient {
public:
    std::function<void()> duringSend;

    common::Result<ProviderChatResponse> send(const ProviderChatRequest&, std::stop_token) override
    {
        if (duringSend) duringSend();
        ProviderChatResponse response;
        response.content = "# Answer\n" + std::string(1'200, 'x');
        response.usage.inputTokens = 100;
        response.usage.outputTokens = 50;
        return common::Result<ProviderChatResponse>::ok(std::move(response));
    }
};

class MapClientFactory final : public IProviderClientFactory {
public:
    void add(ProviderId id, std::shared_ptr<IProviderClient> client) { clients_[std::move(id)] = std::move(client); }
    common::Result<std::shared_ptr<IProviderClient>> clientFor(const ProviderId& providerId, const std::string&) override
    {
        const auto found = clients_.find(providerId);
        if (found == clients_.end()) return common::Result<std::shared_ptr<IProviderClient>>::failure({"provider.missing", "no fake client"});
        return common::Result<std::shared_ptr<IProviderClient>>::ok(found->second);
    }

private:
    std::unordered_map<ProviderId, std::shared_ptr<IProviderClient>> clients_;
};

// Two candidates: A starts as `aDeclaration`, B is always an undeclared zero-rate model. During A's send the catalog is CHANGED by `change`.
struct ComparisonOutcome {
    ModelExecution a;
    ModelExecution b;
    ExecutionAnalyticsSnapshot analytics;
};

ComparisonOutcome runComparison(bool aStartsFree, const std::function<void(ProviderCatalogService&, const ModelId&)>& change)
{
    // The project root of the comparison. Declared BEFORE every service and the manager, so it outlives all of them; the shared helper
    // captures it exclusively and reports (never swallows) a failed removal.
    price_declaration_test::OwnedTempLeaf leaf(price_declaration_test::LeafOptions {"price-declaration-comparison-", {}, {}, nullptr, {}});
    const auto root = leaf.path();

    InMemoryProjectRepository projects;
    InMemoryProviderRepository providers;
    InMemoryModelRepository models {providers};
    InMemoryComparisonSessionRepository sessions;
    InMemoryModelExecutionRepository executions;
    ProjectService projectService {projects};
    ProviderCatalogService catalog {providers, models};
    ModelExecutionService executionService {executions};
    ComparisonService service {sessions, projects, catalog, executionService};

    const auto project = must(projectService.createProject({"Comparison", "context", root}), "project");
    const auto providerA = must(catalog.createProvider({"Provider A", "openai", "https://provider-a.invalid", true, std::nullopt}), "provider A");
    const auto providerB = must(catalog.createProvider({"Provider B", "anthropic", "https://provider-b.invalid", true, std::nullopt}), "provider B");
    const auto modelA = must(catalog.createModel({providerA, "model-a", "Model A", 100000, 4096, 0, 0, 0, 0, true}), "model A");
    const auto modelB = must(catalog.createModel({providerB, "model-b", "Model B", 100000, 4096, 0, 0, 0, 0, true}), "model B");
    if (aStartsFree) mustVoid(catalog.setModelPriceDeclaration(modelA, ModelPriceDeclaration::ExplicitFree), "declare A free");

    const auto clientA = std::make_shared<ScriptedComparisonClient>();
    clientA->duringSend = [&] { change(catalog, modelA); };
    MapClientFactory clients;
    clients.add(providerA, clientA);
    clients.add(providerB, std::make_shared<ScriptedComparisonClient>());

    const auto session = must(service.createSession({project.id, "Compare", "Same task", "context-hash",
        {{providerA, modelA, "candidate"}, {providerB, modelB, "candidate"}}}), "session");
    ComparisonExecutionManager manager(service, executionService, catalog, projects, clients, 2);
    mustVoid(manager.enqueue(session.id), "enqueue");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
        const auto found = must(service.findSession(session.id), "find session");
        if (found.has_value() && isTerminal(found->status)) break;
        require(std::chrono::steady_clock::now() < deadline, "the comparison did not finish");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    manager.shutdown();

    const auto results = must(service.listResults(session.id), "results");
    require(results.size() == 2, "two candidates");
    ComparisonOutcome outcome;
    outcome.a = results[0].modelId == modelA ? results[0] : results[1];
    outcome.b = results[0].modelId == modelA ? results[1] : results[0];
    const ExecutionAnalyticsService analytics {executions, models};
    outcome.analytics = must(analytics.sourceSnapshot(ModelExecutionSource::Comparison, session.id), "analytics");
    return outcome;
}

void testComparisonPricesFromTheSnapshotAndRecordsItsDeclaration()
{
    // free at the start; DURING the send the owner removes the declaration and enters a price: the running candidate still finishes free
    const auto freeThenPriced = runComparison(true, [](ProviderCatalogService& catalog, const ModelId& id) {
        mustVoid(catalog.setModelPriceDeclaration(id, ModelPriceDeclaration::Unspecified), "remove the declaration during the send");
        UpdateModelRequest edit;
        edit.id = id;
        edit.apiModelId = "model-a";
        edit.displayName = "Model A";
        edit.contextWindowTokens = 100000;
        edit.maxOutputTokens = 4096;
        edit.inputPriceMicrosPerMillionTokens = 5'000'000;
        edit.outputPriceMicrosPerMillionTokens = 5'000'000;
        mustVoid(catalog.updateModel(edit), "enter a price during the send");
    });
    require(freeThenPriced.a.status == ModelExecutionStatus::Completed && freeThenPriced.a.inputTokens == 100 && freeThenPriced.a.outputTokens == 50,
        "the free candidate completed with its tokens");
    require(freeThenPriced.a.costMicros == 0 && freeThenPriced.a.costPriceKnown && freeThenPriced.a.priceDeclaration == ModelPriceDeclaration::ExplicitFree,
        "a change made after the start does not reprice a running candidate: known zero, marked free (the copy resolved before the send)");
    require(freeThenPriced.b.costMicros == 0 && !freeThenPriced.b.costPriceKnown && freeThenPriced.b.priceDeclaration == ModelPriceDeclaration::Unspecified,
        "the undeclared zero-rate control stays an unknown unmarked row");
    require(freeThenPriced.analytics.totals.costMicros == 0 && freeThenPriced.analytics.totals.unknownPriceExecutionCount == 1,
        "history after the price rise: the free row stays free (the catalog now holds $5/$5), only the control is unknown");

    // the other direction: undeclared at the start; during the send the owner declares it free. The row must NOT become free.
    const auto unknownThenFree = runComparison(false, [](ProviderCatalogService& catalog, const ModelId& id) {
        mustVoid(catalog.setModelPriceDeclaration(id, ModelPriceDeclaration::ExplicitFree), "declare free during the send");
    });
    require(unknownThenFree.a.costMicros == 0 && !unknownThenFree.a.costPriceKnown && unknownThenFree.a.priceDeclaration == ModelPriceDeclaration::Unspecified,
        "a declaration made after the start does not turn the running candidate into a free one");
    require(unknownThenFree.analytics.totals.unknownPriceExecutionCount == 2 && unknownThenFree.analytics.totals.costMicros == 0,
        "history: today's declaration does not turn the old unknown candidate into a known zero");
}

// ---- Follow-up keeps refusing a free model (design D3) -------------------------------------------------------------------------

ProjectContextItem contextItem(std::string text, std::string kind, std::string id, bool mandatory, std::string digest = {})
{
    ProjectContextItem value;
    value.text = std::move(text);
    value.source.kind = std::move(kind);
    value.source.id = std::move(id);
    value.source.digest = std::move(digest);
    value.mandatory = mandatory;
    return value;
}

FollowUpComposerContext followUpContext()
{
    const std::string workspace(64, 'a');
    ProjectContextAssemblyInput input;
    input.projectId = "project-1";
    input.selectedRunId = "run-1";
    input.workspaceFingerprint = workspace;
    input.sections = {
        {ProjectContextCategory::ProjectMetadata, {contextItem("Project: Demo", "project", "project-1", true)}},
        {ProjectContextCategory::SelectedLineage, {contextItem("selected run run-1", "run", "run-1", true)}},
        {ProjectContextCategory::WorkLedger, {contextItem("resolved no change", "ledger_entry", "run-1", false)}},
        {ProjectContextCategory::WorkspaceCatalog,
            {contextItem("workspace identity", "workspace", "current", true, workspace), contextItem("src/a.cpp", "workspace_file", "src/a.cpp", false)}}};
    const auto snapshot = assembleProjectContextSnapshot(input);
    require(snapshot.success(), "the snapshot fixture must assemble");

    ManifestWorkLedgerEntry ledger;
    ledger.runId = "run-1";
    ledger.projectId = "project-1";
    ledger.terminalStatus = RunStatus::Completed;
    ledger.disposition = ManifestWorkLedgerDisposition::NoChangesNeeded;
    ledger.baselineFingerprint = std::string(64, 'a');
    OutcomeBriefFacts facts;
    facts.runId = "run-1";
    facts.projectId = "project-1";
    facts.workflowId = kExecutionManifestWorkflowId;
    facts.terminalStatus = RunStatus::Completed;
    facts.ledgerEntry = ledger;
    const auto brief = deriveOutcomeBrief(facts);
    require(brief.success(), "the brief fixture must derive");

    FollowUpComposerContextRequest request;
    request.sourceRunId = "run-1";
    request.kind = FollowUpPlanKind::NextRun;
    request.splitHint = FollowUpSplitHint::Auto;
    request.maxDrafts = 2;
    request.goal = "Plan the next focused implementation step.";
    request.snapshot = snapshot.value();
    request.brief = brief.value();
    const auto assembled = assembleFollowUpComposerContext(request);
    require(assembled.success(), "the follow-up context fixture must assemble");
    return assembled.value();
}

void testFollowUpStillRefusesAFreeModelAsPriceUnknown()
{
    const auto context = followUpContext();
    Provider provider;
    provider.id = "provider-1";
    provider.kind = "openai";
    provider.baseUrl = "https://api.example.test/v1";
    provider.credentialReference = std::string("credential-a");

    Model priced;
    priced.id = "model-1";
    priced.providerId = "provider-1";
    priced.apiModelId = "model-api";
    priced.contextWindowTokens = 200'000;
    priced.maxOutputTokens = 64'000;
    priced.inputPriceMicrosPerMillionTokens = 3'000'000;
    priced.outputPriceMicrosPerMillionTokens = 15'000'000;
    require(quoteFollowUpComposerRequest(context, provider, priced, std::nullopt).success(), "the control: a priced model quotes");

    Model free = priced;
    free.inputPriceMicrosPerMillionTokens = 0;
    free.outputPriceMicrosPerMillionTokens = 0;
    free.priceDeclaration = ModelPriceDeclaration::ExplicitFree;
    const auto refused = quoteFollowUpComposerRequest(context, provider, free, std::nullopt);
    require(!refused.success() && refused.error()->code == "follow_up.price_unknown", "a declared-free model is still refused by the Follow-up quote: " + codeOf(refused));
    free.priceDeclaration = ModelPriceDeclaration::Unspecified;
    const auto refusedUndeclared = quoteFollowUpComposerRequest(context, provider, free, std::nullopt);
    require(!refusedUndeclared.success() && refusedUndeclared.error()->code == "follow_up.price_unknown", "...exactly like an undeclared zero-rate model");
}

// ---- the shared temporary-leaf helper itself (R2), checked ONCE here -------------------------------------------------------------------
//
// Every control works inside a controlled area that is itself a real leaf of the helper (so whatever an injected failure leaves behind is
// removed by the real cleanup of that area, never by hand and never outside it). The faults the controls EXPECT go to a LOCAL sink, so the
// process-wide sink stays at zero unless something unexpected happens. No real ACL, junction or CRT failure is provoked.

std::string slurp(const std::filesystem::path& file)
{
    std::ifstream stream(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

void testTheTempLeafHelperOwnsOnlyWhatItCreatedAndReportsEveryFault()
{
    namespace t = price_declaration_test;
    namespace fs = std::filesystem;
    t::OwnedTempLeaf area(t::LeafOptions {"pd-helper-area-", {}, {}, nullptr, {}});
    require(area.owns() && fs::is_directory(area.path()), "the controlled area exists");
    const auto optionsWith = [&](t::FaultSink& sink, t::LeafHooks hooks, std::vector<std::string> subdirectories = {}) {
        return t::LeafOptions {"pd-helper-leaf-", area.path(), std::move(subdirectories), &sink, std::move(hooks)};
    };

    // (1) an occupied candidate is never taken over or changed: the helper moves on to the next name, and it never removes the occupied one
    const fs::path occupied = area.path() / "pd-helper-leaf-occupied";
    require(fs::create_directory(occupied), "plant the occupied candidate");
    {
        std::ofstream sentinel(occupied / "sentinel.txt", std::ios::binary);
        sentinel << "keep me";
    }
    {
        t::FaultSink local;
        t::LeafHooks hooks;
        hooks.candidateName = [](unsigned attempt) { return std::string(attempt == 0 ? "pd-helper-leaf-occupied" : "pd-helper-leaf-free"); };
        fs::path freePath;
        {
            t::OwnedTempLeaf leaf(optionsWith(local, hooks, {"state"}));
            freePath = leaf.path();
            require(freePath.filename() == "pd-helper-leaf-free" && fs::is_directory(freePath / "state"), "the second candidate was captured, with its sub-directory");
            require(slurp(occupied / "sentinel.txt") == "keep me", "the occupied candidate was not changed while the leaf lives");
        }
        require(!fs::exists(freePath), "the helper removed its own leaf");
        require(fs::is_directory(occupied) && slurp(occupied / "sentinel.txt") == "keep me", "...and never the occupied one");
        require(local.count() == 0, "a normal run reports no fault");

        // only occupied names: refused, nothing touched, and nothing to clean up
        t::LeafHooks stuck;
        stuck.candidateName = [](unsigned) { return std::string("pd-helper-leaf-occupied"); };
        bool refused = false;
        try {
            t::OwnedTempLeaf never(optionsWith(local, stuck));
        } catch (const std::runtime_error&) {
            refused = true;
        }
        require(refused, "a leaf that cannot be captured exclusively is refused");
        require(slurp(occupied / "sentinel.txt") == "keep me" && local.count() == 0, "the occupied candidate is untouched and nothing was removed or reported");
    }

    // (2) an exceptional exit releases the own leaf; the exception is the caller's
    {
        t::FaultSink local;
        fs::path made;
        bool caught = false;
        try {
            t::OwnedTempLeaf leaf(optionsWith(local, {}));
            made = leaf.path();
            throw std::runtime_error("the test body failed");
        } catch (const std::runtime_error& error) {
            caught = std::string(error.what()) == "the test body failed";
        }
        require(caught && !made.empty() && !fs::exists(made) && local.count() == 0, "an exception through the scope frees the leaf without a fault");
    }

    // (3) setup that throws AFTER the capture frees only that leaf and keeps the original exception
    {
        t::FaultSink local;
        t::LeafHooks hooks;
        hooks.candidateName = [](unsigned) { return std::string("pd-helper-leaf-ctor-failure"); };
        hooks.afterCapture = [] { throw std::runtime_error("injected setup failure"); };
        std::string what;
        try {
            t::OwnedTempLeaf leaf(optionsWith(local, hooks));
        } catch (const std::runtime_error& error) {
            what = error.what();
        }
        require(what == "injected setup failure", "the original exception is the one that propagates");
        require(!fs::exists(area.path() / "pd-helper-leaf-ctor-failure") && local.count() == 0, "the captured leaf was freed and nothing was reported");
        // the same when a requested sub-directory cannot be made (a file already stands in its place is impossible in a fresh leaf, so a bad name)
        t::LeafHooks plain;
        plain.candidateName = [](unsigned) { return std::string("pd-helper-leaf-bad-child"); };
        bool thrown = false;
        try {
            t::OwnedTempLeaf leaf(optionsWith(local, plain, {"a/b/c"}));   // a nested child is not a direct child: create_directory fails
        } catch (const std::runtime_error&) {
            thrown = true;
        }
        require(thrown && !fs::exists(area.path() / "pd-helper-leaf-bad-child") && local.count() == 0, "a failed sub-directory frees the leaf too");
    }

    // (4) an injected remove_all failure: ONE fault, the leaf is still there (nothing pretends it was removed), and a repeated release or the
    //     destructor add nothing
    {
        t::FaultSink local;
        t::LeafHooks hooks;
        hooks.candidateName = [](unsigned) { return std::string("pd-helper-leaf-remove-fault"); };
        hooks.removeFault = [](const fs::path&) { return std::make_error_code(std::errc::permission_denied); };
        {
            t::OwnedTempLeaf leaf(optionsWith(local, hooks));
            leaf.release();
            require(local.count() == 1, "the injected remove failure is exactly one fault");
            leaf.release();
            leaf.release();
            require(local.count() == 1, "a repeated release adds no fault");
        }
        require(local.count() == 1, "the destructor adds no fault either");
        require(fs::is_directory(area.path() / "pd-helper-leaf-remove-fault"), "the leaf that could not be removed is still on disk (cleaned later by the area)");
    }

    // (5) an injected exists failure, SEPARATE from remove: the leaf is really removed, and it is ONE fault
    {
        t::FaultSink local;
        t::LeafHooks hooks;
        hooks.candidateName = [](unsigned) { return std::string("pd-helper-leaf-exists-fault"); };
        hooks.existsFault = [](const fs::path&) { return std::make_error_code(std::errc::io_error); };
        {
            t::OwnedTempLeaf leaf(optionsWith(local, hooks));
        }
        require(local.count() == 1, "the injected exists failure is exactly one fault");
        require(!fs::exists(area.path() / "pd-helper-leaf-exists-fault"), "the remove itself worked");
        require(local.messages().size() == 1 && local.messages()[0].find("could not check") != std::string::npos, "and it is reported as an exists failure, not a remove failure");
    }

    // (6) the guard refuses an empty, relative, parent-equal, foreign, wrongly prefixed or too-short path (pure; nothing is removed here)
    {
        std::string why;
        const fs::path parent = area.path();
        const std::string prefix = "pd-guard-";
        require(t::OwnedTempLeaf::mayRemove(parent / "pd-guard-1", parent, prefix, why), "control: a direct child with the prefix is allowed");
        require(!t::OwnedTempLeaf::mayRemove({}, parent, prefix, why), "an empty path is refused");
        require(!t::OwnedTempLeaf::mayRemove("pd-guard-1", parent, prefix, why), "a relative path is refused");
        require(!t::OwnedTempLeaf::mayRemove(parent, parent, prefix, why), "the parent itself is refused");
        require(!t::OwnedTempLeaf::mayRemove(parent.parent_path(), parent, prefix, why), "the parent's parent is refused");
        require(!t::OwnedTempLeaf::mayRemove(parent.parent_path() / "pd-guard-1", parent, prefix, why), "a sibling of the parent (a foreign path) is refused");
        require(!t::OwnedTempLeaf::mayRemove(parent / "other-1", parent, prefix, why), "a wrong prefix is refused");
        require(!t::OwnedTempLeaf::mayRemove(parent / "pd-guard-", parent, prefix, why), "a name that is only the prefix is refused");
        require(!t::OwnedTempLeaf::mayRemove(parent / "x" / "pd-guard-1", parent, prefix, why), "a grandchild is refused");
        require(!t::OwnedTempLeaf::mayRemove(parent / "..", parent, prefix, why), "a dot-dot component is refused");
        require(!t::OwnedTempLeaf::mayRemove(parent / "pd-guard-1", parent, "", why), "an empty prefix is refused");
    }
    require(t::defaultFaults().count() == 0, "the controls left the process-wide sink at zero");
}

struct TestCase {
    const char* name;
    void (*run)();
};

} // namespace

int main()
{
    const TestCase tests[] = {
        {"tokens are strict", testTheTokensAreStrict},
        {"each of the ten rates alone blocks free; the threshold is not a rate", testEachOfTheTenRatesAloneBlocksFreeAndThresholdIsNotARate},
        {"without the declaration nothing changes", testWithoutTheDeclarationNothingChanges},
        {"a free model prices every valid usage at exactly zero", testAFreeModelPricesEveryValidUsageAtExactlyZero},
        {"a free model never repairs a malformed usage", testAFreeModelNeverRepairsAMalformedUsage},
        {"a declaration that contradicts the rates is never honoured", testADeclarationThatContradictsTheRatesIsNeverHonoured},
        {"a new model is unspecified and only the command declares it", testANewModelIsUnspecifiedAndOnlyTheCommandDeclaresIt},
        {"an old editor neither sets nor wipes the declaration; admission untouched", testAnOldEditorNeitherSetsNorWipesTheDeclarationAndAdmissionIsUntouched},
        {"each of the ten rates alone refuses the service and the port command", testEachOfTheTenRatesAloneRefusesTheServiceAndThePortCommand},
        {"an unknown declaration is refused by name before any write", testAnUnknownDeclarationIsRefusedByNameBeforeAnyWrite},
        {"an unknown declaration on a model gives no known amount", testAnUnknownDeclarationOnAModelGivesNoKnownAmount},
        {"an unknown finish marker leaves the in-memory row untouched", testAnUnknownFinishMarkerLeavesTheInMemoryRowUntouched},
        {"the interleavings are deterministically refused", testTheInterleavingsAreDeterministicallyRefused},
        {"a repository without the command refuses it honestly", testARepositoryThatDoesNotKnowTheCommandRefusesItHonestly},
        {"a durable free row is never revalued after a price rise", testADurableFreeRowIsNeverRevaluedAfterAPriceRise},
        {"today's free declaration is no evidence about an old row", testTodaysFreeDeclarationIsNoEvidenceAboutAnOldRow},
        {"a free row with a usage gap keeps the gap", testAFreeRowWithAUsageGapKeepsTheGapAndNeverInventsTokens},
        {"mixed free/priced/unknown/gap rows stay honest", testMixedFreePricedUnknownAndGapRowsStayHonest},
        {"saturation is not masked by free rows", testSaturationIsNotMaskedByFreeRows},
        {"the ledger keeps the marker across finish and repeat", testTheLedgerKeepsTheMarkerAcrossFinishAndRepeat},
        {"comparison prices from the snapshot and records its declaration", testComparisonPricesFromTheSnapshotAndRecordsItsDeclaration},
        {"follow-up still refuses a free model as price unknown", testFollowUpStillRefusesAFreeModelAsPriceUnknown},
        {"the temp-leaf helper owns only what it created and reports every fault", testTheTempLeafHelperOwnsOnlyWhatItCreatedAndReportsEveryFault},
    };
    int failures = 0;
    for (const auto& test : tests) {
        try {
            test.run();
            std::cout << "[price-declaration] ok: " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[price-declaration] FAILED: " << test.name << ": " << error.what() << '\n';
        }
    }
    // A cleanup fault of the shared helper (already on stderr) fails the executable, whatever the tests said.
    if (price_declaration_test::defaultFaults().count() != 0) {
        std::cerr << "[price-declaration] " << price_declaration_test::defaultFaults().count() << " temporary leaf fault(s)\n";
        return 3;
    }
    if (failures != 0) {
        std::cerr << "[price-declaration] " << failures << " test(s) failed\n";
        return 1;
    }
    std::cout << "[price-declaration] " << (sizeof(tests) / sizeof(tests[0])) << " tests passed\n";
    return 0;
}
