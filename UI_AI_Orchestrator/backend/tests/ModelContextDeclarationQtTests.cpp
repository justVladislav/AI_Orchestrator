// L5-1 (design section 153.3): the configured context settings of a model at the Qt boundary.
//   Q1  the pure projection: the priority of the four states over the catalog numbers, exact 64-bit numbers in the texts, a zero is never a default,
//       cloud / unknown kinds and a missing provider, the fixed texts, nothing of an address, a model id or a permission in any text or field
//   Q2  the REAL RunController maps over a private catalog: one entry per model id (identical labels), the old keys and the admission fields are
//       unchanged, a changed setting is re-read, a failed reload marks only the applicable choices unavailable and a later reload restores them,
//       nothing is written (no Run, no permission write, no model write by the controller), no HTTP
// Everything runs on in-memory repositories (a private counting double under the REAL ProviderCatalogService) and a private BackendRuntime on its own
// temporary database. Every check throws, so the group stays active under NDEBUG and its result fails the whole executable.

#include "../../test_support/OwnedTempDirectory.hpp"
#include "../../test_support/QtTestSupport.hpp"

#include <ai/application/catalog/AgentToolAdmission.hpp>
#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/backend/BackendRuntime.hpp>
#include <ai/ui/ModelAgentAdmissionProjection.hpp>
#include <ai/ui/ModelContextDeclarationProjection.hpp>
#include <ai/ui/RunController.hpp>

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace app = ai::application;
namespace ctx = ai::ui::model_context_declaration;
namespace adm = ai::ui::model_agent_admission;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

template<typename T>
T must(ai::common::Result<T> result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error(what + ": " + result.error()->code);
    return std::move(result.value());
}

void mustVoid(const ai::common::Result<void>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error(what + ": " + result.error()->code);
}

const std::chrono::system_clock::time_point kT0 {std::chrono::milliseconds(1000)};
constexpr const char* kLocalUrl = "http://127.0.0.1:18080/v1";
constexpr std::uint64_t kMax = ~std::uint64_t {0};

app::Provider provider(const char* kind, const char* baseUrl = kLocalUrl)
{
    app::Provider value;
    value.id = "prov-1";
    value.name = "Provider";
    value.kind = kind;
    value.baseUrl = baseUrl;
    value.enabled = true;
    value.createdAt = kT0;
    value.updatedAt = kT0;
    return value;
}

app::Model model(std::uint64_t window, std::uint64_t output)
{
    app::Model value;
    value.id = "model-secret-id-7";
    value.providerId = "prov-1";
    value.apiModelId = "qwen3:8b-secret-api-id";
    value.displayName = "Qwen 3";
    value.contextWindowTokens = window;
    value.maxOutputTokens = output;
    value.enabled = true;
    value.createdAt = kT0;
    value.updatedAt = kT0;
    return value;
}

// ---- Q1: the pure projection --------------------------------------------------------------------------------------------------------------
void requireState(const app::Provider& stored, std::uint64_t window, std::uint64_t output, const char* state, const QString& message, const char* what)
{
    const ctx::Projection p = ctx::project(&stored, model(window, output));
    const std::string label = std::string("Q1 ") + what + ": ";
    require(p.state == QString::fromLatin1(state), label + "state is '" + p.state.toStdString() + "', expected " + state);
    require(p.applicable && p.available, label + "applicable and available");
    require(p.message == message, label + "message is '" + p.message.toStdString() + "'");
    // nothing of the address, the identifier of the model or its api identifier in the text
    for (const char* secret : {"127.0.0.1", "18080", "model-secret-id-7", "qwen3", "secret", "app_validated"}) {
        require(!p.message.contains(QString::fromLatin1(secret)), label + "the text contains " + secret);
    }
}

