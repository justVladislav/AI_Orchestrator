// L2-2 (design section 131.3): the Qt boundary of the owner's price declaration of a model ("Free (declared by you)").
//   P1  the projection of every mode from the declaration and the ten rates only (a threshold is not a rate), found by role NAME
//   P2  an unknown C++ declaration or a Free that contradicts the rates is "unavailable": neither free nor priced
//   P3  the roles are appended (no old id moved), the names are unique, and the metadata roles keep their contract
//   P4  the freshness: a failed read marks every price role unavailable, a successful replace restores it (both replace overloads)
//   P5  the command: declare and revoke are ONE repository write each and ONE catalogChanged, nothing else of the model moves, it does not
//       depend on the agent-admission flag
//   P6  refused writes (a conflict, a missing or empty id, storage, a generic failure): fixed texts, no raw repository text, no second write
//   P7  a reload failure AFTER the write is not a rollback and nothing looks fresh; a later refresh restores the real state without any write
//   P8  the ordinary pricing commands keep a Free declaration, refuse non-zero rates, never write the declaration; a reload failure after them
//       is not a success either
//   P9  a private BackendBridge on its own temporary database stores the declaration and keeps it across a restart
// Everything runs on in-memory repositories (a private counting double under the REAL ProviderCatalogService) or on a BackendBridge on its own
// temporary database. No network, no HTTP, no Run, no provider, no owner path. Every check throws, so the group stays active under NDEBUG and its
// result fails the whole executable.

#include "../../test_support/OwnedTempDirectory.hpp"
#include "../../test_support/QtTestSupport.hpp"

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/ModelListModel.hpp>
#include <ai/ui/ProviderCatalogController.hpp>

#include <QAbstractItemModel>
#include <QByteArray>
#include <QCoreApplication>
#include <QHash>
#include <QList>
#include <QModelIndex>
#include <QObject>
#include <QString>

#include <climits>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace app = ai::application;
namespace fs = std::filesystem;

// The readiness of the REAL production bridge is the compile predicate of the build (C2: the desktop composition opts in), never the getter under test.
#if defined(AIO_TEST_REAL_AGENT_SESSIONS)
constexpr bool kRealSessions = true;
#else
constexpr bool kRealSessions = false;
#endif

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

// The role is found BY NAME through the ordinary QAbstractItemModel API, exactly as a QML delegate does.
int roleByName(const QAbstractItemModel& model, const char* name)
{
    const QHash<int, QByteArray> names = model.roleNames();
    for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
        if (it.value() == name) return it.key();
    }
    return -1;
}

QVariant roleOf(const QAbstractItemModel& list, int row, const char* name)
{
    const int role = roleByName(list, name);
    if (role < 0) throw std::runtime_error(std::string("the read model has no role named ") + name);
    return list.data(list.index(row, 0), role);
}

const char* const kPriceRoles[] = {"priceMode", "priceModeLabel", "priceDeclaredFree", "priceStateAvailable"};
const std::chrono::system_clock::time_point kT0 {std::chrono::milliseconds(1000)};

// ---- the catalog rig: the REAL service over in-memory repositories and a private counting double --------------------------------------------
class SpyModels final : public app::IModelRepository {
public:
    explicit SpyModels(const app::IProviderRepository& providers)
        : inner(providers)
    {
    }

    app::InMemoryModelRepository inner;
    // every WRITE reaches this log in order: "update", "declare:free", "declare:unspecified"
    std::vector<std::string> writes;
    std::optional<ai::common::Error> declarationFailure;
    std::optional<ai::common::Error> updateFailure;
    std::optional<ai::common::Error> listFailure;
    // after the NEXT successful write of that kind the catalog read fails (the write happened, the reload does not)
    std::optional<ai::common::Error> listFailureAfterDeclaration;
    std::optional<ai::common::Error> listFailureAfterUpdate;

    [[nodiscard]] int count(const std::string& what) const
    {
        int found = 0;
        for (const std::string& entry : writes) found += entry == what ? 1 : 0;
        return found;
    }

    ai::common::Result<app::Model> insert(app::Model value) override { return inner.insert(std::move(value)); }
    ai::common::Result<app::Model> update(app::Model value) override
    {
        writes.push_back("update");
        if (updateFailure) return ai::common::Result<app::Model>::failure(*updateFailure);
        auto result = inner.update(std::move(value));
        if (result.success() && listFailureAfterUpdate) listFailure = listFailureAfterUpdate;
        return result;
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
    ai::common::Result<void> grantAgentToolAdmission(const app::AgentToolAdmissionGrant& grant) override { return inner.grantAgentToolAdmission(grant); }
    ai::common::Result<void> revokeAgentToolAdmission(const app::ModelId& id) override { return inner.revokeAgentToolAdmission(id); }
    ai::common::Result<void> setPriceDeclaration(const app::ModelId& id, app::ModelPriceDeclaration declaration) override
    {
        writes.push_back(declaration == app::ModelPriceDeclaration::ExplicitFree ? "declare:free" : "declare:unspecified");
        if (declarationFailure) return ai::common::Result<void>::failure(*declarationFailure);
        auto result = inner.setPriceDeclaration(id, declaration);
        if (result.success() && listFailureAfterDeclaration) listFailure = listFailureAfterDeclaration;
        return result;
    }
};

struct Rig {
    app::InMemoryProviderRepository providers;
    SpyModels models {providers};
    app::ProviderCatalogService service {providers, models};
    std::unique_ptr<ProviderCatalogController> controller;
    QObject listener;
    std::string providerId;
    std::string modelId;
    int catalogChanged {0};
    std::vector<std::pair<QString, QString>> failures;