void testTheProjectionStatesTheFourPrioritiesWithExactNumbers()
{
    for (const char* kind : {"local", "openai_compatible"}) {
        const app::Provider stored = provider(kind);
        const std::string what = kind;
        // window 0 wins, also when both are 0 or only the output is set
        requireState(stored, 0, 0, "window_not_declared", ctx::textWindowNotDeclared(), (what + " both 0").c_str());
        requireState(stored, 0, 4096, "window_not_declared", ctx::textWindowNotDeclared(), (what + " window 0, output set").c_str());
        requireState(stored, 0, kMax, "window_not_declared", ctx::textWindowNotDeclared(), (what + " window 0, output max").c_str());
        // then output 0
        requireState(stored, 32768, 0, "output_not_declared", ctx::textOutputNotDeclared(), (what + " output 0").c_str());
        // then output > window
        requireState(stored, 4096, 8192, "output_exceeds_window", ctx::textOutputExceedsWindow(4096, 8192), (what + " output > window").c_str());
        // equality is declared (not a promise of room for the input); the ordinary pair is declared
        requireState(stored, 4096, 4096, "declared", ctx::textDeclared(4096, 4096), (what + " equal").c_str());
        requireState(stored, 32768, 4096, "declared", ctx::textDeclared(32768, 4096), (what + " ordinary").c_str());
        // one more than the window is already a warning, one less is declared
        requireState(stored, 32768, 32769, "output_exceeds_window", ctx::textOutputExceedsWindow(32768, 32769), (what + " window+1").c_str());
        requireState(stored, 32768, 32767, "declared", ctx::textDeclared(32768, 32767), (what + " window-1").c_str());
    }

    const app::Provider local = provider("local");
    // literal texts (nothing is built from the same helper that is under test)
    require(ctx::project(&local, model(32768, 4096)).message == QStringLiteral("Context: 32768 tokens; max output: 4096 tokens (configured, not measured)."),
        "Q1 literal declared text");
    require(ctx::project(&local, model(0, 4096)).message
                == QStringLiteral("Context window is not set. Configure it in Providers; the server limit has not been measured."),
        "Q1 literal window text");
    require(ctx::project(&local, model(8192, 0)).message
                == QStringLiteral("Max output is not set. Configure it in Providers; the server limit has not been measured."),
        "Q1 literal output text");
    require(ctx::project(&local, model(4096, 8192)).message
                == QStringLiteral("Configured max output (8192) exceeds context window (4096). Check these values in Providers."),
        "Q1 literal exceeds text (output first, window second)");
    require(ctx::textUnavailable() == QStringLiteral("Context settings are unavailable; reload before continuing."), "Q1 literal unavailable text");

    // exact 64-bit numbers: no rounding through a double, no narrowing
    require(ctx::project(&local, model(kMax, kMax)).state == "declared"
                && ctx::project(&local, model(kMax, kMax)).message
                    == QStringLiteral("Context: 18446744073709551615 tokens; max output: 18446744073709551615 tokens (configured, not measured)."),
        "Q1 UINT64_MAX is exact");
    const std::uint64_t odd = (std::uint64_t {1} << 53) + 1;
    require(ctx::project(&local, model(odd, odd - 1)).state == "declared"
                && ctx::project(&local, model(odd, odd - 1)).message
                    == QStringLiteral("Context: 9007199254740993 tokens; max output: 9007199254740992 tokens (configured, not measured)."),
        "Q1 2^53+1 is not rounded");
    // 2^53 and 2^53+1 are the same double but different integers: the comparison is made on the integers
    require(ctx::project(&local, model(odd - 1, odd)).state == "output_exceeds_window"
                && ctx::project(&local, model(odd - 1, odd)).message
                    == QStringLiteral("Configured max output (9007199254740993) exceeds context window (9007199254740992). Check these values in Providers."),
        "Q1 a one-token excess near 2^53 is seen");
    require(ctx::project(&local, model(kMax - 1, kMax)).state == "output_exceeds_window", "Q1 UINT64_MAX-1 / UINT64_MAX");

    // cloud and unknown kinds state nothing and are never "declared"
    for (const char* kind : {"openai", "anthropic", "weird", "", "LOCAL", "local "}) {
        const app::Provider other = provider(kind);
        const ctx::Projection p = ctx::project(&other, model(32768, 4096));
        require(!p.applicable && p.available && p.state == "not_applicable" && p.message.isEmpty(), std::string("Q1 not applicable: '") + kind + "'");
        const ctx::Projection zero = ctx::project(&other, model(0, 0));
        require(!zero.applicable && zero.state == "not_applicable" && zero.message.isEmpty(), std::string("Q1 not applicable even with zeros: '") + kind + "'");
    }
    // a missing provider context is "unavailable", never "declared"
    const ctx::Projection missing = ctx::project(nullptr, model(32768, 4096));
    require(missing.state == "unavailable" && !missing.available && missing.applicable && missing.message == ctx::textUnavailable(), "Q1 a missing provider");
    const ctx::Projection plain = ctx::unavailable();
    require(plain.state == "unavailable" && !plain.available && plain.applicable, "Q1 unavailable()");

    // the settings never change the other judgement: a granted permission does not appear in the text or the fields
    app::Model granted = model(32768, 4096);
    granted.agentToolAdmission = app::buildAgentToolAdmissionToken(local, granted).success()
        ? app::buildAgentToolAdmissionToken(local, granted).value()
        : std::string();
    require(!granted.agentToolAdmission.empty(), "Q1 fixture: a token exists");
    QVariantMap fields;
    ctx::appendTo(fields, ctx::project(&local, granted));
    require(fields.size() == 4, "Q1 exactly four fields");
    for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) {
        require(it.key().startsWith(QStringLiteral("modelContextDeclaration")), "Q1 the field prefix: " + it.key().toStdString());
        require(!it.value().toString().contains(QString::fromStdString(granted.agentToolAdmission)), "Q1 no token in " + it.key().toStdString());
        require(!it.value().toString().contains(QStringLiteral("app_validated")), "Q1 no permission value in " + it.key().toStdString());
    }

    // markUnavailable: an applicable choice becomes unavailable, a not-applicable one and a map without the fields stay as they are
    QVariantMap applicable;
    ctx::appendTo(applicable, ctx::project(&local, model(32768, 4096)));
    ctx::markUnavailable(applicable);
    require(applicable.value("modelContextDeclarationState") == "unavailable" && applicable.value("modelContextDeclarationAvailable") == false
                && applicable.value("modelContextDeclarationApplicable") == true
                && applicable.value("modelContextDeclarationMessage").toString() == ctx::textUnavailable(),
        "Q1 markUnavailable of an applicable choice");
    QVariantMap cloud;
    const app::Provider cloudProvider = provider("openai");
    ctx::appendTo(cloud, ctx::project(&cloudProvider, model(32768, 4096)));
    const QVariantMap cloudBefore = cloud;
    ctx::markUnavailable(cloud);
    require(cloud == cloudBefore, "Q1 markUnavailable leaves a not-applicable choice");
    QVariantMap bare;
    bare.insert(QStringLiteral("label"), QStringLiteral("x"));
    const QVariantMap bareBefore = bare;
    ctx::markUnavailable(bare);
    require(bare == bareBefore, "Q1 markUnavailable leaves a map without the fields");
}

// ---- Q2: the real RunController ---------------------------------------------------------------------------------------------------------
class CountingModels final : public app::IModelRepository {
public:
    explicit CountingModels(const app::IProviderRepository& providers)
        : inner(providers)
    {
    }
    app::InMemoryModelRepository inner;
    int updates {0};
    int grants {0};
    int revokes {0};
    std::optional<ai::common::Error> listFailure;

    ai::common::Result<app::Model> insert(app::Model value) override { return inner.insert(std::move(value)); }
    ai::common::Result<app::Model> update(app::Model value) override
    {
        ++updates;
        return inner.update(std::move(value));
    }
    [[nodiscard]] ai::common::Result<std::optional<app::Model>> findById(const app::ModelId& id) const override { return inner.findById(id); }
    [[nodiscard]] ai::common::Result<std::vector<app::Model>> listAll(const std::optional<app::ProviderId>& providerId = std::nullopt) const override
    {
        if (listFailure) return ai::common::Result<std::vector<app::Model>>::failure(*listFailure);
        return inner.listAll(providerId);
    }
    ai::common::Result<void> setDefaultModel(const app::ProviderId& providerId, const app::ModelId& modelId) override
    {
        return inner.setDefaultModel(providerId, modelId);
    }
    ai::common::Result<void> remove(const app::ModelId& id) override { return inner.remove(id); }
    ai::common::Result<void> grantAgentToolAdmission(const app::AgentToolAdmissionGrant& grant) override
    {
        ++grants;
        return inner.grantAgentToolAdmission(grant);
    }
    ai::common::Result<void> revokeAgentToolAdmission(const app::ModelId& id) override
    {
        ++revokes;
        return inner.revokeAgentToolAdmission(id);
    }
};