    explicit Rig(bool available = false, const char* kind = "local", const char* baseUrl = "http://127.0.0.1:18080/v1")
    {
        providerId = must(service.createProvider({"Provider", kind, baseUrl, true, std::nullopt}), "create the provider");
        modelId = addModel("qwen3:8b", "Qwen 3");
        controller = std::make_unique<ProviderCatalogController>(service, available);
        QObject::connect(controller.get(), &ProviderCatalogController::catalogChanged, &listener, [this] { ++catalogChanged; });
        QObject::connect(controller.get(), &ProviderCatalogController::operationFailed, &listener,
            [this](const QString& code, const QString& message) { failures.emplace_back(code, message); });
    }

    std::string addModel(const char* apiModelId, const char* displayName)
    {
        app::CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = apiModelId;
        request.displayName = displayName;
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        return must(service.createModel(request), "create a model");
    }

    [[nodiscard]] int rowOf(const std::string& id) const
    {
        QAbstractItemModel* list = controller->models();
        for (int row = 0; row < list->rowCount(); ++row) {
            if (list->data(list->index(row, 0), ModelListModel::ModelIdRole).toString().toStdString() == id) return row;
        }
        return -1;
    }
    [[nodiscard]] QVariant role(const std::string& id, const char* name) const
    {
        const int row = rowOf(id);
        if (row < 0) throw std::runtime_error("the model is not in the list");
        return roleOf(*controller->models(), row, name);
    }
    [[nodiscard]] QString mode(const std::string& id) const { return role(id, "priceMode").toString(); }
    [[nodiscard]] app::Model stored(const std::string& id) const
    {
        const auto found = must(models.inner.findById(id), "read the stored model");
        if (!found) throw std::runtime_error("the model vanished");
        return *found;
    }
    void declareFreeUnderneath()
    {
        mustVoid(service.setModelPriceDeclaration(modelId, app::ModelPriceDeclaration::ExplicitFree), "declare free underneath");
        models.writes.clear();
        controller->refresh();
        catalogChanged = 0;
    }
    void clearCounters()
    {
        models.writes.clear();
        failures.clear();
        catalogChanged = 0;
    }
};

void requireMode(const Rig& rig, const std::string& id, const char* mode, const char* label, bool free, bool available, const std::string& what)
{
    require(rig.mode(id) == QString::fromLatin1(mode), what + ": priceMode is " + rig.mode(id).toStdString() + ", expected " + mode);
    require(rig.role(id, "priceModeLabel").toString() == QString::fromLatin1(label), what + ": label is " + rig.role(id, "priceModeLabel").toString().toStdString());
    require(rig.role(id, "priceDeclaredFree").toBool() == free, what + ": priceDeclaredFree");
    require(rig.role(id, "priceStateAvailable").toBool() == available, what + ": priceStateAvailable");
}

// ---- P1 -------------------------------------------------------------------------------------------------------------------------------------
void testAFreeModelIsProjectedAsFreeByTheRoleName()
{
    Rig rig;
    mustVoid(rig.service.setModelPriceDeclaration(rig.modelId, app::ModelPriceDeclaration::ExplicitFree), "declare the model free");
    rig.controller->refresh();
    QAbstractItemModel* list = rig.controller->models();
    require(list->rowCount() == 1, "one model");
    const int role = roleByName(*list, "priceMode");
    require(role >= 0, "the read model has a role named priceMode");
    require(list->data(list->index(0, 0), role).toString() == QStringLiteral("free"), "a model with the stored ExplicitFree declaration reads as free");
}

void testEveryModeIsProjectedFromTheDeclarationAndTheTenRatesOnly()
{
    Rig rig;
    // a new model: no price entered, and the label says so
    requireMode(rig, rig.modelId, "unknown", "Price not set", false, true, "P1 new model");

    // every one of the ten rates alone makes "rates entered" (a zero is "not entered", never "free")
    using Setter = void (*)(app::Model&);
    const std::pair<const char*, Setter> rates[] = {
        {"input", [](app::Model& m) { m.inputPriceMicrosPerMillionTokens = 1; }},
        {"output", [](app::Model& m) { m.outputPriceMicrosPerMillionTokens = 1; }},
        {"cache write", [](app::Model& m) { m.cacheWritePriceMicrosPerMillionTokens = 1; }},
        {"cache read", [](app::Model& m) { m.cacheReadPriceMicrosPerMillionTokens = 1; }},
        {"cache write 1h", [](app::Model& m) { m.cacheWriteOneHourPriceMicrosPerMillionTokens = 1; }},
        {"long input", [](app::Model& m) { m.longContextPricing.inputPriceMicrosPerMillionTokens = 1; }},
        {"long output", [](app::Model& m) { m.longContextPricing.outputPriceMicrosPerMillionTokens = 1; }},
        {"long cache write", [](app::Model& m) { m.longContextPricing.cacheWritePriceMicrosPerMillionTokens = 1; }},
        {"long cache read", [](app::Model& m) { m.longContextPricing.cacheReadPriceMicrosPerMillionTokens = 1; }},
        {"long cache write 1h", [](app::Model& m) { m.longContextPricing.cacheWriteOneHourPriceMicrosPerMillionTokens = 1; }},
    };
    for (const auto& [name, set] : rates) {
        app::Model base = rig.stored(rig.modelId);
        set(base);
        must(rig.models.inner.update(base), "store one rate");
        rig.controller->refresh();
        requireMode(rig, rig.modelId, "rates_entered", "Rates entered", false, true, std::string("P1 only the ") + name + " rate");
        base = rig.stored(rig.modelId);
        base.inputPriceMicrosPerMillionTokens = 0;
        base.outputPriceMicrosPerMillionTokens = 0;
        base.cacheWritePriceMicrosPerMillionTokens = 0;
        base.cacheReadPriceMicrosPerMillionTokens = 0;
        base.cacheWriteOneHourPriceMicrosPerMillionTokens = 0;
        base.longContextPricing = app::LongContextPricing {};
        must(rig.models.inner.update(base), "reset the rates");
    }
    rig.controller->refresh();
    requireMode(rig, rig.modelId, "unknown", "Price not set", false, true, "P1 back to zero rates");

    // a long-context THRESHOLD is not a rate: it never turns "unknown" into "rates entered", and it does not stop Free
    app::Model thresholdOnly = rig.stored(rig.modelId);
    thresholdOnly.longContextPricing.thresholdInputTokens = 8000;
    must(rig.models.inner.update(thresholdOnly), "store a threshold");
    rig.controller->refresh();
    requireMode(rig, rig.modelId, "unknown", "Price not set", false, true, "P1 a threshold alone");
    mustVoid(rig.service.setModelPriceDeclaration(rig.modelId, app::ModelPriceDeclaration::ExplicitFree), "free with a threshold");
    rig.controller->refresh();
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P1 free with a threshold");

    // not derived from the provider kind, the permission or the context window: a local and a cloud provider, the same stored declaration
    Rig cloud(false, "openai", "https://api.openai.com");
    requireMode(cloud, cloud.modelId, "unknown", "Price not set", false, true, "P1 a cloud model with zero rates is not free");
    Rig granted(true);
    mustVoid(granted.service.setModelAgentToolAdmission(granted.modelId, true), "grant");
    granted.controller->refresh();
    requireMode(granted, granted.modelId, "unknown", "Price not set", false, true, "P1 an allowed agent permission does not make a model free");
    mustVoid(cloud.service.setModelPriceDeclaration(cloud.modelId, app::ModelPriceDeclaration::ExplicitFree), "a cloud model can be declared free");
    cloud.controller->refresh();
    requireMode(cloud, cloud.modelId, "free", "Free (declared by you)", true, true, "P1 a cloud model declared free");
}

// ---- P2 -------------------------------------------------------------------------------------------------------------------------------------
app::Model plainModel(const char* id)
{
    app::Model value;
    value.id = id;
    value.providerId = "prov-1";
    value.apiModelId = "qwen3:8b";
    value.displayName = "Qwen 3";
    value.contextWindowTokens = 32768;
    value.maxOutputTokens = 4096;
    value.createdAt = kT0;
    value.updatedAt = kT0;
    return value;
}

void testAnUnknownOrContradictoryDeclarationIsUnavailableNeitherFreeNorPriced()
{
    app::Model unknownTwo = plainModel("m-2");
    unknownTwo.priceDeclaration = static_cast<app::ModelPriceDeclaration>(2);
    app::Model unknownNegative = plainModel("m-neg");
    unknownNegative.priceDeclaration = static_cast<app::ModelPriceDeclaration>(-1);
    app::Model unknownMax = plainModel("m-max");
    unknownMax.priceDeclaration = static_cast<app::ModelPriceDeclaration>(INT_MAX);
    app::Model contradiction = plainModel("m-conflict");
    contradiction.priceDeclaration = app::ModelPriceDeclaration::ExplicitFree;
    contradiction.outputPriceMicrosPerMillionTokens = 5;
    app::Model contradictionTier = plainModel("m-conflict-tier");
    contradictionTier.priceDeclaration = app::ModelPriceDeclaration::ExplicitFree;
    contradictionTier.longContextPricing.cacheWriteOneHourPriceMicrosPerMillionTokens = 1;
    app::Model good = plainModel("m-free");
    good.priceDeclaration = app::ModelPriceDeclaration::ExplicitFree;

    for (const bool withProviders : {false, true}) {
        ModelListModel list;
        std::vector<app::Model> rows {unknownTwo, unknownNegative, unknownMax, contradiction, contradictionTier, good};
        if (withProviders) {
            app::Provider provider;
            provider.id = "prov-1";
            provider.name = "Provider";
            provider.kind = "local";
            provider.baseUrl = "http://127.0.0.1:18080/v1";
            provider.createdAt = kT0;
            provider.updatedAt = kT0;
            list.replace(rows, {provider});
        } else {
            list.replace(rows);
        }
        const std::string which = withProviders ? "with providers" : "without providers";
        for (int row = 0; row < 5; ++row) {
            const QString mode = roleOf(list, row, "priceMode").toString();
            require(mode == QStringLiteral("unavailable"), "P2 " + which + " row " + std::to_string(row) + " is " + mode.toStdString());
            require(!roleOf(list, row, "priceDeclaredFree").toBool() && !roleOf(list, row, "priceStateAvailable").toBool(),
                "P2 " + which + ": neither free nor available");
            require(roleOf(list, row, "priceModeLabel").toString() == QStringLiteral("Price state unavailable"), "P2 " + which + ": the label");
        }
        require(roleOf(list, 5, "priceMode").toString() == QStringLiteral("free") && roleOf(list, 5, "priceDeclaredFree").toBool(),
            "P2 " + which + ": a consistent Free next to them is still free");
    }
}

// ---- P3 -------------------------------------------------------------------------------------------------------------------------------------
void testTheNewRolesAreAppendedAndTheOldContractIsKept()
{
    ModelListModel list;
    const QHash<int, QByteArray> roles = list.roleNames();
    require(ModelListModel::ModelIdRole == Qt::UserRole + 1 && ModelListModel::LongContextCacheWriteOneHourPriceMicrosRole == Qt::UserRole + 22,
        "P3: the metadata role ids did not move");
    require(ModelListModel::AgentToolAdmissionStateRole == Qt::UserRole + 23 && ModelListModel::AgentToolAdmissionStateAvailableRole == Qt::UserRole + 29,
        "P3: the permission role ids did not move");
    require(ModelListModel::PriceModeRole == Qt::UserRole + 30 && ModelListModel::PriceModeLabelRole == Qt::UserRole + 31
            && ModelListModel::PriceDeclaredFreeRole == Qt::UserRole + 32 && ModelListModel::PriceStateAvailableRole == Qt::UserRole + 33,
        "P3: the four price roles are appended in order");
    require(roles.size() == 33, "P3: 33 roles in all");
    std::set<QByteArray> names;
    for (auto it = roles.constBegin(); it != roles.constEnd(); ++it) names.insert(it.value());
    require(names.size() == roles.size(), "P3: every role name is unique");
    for (const char* name : {"modelId", "providerId", "apiModelId", "displayName", "contextWindowTokens", "maxOutputTokens", "inputPriceMicros",
             "outputPriceMicros", "cacheWritePriceMicros", "cacheReadPriceMicros", "enabled", "isDefault", "createdAt", "updatedAt", "longContextEnabled",
             "longContextThresholdInputTokens", "longContextInputPriceMicros", "longContextOutputPriceMicros", "longContextCacheWritePriceMicros",
             "longContextCacheReadPriceMicros", "cacheWriteOneHourPriceMicros", "longContextCacheWriteOneHourPriceMicros", "agentToolAdmissionState",
             "agentToolAdmissionAllowed", "agentToolAdmissionRequired", "agentToolAdmissionCanGrant", "agentToolAdmissionCanRevoke",
             "agentToolAdmissionMessage", "agentToolAdmissionStateAvailable"}) {
        require(names.count(QByteArray(name)) == 1, std::string("P3: the old role ") + name + " is still there");
    }
    for (const char* name : kPriceRoles) require(names.count(QByteArray(name)) == 1, std::string("P3: the new role ") + name);
    require(roles.value(ModelListModel::PriceModeRole) == QByteArray("priceMode") && roles.value(ModelListModel::PriceStateAvailableRole) == QByteArray("priceStateAvailable"),
        "P3: the ids and the names agree");

    // an invalid row has no value, and the metadata roles of a row are not touched by the price projection
    app::Model value = plainModel("m-1");
    value.inputPriceMicrosPerMillionTokens = 1'500'000;
    value.priceDeclaration = app::ModelPriceDeclaration::Unspecified;
    list.replace({value});
    require(!roleOf(list, 5, "priceMode").isValid(), "P3: an invalid row has no price value");
    require(list.data(list.index(0), ModelListModel::InputPriceMicrosRole).toULongLong() == 1'500'000
                && list.data(list.index(0), ModelListModel::DisplayNameRole).toString() == QStringLiteral("Qwen 3"),
        "P3: the metadata roles keep their values");
}

// ---- P4 -------------------------------------------------------------------------------------------------------------------------------------
void testMarkingTheStateUnavailableNeverLooksFreshAndAReplaceRestoresIt()
{
    ModelListModel list;
    app::Model free = plainModel("m-free");
    free.priceDeclaration = app::ModelPriceDeclaration::ExplicitFree;
    app::Model rated = plainModel("m-rated");
    rated.inputPriceMicrosPerMillionTokens = 2'000'000;
    list.markPriceStateUnavailable();   // an empty model is not an error
    list.replace({free, rated});
    require(roleOf(list, 0, "priceMode").toString() == "free" && roleOf(list, 1, "priceMode").toString() == "rates_entered", "P4: fresh");

    int changedCount = 0;
    int resetCount = 0;
    QList<int> roleIds;
    QObject listener;
    QObject::connect(&list, &QAbstractItemModel::dataChanged, &listener, [&](const QModelIndex&, const QModelIndex&, const QList<int>& roles) {
        ++changedCount;
        roleIds = roles;
    });
    QObject::connect(&list, &QAbstractItemModel::modelReset, &listener, [&] { ++resetCount; });
    list.markPriceStateUnavailable();
    require(changedCount == 1 && resetCount == 0, "P4: ONE dataChanged, no reset");
    require(roleIds.size() == 4 && roleIds.contains(ModelListModel::PriceModeRole) && roleIds.contains(ModelListModel::PriceModeLabelRole)
            && roleIds.contains(ModelListModel::PriceDeclaredFreeRole) && roleIds.contains(ModelListModel::PriceStateAvailableRole),
        "P4: it names exactly the four price roles");
    for (int row = 0; row < 2; ++row) {
        require(roleOf(list, row, "priceMode").toString() == "unavailable" && !roleOf(list, row, "priceDeclaredFree").toBool()
                    && !roleOf(list, row, "priceStateAvailable").toBool() && roleOf(list, row, "priceModeLabel").toString() == "Price state unavailable",
            "P4: the old Free is not fresh any more");
    }
    require(list.data(list.index(1), ModelListModel::InputPriceMicrosRole).toULongLong() == 2'000'000
                && list.data(list.index(0), ModelListModel::DisplayNameRole).toString() == "Qwen 3",
        "P4: the numeric metadata is left as it was");

    // both replace overloads restore the state
    list.replace({free, rated});
    require(roleOf(list, 0, "priceMode").toString() == "free" && roleOf(list, 0, "priceStateAvailable").toBool(), "P4: replace(models) restores");
    list.markPriceStateUnavailable();
    list.replace({free, rated}, std::vector<app::Provider> {});
    require(roleOf(list, 0, "priceMode").toString() == "free" && roleOf(list, 0, "priceStateAvailable").toBool(), "P4: replace(models, providers) restores");

    // the controller path: an unreadable catalog marks it, a readable one restores it, and no write happens in between
    Rig rig;
    rig.declareFreeUnderneath();
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P4 controller fresh");
    rig.models.listFailure = ai::common::Error {"persistence.read_failed", "SECRET-DETAIL"};
    rig.controller->refresh();
    requireMode(rig, rig.modelId, "unavailable", "Price state unavailable", false, false, "P4 controller unreadable");
    rig.models.listFailure.reset();
    rig.controller->refresh();
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P4 controller recovered");
    require(rig.models.writes.empty(), "P4: refresh never writes");
}

// ---- P5 -------------------------------------------------------------------------------------------------------------------------------------
void testTheCommandDeclaresAndRevokesWithOneWriteEachAndOneCatalogChanged()
{
    for (const bool available : {false, true}) {
        Rig rig(available);
        const std::string which = available ? "ready composition" : "composition not ready";
        const QString id = QString::fromStdString(rig.modelId);
        require(rig.controller->agentAdmissionAvailable() == available, "P5: the readiness is as built");
        // price edits first so the model has distinguishing values that no command may touch
        require(rig.controller->updateModelPricing(id, 0, 0, 0, 0), "P5: zero rates");
        mustVoid(rig.service.setDefaultModel(rig.providerId, rig.modelId), "make it the default");
        rig.controller->refresh();
        rig.clearCounters();
        const app::Model before = rig.stored(rig.modelId);

        require(rig.controller->setModelPriceDeclaration(id, true), "P5 " + which + ": declare free");
        require(rig.models.writes == std::vector<std::string> {"declare:free"}, "P5 " + which + ": exactly one repository write");
        require(rig.catalogChanged == 1 && rig.failures.empty() && rig.controller->lastError().isEmpty(), "P5 " + which + ": ONE catalogChanged, no failure");
        requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P5 " + which + " after declare");
        const app::Model afterDeclare = rig.stored(rig.modelId);
        require(afterDeclare.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree, "P5: stored as ExplicitFree");
        // nothing else of the model moved: identity, names, limits, rates, default, permission, time
        require(afterDeclare.apiModelId == before.apiModelId && afterDeclare.displayName == before.displayName && afterDeclare.providerId == before.providerId
                    && afterDeclare.contextWindowTokens == before.contextWindowTokens && afterDeclare.maxOutputTokens == before.maxOutputTokens
                    && afterDeclare.isDefault == before.isDefault && afterDeclare.enabled == before.enabled
                    && afterDeclare.agentToolAdmission == before.agentToolAdmission && afterDeclare.updatedAt == before.updatedAt
                    && !app::modelHasNonZeroRate(afterDeclare),
            "P5 " + which + ": the declaration moved nothing else");
        require(rig.role(rig.modelId, "isDefault").toBool(), "P5: still the default in the read model");

        require(rig.controller->setModelPriceDeclaration(id, false), "P5 " + which + ": revoke");
        require(rig.models.writes == std::vector<std::string> {"declare:free", "declare:unspecified"}, "P5 " + which + ": one more repository write");
        require(rig.catalogChanged == 2, "P5 " + which + ": one catalogChanged per successful command");
        requireMode(rig, rig.modelId, "unknown", "Price not set", false, true, "P5 " + which + " after revoke");
        require(rig.stored(rig.modelId).priceDeclaration == app::ModelPriceDeclaration::Unspecified, "P5: stored as Unspecified");

        // the same value twice is two commands and two writes, never a hidden skip or a hidden extra
        require(rig.controller->setModelPriceDeclaration(id, false), "P5: revoke again");
        require(rig.models.count("declare:unspecified") == 2 && rig.models.count("update") == 0, "P5: no pricing write was ever made by the command");
    }
}

// ---- P6 -------------------------------------------------------------------------------------------------------------------------------------
void testRefusedDeclarationsWriteNothingAndShowFixedTexts()
{
    Rig rig;
    const QString id = QString::fromStdString(rig.modelId);

    // a non-zero rate: Free is refused BEFORE any repository write, with the fixed conflict text
    require(rig.controller->updateModelPricing(id, 3'000'000, 0, 0, 0), "P6: a rate");
    rig.clearCounters();
    require(!rig.controller->setModelPriceDeclaration(id, true), "P6: Free over a rate is refused");
    require(rig.failures.size() == 1 && rig.failures[0].first == QString::fromLatin1(app::kModelPriceConflictCode)
                && rig.failures[0].second == "Free needs all ten rates to be 0. Save zero rates first, or keep using rates.",
        "P6: the conflict code and the fixed text, once");
    require(rig.models.writes.empty() && rig.catalogChanged == 0, "P6: no write and no catalogChanged");
    require(rig.controller->lastError() == rig.failures[0].second, "P6: lastError carries the text");
    requireMode(rig, rig.modelId, "rates_entered", "Rates entered", false, true, "P6 after the conflict");
    require(rig.stored(rig.modelId).priceDeclaration == app::ModelPriceDeclaration::Unspecified, "P6: nothing was stored");

    // a missing model, Free and revoke: model.not_found with the fixed text
    for (const bool free : {true, false}) {
        rig.clearCounters();
        require(!rig.controller->setModelPriceDeclaration(QStringLiteral("no-such-model"), free), "P6: a missing model");
        require(rig.failures.size() == 1 && rig.failures[0].first == "model.not_found" && rig.failures[0].second == "Model not found",
            "P6: model.not_found, once");
        require(rig.catalogChanged == 0, "P6: no catalogChanged for a missing model");
    }
    // an empty id is a missing model: it never reaches the service and is never replaced by anything
    rig.clearCounters();
    require(!rig.controller->setModelPriceDeclaration(QString(), true) && !rig.controller->setModelPriceDeclaration(QString(), false), "P6: an empty id");
    require(rig.models.writes.empty() && rig.failures.size() == 2 && rig.failures[0].first == "model.not_found", "P6: no repository call for an empty id");

    // storage: a persistence code with a SECRET detail: a fixed text without the detail
    rig.clearCounters();
    rig.models.declarationFailure = ai::common::Error {"persistence.write_failed", "SECRET-DETAIL C:\\secret\\path token app_validated.v1:00"};
    require(!rig.controller->setModelPriceDeclaration(id, false), "P6: a storage failure");
    require(rig.failures.size() == 1 && rig.failures[0].first == "persistence.write_failed"
                && rig.failures[0].second == "The catalog storage is not available. Try again later."
                && !rig.controller->lastError().contains(QStringLiteral("SECRET")) && !rig.controller->lastError().contains(QStringLiteral("secret")),
        "P6: the code is kept for diagnostics, the text is fixed and safe");
    require(rig.models.writes == std::vector<std::string> {"declare:unspecified"} && rig.catalogChanged == 0, "P6: ONE attempt, no retry, no catalogChanged");

    // any other failure: the general fixed text
    rig.clearCounters();
    rig.models.declarationFailure = ai::common::Error {"weird.thing", "SECRET-DETAIL again"};
    require(!rig.controller->setModelPriceDeclaration(id, false), "P6: a general failure");
    require(rig.failures.size() == 1 && rig.failures[0].second == "Could not save the price declaration." && !rig.controller->lastError().contains(QStringLiteral("SECRET")),
        "P6: the general fixed text");
    // the repository that does not know the declaration at all
    rig.clearCounters();
    rig.models.declarationFailure = ai::common::Error {"price_declaration.unsupported", "This model repository cannot store a price declaration."};
    require(!rig.controller->setModelPriceDeclaration(id, false) && rig.failures[0].second == "Could not save the price declaration.", "P6: unsupported is the general text");
    rig.models.declarationFailure.reset();

    // a failed command leaves the earlier failure text replaced by the next success (clearError)
    require(rig.controller->updateModelPricing(id, 0, 0, 0, 0), "P6: zero rates again");
    require(rig.controller->setModelPriceDeclaration(id, true) && rig.controller->lastError().isEmpty(), "P6: a success clears the error");
}

// ---- P7 -------------------------------------------------------------------------------------------------------------------------------------
void testAReloadFailureAfterTheWriteIsNotARollbackAndNothingLooksFresh()
{
    Rig rig;
    const QString id = QString::fromStdString(rig.modelId);

    // declare: the write happens, the reload does not
    rig.clearCounters();
    rig.models.listFailureAfterDeclaration = ai::common::Error {"persistence.read_failed", "SECRET-DETAIL"};
    require(!rig.controller->setModelPriceDeclaration(id, true), "P7: a reload failure is not a success");
    rig.models.listFailureAfterDeclaration.reset();
    require(rig.models.writes == std::vector<std::string> {"declare:free"}, "P7: ONE write, no retry, no rollback");
    require(rig.stored(rig.modelId).priceDeclaration == app::ModelPriceDeclaration::ExplicitFree, "P7: the declaration IS stored");
    require(rig.failures.size() == 1 && rig.failures[0].first == "catalog.reload_failed"
                && rig.failures[0].second == "Saved, but the state was not re-read; reload before continuing."
                && !rig.controller->lastError().contains(QStringLiteral("SECRET")),
        "P7: the honest fixed text, once, with nothing of the read error");
    require(rig.catalogChanged == 0, "P7: no catalogChanged for a failed reload");
    requireMode(rig, rig.modelId, "unavailable", "Price state unavailable", false, false, "P7 after the failed reload");
    require(rig.role(rig.modelId, "agentToolAdmissionStateAvailable").toBool() == false, "P7: the permission roles are not fresh either");

    // the next explicit refresh restores the real state and writes nothing
    rig.models.listFailure.reset();
    rig.controller->refresh();
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P7 after the refresh");
    require(rig.models.writes == std::vector<std::string> {"declare:free"} && rig.catalogChanged == 1, "P7: the refresh wrote nothing and announced once");

    // revoke from Free: the old Free must not look fresh after a failed reload
    rig.clearCounters();
    rig.models.listFailureAfterDeclaration = ai::common::Error {"persistence.read_failed", "x"};
    require(!rig.controller->setModelPriceDeclaration(id, false), "P7: the revoke's reload fails");
    rig.models.listFailureAfterDeclaration.reset();
    requireMode(rig, rig.modelId, "unavailable", "Price state unavailable", false, false, "P7: a Free that was just revoked is not shown as Free");
    require(rig.stored(rig.modelId).priceDeclaration == app::ModelPriceDeclaration::Unspecified, "P7: the revoke IS stored");
    rig.models.listFailure.reset();
    rig.controller->refresh();
    requireMode(rig, rig.modelId, "unknown", "Price not set", false, true, "P7: the refresh shows the real state");
    require(rig.models.writes == std::vector<std::string> {"declare:unspecified"}, "P7: still one write in all");
}

// ---- P8 -------------------------------------------------------------------------------------------------------------------------------------
void testTheOrdinaryPricingCommandsKeepAFreeDeclarationRefuseRatesAndReportAFailedReload()
{
    Rig rig;
    const QString id = QString::fromStdString(rig.modelId);
    rig.declareFreeUnderneath();

    // zero rates: a normal save, the declaration is neither removed nor written
    require(rig.controller->updateModelPricing(id, 0, 0, 0, 0), "P8: zero rates on a Free model");
    require(rig.models.writes == std::vector<std::string> {"update"}, "P8: one pricing write, no declaration write");
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P8 after a zero-rate save");
    require(rig.controller->saveModelPricing(id, 0, 0, 0, 0, 0, 0, 0, 0, 0), "P8: the tier form with zeros");
    require(rig.controller->saveModelPricingWithCacheDuration(id, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0), "P8: the full form with zeros");
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P8 after the full form");
    require(rig.models.count("declare:free") == 0 && rig.models.count("declare:unspecified") == 0, "P8: no pricing command wrote the declaration");

    // a non-zero rate over an active Free is refused by the Backend (its own text), and the declaration is NOT removed silently
    const app::Model before = rig.stored(rig.modelId);
    rig.clearCounters();
    struct Attempt { const char* what; bool saved; };
    const Attempt attempts[] = {
        {"flat", rig.controller->updateModelPricing(id, 1, 0, 0, 0)},
        {"tier form", rig.controller->saveModelPricing(id, 0, 0, 0, 0, 1000, 0, 0, 0, 5)},
        {"full form 1h", rig.controller->saveModelPricingWithCacheDuration(id, 0, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0)},
        {"full form long 1h", rig.controller->saveModelPricingWithCacheDuration(id, 0, 0, 0, 0, 0, 1000, 0, 0, 0, 0, 9)},
    };
    for (const Attempt& attempt : attempts) require(!attempt.saved, std::string("P8: a non-zero ") + attempt.what + " rate over a Free model is refused");
    require(rig.failures.size() == 4, "P8: four refusals, each reported once");
    for (const auto& failure : rig.failures) require(!failure.second.isEmpty() && failure.first == QString::fromLatin1(app::kModelPriceConflictCode), "P8: the Backend's own typed conflict refusal");
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P8 after the refusals");
    const app::Model after = rig.stored(rig.modelId);
    require(after.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree && !app::modelHasNonZeroRate(after)
                && after.inputPriceMicrosPerMillionTokens == before.inputPriceMicrosPerMillionTokens,
        "P8: nothing was stored and the declaration is still there");
    require(rig.models.count("declare:free") == 0 && rig.models.count("declare:unspecified") == 0, "P8: the refusals wrote no declaration");

    // the model edit form never writes the declaration either
    rig.clearCounters();
    require(rig.controller->updateModel(id, "qwen3:8b", "Renamed", 16384, 2048, 0, 0), "P8: a metadata edit with zero prices");
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P8 after a metadata edit");

    // a reload failure AFTER a pricing write is not a success, and nothing looks fresh
    rig.clearCounters();
    rig.models.listFailureAfterUpdate = ai::common::Error {"persistence.read_failed", "SECRET-DETAIL"};
    require(!rig.controller->updateModelPricing(id, 0, 0, 0, 0), "P8: updateModelPricing: the reload fails");
    rig.models.listFailureAfterUpdate.reset();
    require(rig.models.writes == std::vector<std::string> {"update"}, "P8: one write, no retry");
    require(rig.failures.size() == 1 && rig.failures[0].first == "catalog.reload_failed"
                && rig.failures[0].second == "Saved, but the state was not re-read; reload before continuing."
                && rig.catalogChanged == 0,
        "P8: the honest text, once, no catalogChanged");
    requireMode(rig, rig.modelId, "unavailable", "Price state unavailable", false, false, "P8 a failed reload hides the old Free");
    rig.models.listFailure.reset();
    rig.controller->refresh();
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P8 the refresh restores it");
    rig.clearCounters();
    rig.models.listFailureAfterUpdate = ai::common::Error {"persistence.read_failed", "x"};
    require(!rig.controller->saveModelPricingWithCacheDuration(id, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0), "P8: the full form: the reload fails");
    rig.models.listFailureAfterUpdate.reset();
    rig.models.listFailure.reset();
    rig.controller->refresh();
    rig.clearCounters();
    rig.models.listFailureAfterUpdate = ai::common::Error {"persistence.read_failed", "x"};
    require(!rig.controller->saveModelPricing(id, 0, 0, 0, 0, 0, 0, 0, 0, 0), "P8: the tier form: the reload fails");
    rig.models.listFailureAfterUpdate.reset();
    rig.models.listFailure.reset();
    rig.controller->refresh();
    requireMode(rig, rig.modelId, "free", "Free (declared by you)", true, true, "P8 the last refresh");
}

// ---- P9 -------------------------------------------------------------------------------------------------------------------------------------
// The directory is OWNED (OwnedTempDirectory.hpp) and declared BEFORE the bridges that use it, so it is cleaned after them.
struct TempWorkspace {
    ai::ui::test_support::OwnedTempDirectory directory {"aio-pricedecl-"};
    fs::path databasePath = directory.file("state/orchestrator.sqlite");
    [[nodiscard]] QString databasePathQt() const { return QString::fromStdWString(databasePath.wstring()); }
};

void testABridgeOnItsOwnDatabaseStoresTheDeclarationAndKeepsItAcrossARestart()
{
    TempWorkspace workspace;
    QString modelId;
    {
        BackendBridge bridge(workspace.databasePathQt());
        require(bridge.storageAvailable(), "P9: the bridge has its own storage");
        ProviderCatalogController& catalog = bridge.providerCatalogController();
        require(catalog.agentAdmissionAvailable() == kRealSessions, "P9: production composition: the permission readiness follows the build (desktop opt-in)");
        const QString providerId = catalog.createProvider(QStringLiteral("Local"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:18080/v1"));
        require(!providerId.isEmpty(), "P9: a provider");
        modelId = catalog.createModel(providerId, QStringLiteral("qwen3:8b"), QStringLiteral("Qwen"), 32768, 4096, 0, 0);
        require(!modelId.isEmpty(), "P9: a model");
        QAbstractItemModel* list = catalog.models();
        require(roleOf(*list, 0, "priceMode").toString() == "unknown", "P9: a new model has no price");

        int changed = 0;
        QObject listener;
        QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, &listener, [&] { ++changed; });
        // the price is a separate user ability: the command works whatever the permission readiness is (the explicitly off cases are P5/P6/P7/P8)
        require(catalog.setModelPriceDeclaration(modelId, true), "P9: declare free on SQLite on the production composition");
        require(changed == 1, "P9: ONE catalogChanged");
        require(roleOf(*list, 0, "priceMode").toString() == "free" && roleOf(*list, 0, "priceModeLabel").toString() == "Free (declared by you)",
            "P9: the re-read model is free");
        // a rate over Free is refused by the real SQLite constraint path and nothing changes
        require(!catalog.updateModelPricing(modelId, 4'000'000, 0, 0, 0), "P9: a rate over Free is refused");
        require(catalog.lastError() == QString::fromLatin1(app::modelPriceDeclarationProblemMessage(app::ModelPriceDeclarationProblem::FreeWithNonZeroRate)),
            "P9: the Backend's own text");
        require(roleOf(*list, 0, "priceMode").toString() == "free" && roleOf(*list, 0, "inputPriceMicros").toULongLong() == 0, "P9: nothing changed");
        // a missing id on SQLite
        require(!catalog.setModelPriceDeclaration(QStringLiteral("no-such-model"), true) && catalog.lastError() == "Model not found", "P9: a missing model");
    }
    {
        // a restart: the stored declaration is still there; a revoke is stored too
        BackendBridge bridge(workspace.databasePathQt());
        ProviderCatalogController& catalog = bridge.providerCatalogController();
        QAbstractItemModel* list = catalog.models();
        require(list->rowCount() == 1 && roleOf(*list, 0, "priceMode").toString() == "free" && roleOf(*list, 0, "priceDeclaredFree").toBool(),
            "P9: the declaration survived the restart");
        require(catalog.setModelPriceDeclaration(modelId, false), "P9: revoke");
        require(catalog.updateModelPricing(modelId, 4'000'000, 8'000'000, 0, 0), "P9: rates after the revoke");
        require(roleOf(*list, 0, "priceMode").toString() == "rates_entered", "P9: rates entered");
    }
    {
        BackendBridge bridge(workspace.databasePathQt());
        QAbstractItemModel* list = bridge.providerCatalogController().models();
        require(roleOf(*list, 0, "priceMode").toString() == "rates_entered" && roleOf(*list, 0, "inputPriceMicros").toULongLong() == 4'000'000,
            "P9: the revoke and the rates survived a second restart");
    }
}

} // namespace

int runModelPriceDeclarationQtTests()
{
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        {"testAFreeModelIsProjectedAsFreeByTheRoleName", testAFreeModelIsProjectedAsFreeByTheRoleName},
        {"testEveryModeIsProjectedFromTheDeclarationAndTheTenRatesOnly", testEveryModeIsProjectedFromTheDeclarationAndTheTenRatesOnly},
        {"testAnUnknownOrContradictoryDeclarationIsUnavailableNeitherFreeNorPriced", testAnUnknownOrContradictoryDeclarationIsUnavailableNeitherFreeNorPriced},
        {"testTheNewRolesAreAppendedAndTheOldContractIsKept", testTheNewRolesAreAppendedAndTheOldContractIsKept},
        {"testMarkingTheStateUnavailableNeverLooksFreshAndAReplaceRestoresIt", testMarkingTheStateUnavailableNeverLooksFreshAndAReplaceRestoresIt},
        {"testTheCommandDeclaresAndRevokesWithOneWriteEachAndOneCatalogChanged", testTheCommandDeclaresAndRevokesWithOneWriteEachAndOneCatalogChanged},
        {"testRefusedDeclarationsWriteNothingAndShowFixedTexts", testRefusedDeclarationsWriteNothingAndShowFixedTexts},
        {"testAReloadFailureAfterTheWriteIsNotARollbackAndNothingLooksFresh", testAReloadFailureAfterTheWriteIsNotARollbackAndNothingLooksFresh},
        {"testTheOrdinaryPricingCommandsKeepAFreeDeclarationRefuseRatesAndReportAFailedReload",
            testTheOrdinaryPricingCommandsKeepAFreeDeclarationRefuseRatesAndReportAFailedReload},
        {"testABridgeOnItsOwnDatabaseStoresTheDeclarationAndKeepsItAcrossARestart", testABridgeOnItsOwnDatabaseStoresTheDeclarationAndKeepsItAcrossARestart},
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
    if (failures == 0) std::cerr << "[model-price-declaration-qt] " << std::size(cases) << " cases passed" << std::endl;
    return failures == 0 ? 0 : 1;
}