struct Catalog {
    app::InMemoryProviderRepository providers;
    CountingModels models {providers};
    app::ProviderCatalogService service {providers, models};

    std::string addModel(const std::string& providerId, const char* apiModelId, const char* displayName, std::uint64_t window, std::uint64_t output)
    {
        app::CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = apiModelId;
        request.displayName = displayName;
        request.contextWindowTokens = window;
        request.maxOutputTokens = output;
        return must(service.createModel(request), "create a model");
    }
    void setSettings(const std::string& modelId, std::uint64_t window, std::uint64_t output)
    {
        const auto stored = must(service.findModel(modelId), "find the model");
        require(stored.has_value(), "the model exists");
        app::UpdateModelRequest request;
        request.id = modelId;
        request.apiModelId = stored->apiModelId;
        request.displayName = stored->displayName;
        request.contextWindowTokens = window;
        request.maxOutputTokens = output;
        mustVoid(service.updateModel(request), "update the settings");
    }
};

struct TempWorkspace {
    ai::ui::test_support::OwnedTempDirectory directory {"aio-context-"};
    fs::path databasePath = directory.file("state/orchestrator.sqlite");
};

void testTheRunControllerChoicesCarryTheContextStatePerModelAndFollowTheCatalog()
{
    TempWorkspace workspace;
    ai::backend::BackendRuntime runtime({workspace.databasePath});
    require(runtime.storageAvailable(), "Q2: a private runtime on its own database");
    Catalog catalog;
    const std::string localId = must(catalog.service.createProvider({"Local", "local", kLocalUrl, true, std::nullopt}), "local provider");
    const std::string compatId = must(catalog.service.createProvider({"Compat", "openai_compatible", "http://localhost:18081/v1", true, std::nullopt}), "compat provider");
    const std::string cloudId = must(catalog.service.createProvider({"Cloud", "openai", "https://api.openai.com", true, std::nullopt}), "cloud provider");
    // two local models with ONE display name: only the id tells them apart
    const std::string ordinary = catalog.addModel(localId, "m-ordinary", "Same", 32768, 4096);
    const std::string zeroWindow = catalog.addModel(localId, "m-zero", "Same", 0, 4096);
    const std::string exceeding = catalog.addModel(compatId, "m-exceeds", "Other", 4096, 8192);
    const std::string zeroOutput = catalog.addModel(compatId, "m-no-output", "Third", 8192, 0);
    const std::string cloud = catalog.addModel(cloudId, "gpt-x", "Cloud", 0, 0);
    mustVoid(catalog.service.setModelAgentToolAdmission(ordinary, true), "grant the ordinary model");

    RunController runs(runtime.orchestrationService(), runtime.artifactService(), catalog.service, runtime.manifestVerificationManualHandoffReadModelService(), true);
    require(ai::ui::test_support::waitForCondition("choices loaded", [&] { return !runs.agentChoicesLoading(); }, 15s), "Q2: the choices load");

    const auto choiceOf = [&](const std::string& id) {
        for (const QVariant& entry : runs.agentChoices()) {
            if (entry.toMap().value("modelId").toString().toStdString() == id) return entry.toMap();
        }
        throw std::runtime_error("Q2: the choice is missing: " + id);
    };
    const auto stateOf = [&](const std::string& id) { return choiceOf(id).value("modelContextDeclarationState").toString(); };
    require(runs.agentChoices().size() == 5, "Q2: five choices, nothing hidden");

    // each choice carries ITS model's state (the labels of two of them are identical)
    require(choiceOf(ordinary).value("label") == choiceOf(zeroWindow).value("label"), "Q2: the two local choices have the SAME label");
    require(stateOf(ordinary) == "declared" && stateOf(zeroWindow) == "window_not_declared" && stateOf(exceeding) == "output_exceeds_window"
                && stateOf(zeroOutput) == "output_not_declared" && stateOf(cloud) == "not_applicable",
        "Q2: the state of every model by its id");
    require(choiceOf(ordinary).value("modelContextDeclarationMessage").toString() == ctx::textDeclared(32768, 4096)
                && choiceOf(zeroWindow).value("modelContextDeclarationMessage").toString() == ctx::textWindowNotDeclared()
                && choiceOf(exceeding).value("modelContextDeclarationMessage").toString() == ctx::textOutputExceedsWindow(4096, 8192)
                && choiceOf(zeroOutput).value("modelContextDeclarationMessage").toString() == ctx::textOutputNotDeclared()
                && choiceOf(cloud).value("modelContextDeclarationMessage").toString().isEmpty(),
        "Q2: the text of every model");
    for (const std::string& id : {ordinary, zeroWindow, exceeding, zeroOutput, cloud}) {
        const QVariantMap choice = choiceOf(id);
        const bool applicable = id != cloud;
        require(choice.value("modelContextDeclarationApplicable").toBool() == applicable && choice.value("modelContextDeclarationAvailable").toBool(),
            "Q2: the applicable and available flags of " + id);
    }

    // the old keys and the admission fields are exactly what the admission projection says (the new fields did not move them)
    const auto providers = must(catalog.service.listProviders(), "list providers");
    const auto stored = must(catalog.service.listModels(), "list models");
    for (const auto& value : stored) {
        const QVariantMap expected = adm::toMap(adm::project(providers, value));
        const QVariantMap actual = choiceOf(value.id);
        require(actual.value("agentToolAdmissionState") == expected.value("state") && actual.value("agentToolAdmissionAllowed") == expected.value("allowed")
                    && actual.value("agentToolAdmissionCanGrant") == expected.value("canGrant") && actual.value("agentToolAdmissionMessage") == expected.value("message"),
            "Q2: the admission fields are those of the admission projection");
        require(actual.contains("providerId") && actual.contains("providerName") && actual.contains("modelId") && actual.contains("modelName")
                    && actual.contains("label") && actual.contains("agentAdmissionAvailable"),
            "Q2: the old keys are still there");
    }
    require(choiceOf(ordinary).value("agentToolAdmissionState") == "admitted" && choiceOf(zeroWindow).value("agentToolAdmissionState") == "not_admitted",
        "Q2: permission and context state are independent");

    // a changed setting is re-read: only the context fields of that model change
    const QVariantMap admissionBefore = choiceOf(zeroWindow);
    catalog.setSettings(zeroWindow, 16384, 2048);
    runs.refreshAgentChoices();
    require(ai::ui::test_support::waitForCondition("re-read settings", [&] { return stateOf(zeroWindow) == "declared"; }, 15s), "Q2: the new settings are shown");
    require(choiceOf(zeroWindow).value("modelContextDeclarationMessage").toString() == ctx::textDeclared(16384, 2048), "Q2: the new numbers in the text");
    require(choiceOf(zeroWindow).value("agentToolAdmissionState") == admissionBefore.value("agentToolAdmissionState")
                && choiceOf(zeroWindow).value("label") == admissionBefore.value("label"),
        "Q2: the permission state and the label did not move");
    const int updatesAfterEdit = catalog.models.updates;

    // an unreadable catalog: applicable choices are unavailable (an old "declared" does not look fresh), a cloud choice stays not applicable
    catalog.models.listFailure = ai::common::Error {"db.down", "detail"};
    runs.refreshAgentChoices();
    require(ai::ui::test_support::waitForCondition("stale choices", [&] { return stateOf(ordinary) == "unavailable"; }, 15s), "Q2: a failed read marks the choice unavailable");
    for (const std::string& id : {ordinary, zeroWindow, exceeding, zeroOutput}) {
        const QVariantMap choice = choiceOf(id);
        require(choice.value("modelContextDeclarationState") == "unavailable" && !choice.value("modelContextDeclarationAvailable").toBool()
                    && choice.value("modelContextDeclarationApplicable").toBool()
                    && choice.value("modelContextDeclarationMessage").toString() == ctx::textUnavailable(),
            "Q2: an applicable choice is unavailable after a failed read: " + id);
    }
    require(stateOf(cloud) == "not_applicable" && choiceOf(cloud).value("modelContextDeclarationMessage").toString().isEmpty(), "Q2: a cloud choice stays not applicable");
    require(choiceOf(ordinary).value("modelName").toString() == "Same" && runs.agentChoices().size() == 5, "Q2: the other fields stay");

    // the next successful load restores the real states
    catalog.models.listFailure.reset();
    runs.refreshAgentChoices();
    require(ai::ui::test_support::waitForCondition("recovered choices", [&] { return stateOf(ordinary) == "declared"; }, 15s), "Q2: the next load restores the states");
    require(stateOf(exceeding) == "output_exceeds_window" && stateOf(zeroOutput) == "output_not_declared" && stateOf(zeroWindow) == "declared" && stateOf(cloud) == "not_applicable",
        "Q2: every state restored");

    // nothing was written by the controller: no Run, no permission write, no model write beyond the ones this test made
    require(runs.model()->rowCount() == 0, "Q2: no Run was created");
    require(catalog.models.updates == updatesAfterEdit && catalog.models.grants == 1 && catalog.models.revokes == 0,
        "Q2: the controller wrote nothing (one grant and one update of this test only)");
}

} // namespace

int runModelContextDeclarationQtTests()
{
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        {"testTheProjectionStatesTheFourPrioritiesWithExactNumbers", testTheProjectionStatesTheFourPrioritiesWithExactNumbers},
        {"testTheRunControllerChoicesCarryTheContextStatePerModelAndFollowTheCatalog", testTheRunControllerChoicesCarryTheContextStatePerModelAndFollowTheCatalog},
    };
    int failures = 0;
    auto& sink = ai::ui::test_support::FaultSink::shared();
    for (const auto& item : cases) {
        const std::size_t faultsBefore = sink.count();
        try {
            item.run();
        } catch (const std::exception& exception) {
            std::cerr << "FAILED " << item.name << ": " << exception.what() << std::endl;
            ++failures;
        }
        // the case is over: every object it owned is destroyed, so its temporary directory has been cleaned. A cleanup fault is a failure.
        if (sink.count() != faultsBefore) {
            for (std::size_t index = faultsBefore; index < sink.count(); ++index) {
                std::cerr << "FAILED " << item.name << ": fixture fault: " << sink.messages()[index] << std::endl;
            }
            ++failures;
        }
    }
    if (failures == 0) std::cerr << "[model-context-declaration-qt] " << std::size(cases) << " cases passed" << std::endl;
    return failures == 0 ? 0 : 1;
}
