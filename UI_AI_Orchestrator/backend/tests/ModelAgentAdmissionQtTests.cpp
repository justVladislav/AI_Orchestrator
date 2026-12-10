// L4-h C1 (design section 100.5, groups C1-C5): the Qt boundary of the user's per-model permission for application-validated agent tools.
//   C1  the pure projection over the stored provider and model (all five A1 states, the usable tuple, a missing provider, an unknown kind,
//       cloud, the fixed texts, nothing of the token in any new field)
//   C2  the REAL A1 service behind the controller command: refused before the service while the composition is not ready; exactly one
//       service write per command otherwise; the re-read roles and ONE catalogChanged; no other write path (price/metadata edits never touch
//       the permission); A -> B -> A, and no restore after a revoke
//   C3  refused / failed writes and read failures: fixed safe texts, no false success, no second write, a failed reload after a successful
//       write is a different outcome from "nothing was written", an older "admitted" never looks fresh
//   C4  the REAL ModelListModel and RunController maps (old contracts kept, the same projection in both, unknown is not "not admitted")
//   C5  the runtime getter (the one A2 value), and the REAL production BackendBridge (C2: the desktop opt-in: ready exactly when the build has the
//       real agent adapters; grant, revoke and the stored permission on its own database, no Run, no HTTP)
// Everything runs on in-memory repositories (a private counting double under the REAL ProviderCatalogService), a private BackendRuntime on its
// own temporary database, or a BackendBridge on its own temporary database. No network, no HTTP, no Run, no agent session, no owner path.
// Every check throws, so the group stays active under NDEBUG and its result fails the whole executable.

#include "../../test_support/OwnedTempDirectory.hpp"
#include "../../test_support/QtTestSupport.hpp"

#include <ai/application/catalog/AgentToolAdmission.hpp>
#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/backend/BackendRuntime.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/ModelAgentAdmissionProjection.hpp>
#include <ai/ui/ModelListModel.hpp>
#include <ai/ui/ProviderCatalogController.hpp>
#include <ai/ui/RunController.hpp>

#include <QCoreApplication>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace app = ai::application;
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

app::Provider provider(const char* kind = "local", const char* baseUrl = kLocalUrl, const char* id = "prov-1")
{
    app::Provider value;
    value.id = id;
    value.name = "Provider";
    value.kind = kind;
    value.baseUrl = baseUrl;
    value.enabled = true;
    value.createdAt = kT0;
    value.updatedAt = kT0;
    return value;
}

app::Model model(const char* apiModelId = "qwen3:8b", const char* id = "model-1", const char* providerId = "prov-1")
{
    app::Model value;
    value.id = id;
    value.providerId = providerId;
    value.apiModelId = apiModelId;
    value.displayName = "Qwen 3";
    value.contextWindowTokens = 32768;
    value.maxOutputTokens = 4096;
    value.enabled = true;
    value.createdAt = kT0;
    value.updatedAt = kT0;
    return value;
}

app::Model withToken(const app::Provider& stored, app::Model value)
{
    value.agentToolAdmission = must(app::buildAgentToolAdmissionToken(stored, value), "build the token");
    return value;
}

// ---- C1: the pure projection ---------------------------------------------------------------------------------------------------------
void requireProjection(const adm::Projection& p, const char* state, bool available, bool allowed, bool needsAdmission, bool canGrant, bool canRevoke,
    const QString& message, const char* what)
{
    const std::string label = std::string("C1 ") + what + ": ";
    require(p.state == QString::fromLatin1(state), label + "state is " + p.state.toStdString() + ", expected " + state);
    require(p.available == available && p.allowed == allowed && p.requiresAdmission == needsAdmission, label + "available/allowed/requires");
    require(p.canGrant == canGrant && p.canRevoke == canRevoke, label + "canGrant/canRevoke");
    require(p.message == message, label + "message is '" + p.message.toStdString() + "'");
}

void testTheProjectionJudgesEveryA1StateFromTheStoredTupleAndExposesNothingOfTheToken()
{
    const app::Provider local = provider();
    // not admitted: the empty value
    requireProjection(adm::project(&local, model()), "not_admitted", true, false, true, true, false, adm::textNotAdmitted(), "empty");
    // admitted: exactly the token of the stored tuple
    const app::Model granted = withToken(local, model());
    requireProjection(adm::project(&local, granted), "admitted", true, true, true, true, true, adm::textAdmitted(), "admitted");
    // binding changed: the identifier or the address moved after the permission was given; allowing again is possible
    app::Model idChanged = granted;
    idChanged.apiModelId = "qwen3:14b";
    requireProjection(adm::project(&local, idChanged), "binding_changed", true, false, true, true, true, adm::textBindingChanged(), "identifier changed");
    const app::Provider moved = provider("local", "http://127.0.0.1:18081/v1");
    requireProjection(adm::project(&moved, granted), "binding_changed", true, false, true, true, true, adm::textBindingChanged(), "address changed");
    // unrecognized: a stored value that is not a v1 token
    app::Model garbage = model();
    garbage.agentToolAdmission = "not-a-token";
    requireProjection(adm::project(&local, garbage), "unrecognized", true, false, true, true, true, adm::textUnrecognized(), "garbage");

    // openai_compatible is gated the same way
    const app::Provider compat = provider("openai_compatible", "http://localhost:18080/v1");
    requireProjection(adm::project(&compat, model()), "not_admitted", true, false, true, true, false, adm::textNotAdmitted(), "compatible, empty");
    requireProjection(adm::project(&compat, withToken(compat, model())), "admitted", true, true, true, true, true, adm::textAdmitted(),
        "compatible, admitted");

    // a tuple that cannot be used (a non-loopback address): the state is still the A1 decision, the reason is a fixed text, nothing can be granted
    const app::Provider legacy = provider("local", "http://example.com/v1");
    requireProjection(adm::project(&legacy, model()), "not_admitted", true, false, true, false, false, adm::textTupleUnusable(), "unusable, empty");
    requireProjection(adm::project(&legacy, granted), "binding_changed", true, false, true, false, true, adm::textTupleUnusable(),
        "unusable, stale value (it can still be cleared)");
    app::Model emptyApi = model("");
    requireProjection(adm::project(&local, emptyApi), "not_admitted", true, false, true, false, false, adm::textTupleUnusable(), "empty identifier");

    // cloud kinds need nothing; a leftover value can still be cleared, and nothing can be allowed
    const app::Provider cloud = provider("openai", "https://api.openai.com", "prov-c");
    requireProjection(adm::project(&cloud, model("gpt", "model-c", "prov-c")), "not_required", true, true, false, false, false, QString(), "cloud");
    app::Model leftover = model("gpt", "model-c", "prov-c");
    leftover.agentToolAdmission = granted.agentToolAdmission;
    requireProjection(adm::project(&cloud, leftover), "not_required", true, true, false, false, true, QString(), "cloud with a leftover value");

    // an unknown kind is neither allowed nor "not required"
    const app::Provider unknownKind = provider("mystery", "http://127.0.0.1:18080/v1");
    requireProjection(adm::project(&unknownKind, model()), "not_admitted", true, false, false, false, false, adm::textKindNotAvailable(), "unknown kind");
    requireProjection(adm::project(&unknownKind, granted), "unrecognized", true, false, false, false, true, adm::textKindNotAvailable(),
        "unknown kind with a value");

    // no provider context: nothing is judged, nothing can be granted, a stored value can still be cleared (the A1 revoke needs no provider)
    requireProjection(adm::project(nullptr, model()), "unavailable", false, false, false, false, false, adm::textUnavailable(), "no provider, empty");
    requireProjection(adm::project(nullptr, granted), "unavailable", false, false, false, false, true, adm::textUnavailable(), "no provider, a value");
    requireProjection(adm::project(std::vector<app::Provider> {cloud}, granted), "unavailable", false, false, false, false, true,
        adm::textUnavailable(), "the model's provider is not in the list");
    requireProjection(adm::project(std::vector<app::Provider> {cloud, local}, granted), "admitted", true, true, true, true, true,
        adm::textAdmitted(), "the provider is found by id");
    requireProjection(adm::unavailable(), "unavailable", false, false, false, false, false, adm::textUnavailable(), "unavailable()");

    // price, names, limits, enabled and the credential are not part of the decision
    app::Model edited = granted;
    edited.displayName = "Another <b>name</b> & more";
    edited.contextWindowTokens = 1;
    edited.maxOutputTokens = 2;
    edited.inputPriceMicrosPerMillionTokens = 999;
    edited.outputPriceMicrosPerMillionTokens = 888;
    edited.enabled = false;
    app::Provider renamed = local;
    renamed.name = "Renamed";
    renamed.enabled = false;
    renamed.credentialReference = "ref";
    require(adm::toMap(adm::project(&renamed, edited)) == adm::toMap(adm::project(&local, granted)), "C1: price/name/limits/enabled/credential do not move the map");

    // byte-sensitive identity (a NUL inside the identifier): the decision is the A1 one, not a second comparison made here
    app::Model nul = model();
    nul.apiModelId = std::string("q\0w", 3);
    const app::Model nulGranted = withToken(local, nul);
    require(adm::project(&local, nulGranted).state == "admitted", "C1: a NUL inside the identifier is admitted for exactly those bytes");
    app::Model nulOther = nulGranted;
    nulOther.apiModelId = std::string("q\0x", 3);
    require(adm::project(&local, nulOther).state == "binding_changed", "C1: another byte after the NUL is another tuple");

    // nothing of the stored value, its hash or its preimage reaches a new field: the map and all fixed texts
    const std::string token = granted.agentToolAdmission;
    const std::string hex = token.substr(token.find(':') + 1);
    QStringList everything;
    for (const adm::Projection& p : {adm::project(&local, granted), adm::project(&moved, granted), adm::project(&local, garbage),
             adm::project(&legacy, granted), adm::project(&unknownKind, granted)}) {
        const QVariantMap map = adm::toMap(p);
        for (auto it = map.constBegin(); it != map.constEnd(); ++it) everything << it.key() << it.value().toString();
    }
    everything << adm::textNotAdmitted() << adm::textAdmitted() << adm::textBindingChanged() << adm::textUnrecognized() << adm::textUnavailable()
               << adm::textTupleUnusable() << adm::textKindNotAvailable() << adm::textFeatureDisabled();
    const QString joined = everything.join(QLatin1Char('\n'));
    require(!joined.contains(QString::fromStdString(token)) && !joined.contains(QString::fromStdString(hex)) && !joined.contains(QStringLiteral("app_validated"))
            && !joined.contains(QStringLiteral("ai-orchestrator")) && !joined.contains(QStringLiteral("127.0.0.1")),
        "C1: no token, hash, preimage or address appears in any new field or text");

    // the literal English texts
    require(adm::textNotAdmitted() == "Agent tools are off for this model."
                && adm::textAdmitted() == "Agent tools allowed for this model. Tool arguments are checked by the app."
                && adm::textBindingChanged()
                    == "The model identifier or server address changed after you allowed agent tools. Review and allow again."
                && adm::textUnrecognized() == "The saved agent setting is not recognized. Review and allow again, or clear it."
                && adm::textUnavailable() == "Agent tool permission is unavailable. Refresh the catalog."
                && adm::textTupleUnusable()
                    == "The server address or model identifier cannot be used for agent runs. Check the provider settings."
                && adm::textKindNotAvailable() == "Agent tools are not available for this provider kind."
                && adm::textFeatureDisabled() == "Local agent runs are not enabled in this build.",
        "C1: the fixed English texts");
}

// ---- the catalog rig: the REAL A1 service over in-memory repositories and a private counting double ---------------------------------------
class CountingModels final : public app::IModelRepository {
public:
    explicit CountingModels(const app::IProviderRepository& providers)
        : inner(providers)
    {
    }

    app::InMemoryModelRepository inner;
    int grants {0};
    int revokes {0};
    mutable int lists {0};
    std::optional<ai::common::Error> grantFailure;
    std::optional<ai::common::Error> listFailure;
    // set to a failure: after the NEXT successful grant the catalog read fails (the write happened, the reload does not)
    std::optional<ai::common::Error> listFailureAfterGrant;
    std::function<void()> beforeGrant;
    // storage that holds a value the real repository would refuse to write (a malformed one): applied on every read, cleared by a revoke
    std::map<app::ModelId, std::string> forcedValue;

    ai::common::Result<app::Model> insert(app::Model value) override { return inner.insert(std::move(value)); }
    ai::common::Result<app::Model> update(app::Model value) override { return inner.update(std::move(value)); }
    [[nodiscard]] ai::common::Result<std::optional<app::Model>> findById(const app::ModelId& id) const override
    {
        auto found = inner.findById(id);
        if (found.success() && found.value().has_value()) {
            const auto forced = forcedValue.find(id);
            if (forced != forcedValue.end()) found.value()->agentToolAdmission = forced->second;
        }
        return found;
    }
    [[nodiscard]] ai::common::Result<std::vector<app::Model>> listAll(const std::optional<app::ProviderId>& providerId = std::nullopt) const override
    {
        ++lists;
        if (listFailure) return ai::common::Result<std::vector<app::Model>>::failure(*listFailure);
        auto all = inner.listAll(providerId);
        if (all.success()) {
            for (auto& value : all.value()) {
                const auto forced = forcedValue.find(value.id);
                if (forced != forcedValue.end()) value.agentToolAdmission = forced->second;
            }
        }
        return all;
    }
    ai::common::Result<void> setDefaultModel(const app::ProviderId& providerId, const app::ModelId& modelId) override
    {
        return inner.setDefaultModel(providerId, modelId);
    }
    ai::common::Result<void> remove(const app::ModelId& id) override { return inner.remove(id); }
    ai::common::Result<void> grantAgentToolAdmission(const app::AgentToolAdmissionGrant& grant) override
    {
        ++grants;
        if (beforeGrant) beforeGrant();
        if (grantFailure) return ai::common::Result<void>::failure(*grantFailure);
        auto result = inner.grantAgentToolAdmission(grant);
        if (result.success()) {
            forcedValue.erase(grant.modelId);
            if (listFailureAfterGrant) listFailure = listFailureAfterGrant;
        }
        return result;
    }
    ai::common::Result<void> revokeAgentToolAdmission(const app::ModelId& id) override
    {
        ++revokes;
        forcedValue.erase(id);
        return inner.revokeAgentToolAdmission(id);
    }
};

struct Rig {
    app::InMemoryProviderRepository providers;
    CountingModels models {providers};
    app::ProviderCatalogService service {providers, models};
    std::unique_ptr<ProviderCatalogController> controller;
    QObject listener;
    std::string providerId;
    std::string modelId;
    int catalogChanged {0};
    std::vector<std::pair<QString, QString>> failures;

    explicit Rig(bool available, const char* kind = "local", const char* baseUrl = kLocalUrl, const char* apiModelId = "qwen3:8b")
    {
        providerId = must(service.createProvider({"Provider", kind, baseUrl, true, std::nullopt}), "create the provider");
        modelId = addModel(providerId, apiModelId, "Qwen 3");
        controller = std::make_unique<ProviderCatalogController>(service, available);
        QObject::connect(controller.get(), &ProviderCatalogController::catalogChanged, &listener, [this] { ++catalogChanged; });
        QObject::connect(controller.get(), &ProviderCatalogController::operationFailed, &listener,
            [this](const QString& code, const QString& message) { failures.emplace_back(code, message); });
    }

    std::string addModel(const std::string& forProvider, const char* apiModelId, const char* displayName)
    {
        app::CreateModelRequest request;
        request.providerId = forProvider;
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
    [[nodiscard]] QVariant role(const std::string& id, int roleId) const
    {
        const int row = rowOf(id);
        if (row < 0) throw std::runtime_error("the model is not in the list");
        return controller->models()->data(controller->models()->index(row, 0), roleId);
    }
    [[nodiscard]] QString state(const std::string& id) const { return role(id, ModelListModel::AgentToolAdmissionStateRole).toString(); }
    [[nodiscard]] std::string stored(const std::string& id) const
    {
        const auto found = must(models.inner.findById(id), "read the stored model");
        if (!found) throw std::runtime_error("the model vanished");
        return found->agentToolAdmission;
    }
};

void requireRoles(const Rig& rig, const std::string& id, const char* state, bool allowed, bool grantable, bool revocable, const std::string& what)
{
    require(rig.state(id) == QString::fromLatin1(state), what + ": state is " + rig.state(id).toStdString() + ", expected " + state);
    require(rig.role(id, ModelListModel::AgentToolAdmissionAllowedRole).toBool() == allowed
                && rig.role(id, ModelListModel::AgentToolAdmissionCanGrantRole).toBool() == grantable
                && rig.role(id, ModelListModel::AgentToolAdmissionCanRevokeRole).toBool() == revocable,
        what + ": allowed/canGrant/canRevoke");
}

// ---- C2: the command, the one service write, the re-read roles ---------------------------------------------------------------------------
void testTheCommandIsRefusedBeforeTheServiceWhileTheCompositionIsNotReady()
{
    Rig rig(false);
    require(!rig.controller->agentAdmissionAvailable(), "C2: the default availability is false");
    // the default constructor is the same
    ProviderCatalogController plain(rig.service);
    require(!plain.agentAdmissionAvailable(), "C2: the old constructor means not available");
    const int listsBefore = rig.models.lists;
    require(!rig.controller->setModelAgentToolAdmission(QString::fromStdString(rig.modelId), true), "C2: the grant is refused");
    require(!rig.controller->setModelAgentToolAdmission(QString::fromStdString(rig.modelId), false), "C2: the revoke is refused");
    require(rig.models.grants == 0 && rig.models.revokes == 0, "C2: no service write happened");
    require(rig.models.lists == listsBefore && rig.catalogChanged == 0, "C2: no reload and no catalogChanged");
    require(rig.failures.size() == 2 && rig.failures[0].first == "agent_admission.unavailable"
                && rig.failures[0].second == "Local agent runs are not enabled in this build.",
        "C2: the fixed code and text, once per command");
    require(rig.controller->lastError() == "Local agent runs are not enabled in this build.", "C2: lastError carries the text");
    requireRoles(rig, rig.modelId, "not_admitted", false, true, false, "C2: the read model is untouched");
    require(rig.stored(rig.modelId).empty(), "C2: nothing stored");
}

void testAGrantAndARevokeAreOneServiceWriteEachAndOnlyTheRereadRolesChange()
{
    Rig rig(true);
    const QString id = QString::fromStdString(rig.modelId);
    requireRoles(rig, rig.modelId, "not_admitted", false, true, false, "C2: before");

    require(rig.controller->setModelAgentToolAdmission(id, true), "C2: the grant succeeds");
    require(rig.models.grants == 1 && rig.models.revokes == 0, "C2: exactly one service grant");
    require(rig.catalogChanged == 1 && rig.failures.empty() && rig.controller->lastError().isEmpty(), "C2: ONE catalogChanged, no failure");
    requireRoles(rig, rig.modelId, "admitted", true, true, true, "C2: after the grant");
    require(rig.role(rig.modelId, ModelListModel::AgentToolAdmissionMessageRole).toString() == adm::textAdmitted(), "C2: the admitted text");
    require(!rig.stored(rig.modelId).empty(), "C2: the Backend stored the permission");

    // another write path never touches the permission: pricing, the full model edit, the enabled flag
    require(rig.controller->updateModelPricing(id, 111, 222, 0, 0), "C2: pricing");
    require(rig.controller->updateModel(id, "qwen3:8b", "Renamed", 16384, 2048, 5, 6), "C2: the metadata edit");
    require(rig.controller->setModelEnabled(id, false) && rig.controller->setModelEnabled(id, true), "C2: enabled");
    require(rig.models.grants == 1 && rig.models.revokes == 0, "C2: no other write path wrote the permission");
    requireRoles(rig, rig.modelId, "admitted", true, true, true, "C2: price/metadata edits keep it");

    // A -> B -> A: the permission belongs to the tuple
    require(rig.controller->updateModel(id, "qwen3:14b", "Renamed", 16384, 2048, 5, 6), "C2: identifier B");
    requireRoles(rig, rig.modelId, "binding_changed", false, true, true, "C2: B is a different tuple");
    require(rig.controller->updateModel(id, "qwen3:8b", "Renamed", 16384, 2048, 5, 6), "C2: back to A");
    requireRoles(rig, rig.modelId, "admitted", true, true, true, "C2: A again matches the same permission");

    // the revoke: one write, and nothing restores it afterwards
    const int changed = rig.catalogChanged;
    require(rig.controller->setModelAgentToolAdmission(id, false), "C2: the revoke succeeds");
    require(rig.models.grants == 1 && rig.models.revokes == 1 && rig.catalogChanged == changed + 1, "C2: exactly one service revoke, one catalogChanged");
    requireRoles(rig, rig.modelId, "not_admitted", false, true, false, "C2: after the revoke");
    require(rig.stored(rig.modelId).empty(), "C2: cleared in storage");
    require(rig.controller->updateModel(id, "qwen3:14b", "Renamed", 16384, 2048, 5, 6)
                && rig.controller->updateModel(id, "qwen3:8b", "Renamed", 16384, 2048, 5, 6),
        "C2: B and back to A after the revoke");
    requireRoles(rig, rig.modelId, "not_admitted", false, true, false, "C2: nothing restores a revoked permission");
    require(rig.models.grants == 1 && rig.failures.empty(), "C2: still one grant, no failure");
}

void testACloudModelCannotBeAllowedAndALeftoverCanBeCleared()
{
    Rig rig(true, "openai", "https://api.openai.com", "gpt-x");
    const QString id = QString::fromStdString(rig.modelId);
    requireRoles(rig, rig.modelId, "not_required", true, false, false, "C2: cloud");
    require(!rig.controller->setModelAgentToolAdmission(id, true), "C2: a cloud grant is refused by the service");
    require(rig.failures.size() == 1 && rig.failures[0].first == "agent_admission.not_applicable"
                && rig.failures[0].second == "Agent tool permission is not needed for this provider.",
        "C2: not_applicable with a fixed text");
    require(rig.models.grants == 0 && rig.stored(rig.modelId).empty(), "C2: nothing written");
    // a leftover value in storage is shown as clearable and the explicit clear reaches the service
    rig.models.forcedValue[rig.modelId] = "app_validated.v1:" + std::string(64, 'a');
    rig.controller->refresh();
    requireRoles(rig, rig.modelId, "not_required", true, false, true, "C2: a leftover can be cleared");
    require(rig.controller->setModelAgentToolAdmission(id, false), "C2: the leftover is cleared");
    require(rig.models.revokes == 1, "C2: one service revoke");
    requireRoles(rig, rig.modelId, "not_required", true, false, false, "C2: the leftover is gone");
}

// ---- C3: refusals, failures and read errors ----------------------------------------------------------------------------------------------
void testRefusedAndFailedWritesNeverShowAnAdmittedStateOrRepeatAWrite()
{
    Rig rig(true);
    const QString id = QString::fromStdString(rig.modelId);

    // a missing model: fixed text, no write
    require(!rig.controller->setModelAgentToolAdmission(QStringLiteral("no-such-model"), true), "C3: a missing model");
    require(rig.failures.back().first == "model.not_found" && rig.failures.back().second == "Model not found" && rig.models.grants == 0,
        "C3: model.not_found, no write");
    // the same for a revoke of a missing model (the service answers model.not_found through the repository)
    require(!rig.controller->setModelAgentToolAdmission(QStringLiteral("no-such-model"), false), "C3: a missing model, revoke");
    require(rig.failures.back().first == "model.not_found", "C3: model.not_found on revoke");

    // a conflict: the stored identifier changes between the service's read and its write; nothing is retried or substituted
    rig.failures.clear();
    rig.models.beforeGrant = [&rig] {
        auto current = must(rig.models.inner.findById(rig.modelId), "read");
        current->apiModelId = "concurrent-edit";
        must(rig.models.inner.update(*current), "concurrent update");
    };
    require(!rig.controller->setModelAgentToolAdmission(id, true), "C3: the conflict is a failure");
    rig.models.beforeGrant = nullptr;
    require(rig.models.grants == 1, "C3: ONE attempt, no retry");
    require(rig.failures.size() == 1 && rig.failures[0].first == "agent_admission.conflict"
                && rig.failures[0].second == "The model or server changed while saving. Review the settings and try again.",
        "C3: the conflict text, once");
    require(rig.stored(rig.modelId).empty(), "C3: nothing was written");
    requireRoles(rig, rig.modelId, "not_admitted", false, true, false, "C3: no optimistic state");

    // a generic storage failure: a fixed text that carries nothing of the error
    rig.failures.clear();
    rig.models.grantFailure = ai::common::Error {"storage.boom", "SECRET-DETAIL token app_validated.v1:00 C:\\secret\\path"};
    require(!rig.controller->setModelAgentToolAdmission(id, true), "C3: a storage failure");
    rig.models.grantFailure.reset();
    require(rig.failures.size() == 1 && rig.failures[0].first == "storage.boom" && rig.failures[0].second == "Could not save agent tool permission."
                && !rig.controller->lastError().contains(QStringLiteral("SECRET")),
        "C3: the code is kept for diagnostics, the text is fixed and safe");
    require(rig.models.grants == 2 && rig.stored(rig.modelId).empty(), "C3: still no retry, nothing stored");

    // the address cannot be used: refused by the service before any write
    Rig legacy(true);
    must(legacy.providers.insert(provider("local", "http://example.com/v1", "prov-legacy")), "legacy provider");
    must(legacy.models.inner.insert(model("q", "model-legacy", "prov-legacy")), "legacy model");
    legacy.controller->refresh();
    require(!legacy.controller->setModelAgentToolAdmission(QStringLiteral("model-legacy"), true), "C3: an unusable address");
    require(legacy.failures.back().first == "agent_admission.identity_invalid"
                && legacy.failures.back().second == "The server address or model identifier cannot be used for agent runs. Check the provider settings."
                && legacy.models.grants == 0,
        "C3: identity_invalid, fixed text, no write");
    require(legacy.role("model-legacy", ModelListModel::AgentToolAdmissionCanGrantRole).toBool() == false, "C3: the list says it cannot be granted");

    // the write happened but the reload fails: a DIFFERENT outcome from "nothing was written", reported once, and never as success
    Rig reload(true);
    const QString reloadId = QString::fromStdString(reload.modelId);
    reload.models.listFailureAfterGrant = ai::common::Error {"db.down", "DETAIL-THAT-MUST-NOT-APPEAR"};
    const int changedBefore = reload.catalogChanged;
    require(!reload.controller->setModelAgentToolAdmission(reloadId, true), "C3: false when the reload failed");
    require(reload.failures.size() == 1 && reload.failures[0].first == "agent_admission.reload_failed"
                && reload.failures[0].second == "Permission was saved, but the catalog could not be reloaded. Refresh before changing it again.",
        "C3: exactly one failure: reload_failed with its text");
    require(!reload.stored(reload.modelId).empty(), "C3: the permission WAS durably written");
    require(reload.models.grants == 1 && reload.catalogChanged == changedBefore, "C3: no second write, no catalogChanged");
    requireRoles(reload, reload.modelId, "unavailable", false, false, false, "C3: every admission role is unavailable after a failed reload");
    require(!reload.role(reload.modelId, ModelListModel::AgentToolAdmissionStateAvailableRole).toBool(), "C3: the state is not available");
    // nothing repeats on its own; an explicit refresh after recovery restores the true state
    const int listsAfter = reload.models.lists;
    ai::ui::test_support::pumpOneEventCycle();
    require(reload.models.lists == listsAfter, "C3: no automatic refresh");
    reload.models.listFailure.reset();
    reload.models.listFailureAfterGrant.reset();
    reload.controller->refresh();
    requireRoles(reload, reload.modelId, "admitted", true, true, true, "C3: the explicit refresh shows what was saved");

    // a read error after an earlier success: the older "admitted" must not look fresh, and QML is told
    Rig stale(true);
    require(stale.controller->setModelAgentToolAdmission(QString::fromStdString(stale.modelId), true), "C3: seed an admitted model");
    requireRoles(stale, stale.modelId, "admitted", true, true, true, "C3: admitted");
    int dataChanged = 0;
    QObject::connect(stale.controller->models(), &QAbstractItemModel::dataChanged, &stale.listener,
        [&](const QModelIndex&, const QModelIndex&, const QList<int>& roles) {
            if (roles.contains(ModelListModel::AgentToolAdmissionStateRole)) ++dataChanged;
        });
    stale.failures.clear();
    stale.models.listFailure = ai::common::Error {"db.down", "detail"};
    stale.controller->refresh();
    require(stale.failures.size() == 1 && stale.failures[0].first == "db.down", "C3: the read error is reported once");
    requireRoles(stale, stale.modelId, "unavailable", false, false, false, "C3: the older admitted is not shown as fresh");
    require(dataChanged == 1, "C3: QML was told through dataChanged");
    require(stale.role(stale.modelId, ModelListModel::DisplayNameRole).toString() == "Qwen 3", "C3: the metadata roles are left as they were");
    stale.models.listFailure.reset();
    stale.controller->refresh();
    requireRoles(stale, stale.modelId, "admitted", true, true, true, "C3: the next successful read replaces it all");

    // a list error before any snapshot: no rows, and nothing pretends to be "not admitted"
    Rig early(true);
    early.models.listFailure = ai::common::Error {"db.down", "detail"};
    ProviderCatalogController blind(early.service, true);
    require(blind.models()->rowCount() == 0, "C3: no snapshot, no rows");
}

// ---- C4: the real ModelListModel and RunController ---------------------------------------------------------------------------------------
// The directory is OWNED (exclusively created, deleted only as its own leaf, an observable cleanup fault in the shared sink - see
// OwnedTempDirectory.hpp). It is declared BEFORE the runtime / bridge that use it, so it is cleaned after them; the runner below turns a
// cleanup fault of any case into a failure of the whole group.
struct TempWorkspace {
    ai::ui::test_support::OwnedTempDirectory directory {"aio-admission-"};
    fs::path databasePath = directory.file("state/orchestrator.sqlite");
    [[nodiscard]] fs::path databaseNamed(const char* name) const { return directory.file(std::string("state/") + name); }
    [[nodiscard]] QString databasePathQt() const { return QString::fromStdWString(databasePath.wstring()); }
};

void testTheModelListKeepsItsOldContractAndTheLegacyReplaceIsUnavailable()
{
    ModelListModel list;
    const auto roles = list.roleNames();
    // old ids did not move; the seven new ones are appended in order
    require(ModelListModel::ModelIdRole == Qt::UserRole + 1 && ModelListModel::LongContextCacheWriteOneHourPriceMicrosRole == Qt::UserRole + 22,
        "C4: the old role ids did not move");
    const int firstNew = static_cast<int>(ModelListModel::AgentToolAdmissionStateRole);
    require(firstNew == Qt::UserRole + 23 && ModelListModel::AgentToolAdmissionStateAvailableRole == firstNew + 6, "C4: seven roles appended at the end");
    for (const char* name : {"modelId", "providerId", "apiModelId", "displayName", "enabled", "isDefault", "longContextCacheWriteOneHourPriceMicros",
             "agentToolAdmissionState", "agentToolAdmissionAllowed", "agentToolAdmissionRequired", "agentToolAdmissionCanGrant",
             "agentToolAdmissionCanRevoke", "agentToolAdmissionMessage", "agentToolAdmissionStateAvailable"}) {
        require(roles.key(name, -1) != -1, std::string("C4: role ") + name);
    }

    const app::Provider local = provider();
    app::Model granted = withToken(local, model());
    list.replace({granted, model("other", "model-2")}, {local});
    require(list.rowCount() == 2, "C4: two rows");
    require(list.data(list.index(0), ModelListModel::DisplayNameRole).toString() == "Qwen 3"
                && list.data(list.index(0), ModelListModel::ApiModelIdRole).toString() == "qwen3:8b",
        "C4: the metadata roles");
    require(list.data(list.index(0), ModelListModel::AgentToolAdmissionStateRole).toString() == "admitted"
                && list.data(list.index(1), ModelListModel::AgentToolAdmissionStateRole).toString() == "not_admitted",
        "C4: the projection of the provider snapshot");
    // the old single-argument replace: metadata works, the permission cannot be judged (unknown is not "not admitted")
    list.replace({granted});
    require(list.data(list.index(0), ModelListModel::DisplayNameRole).toString() == "Qwen 3", "C4: legacy replace keeps the metadata");
    require(list.data(list.index(0), ModelListModel::AgentToolAdmissionStateRole).toString() == "unavailable"
                && !list.data(list.index(0), ModelListModel::AgentToolAdmissionStateAvailableRole).toBool()
                && !list.data(list.index(0), ModelListModel::AgentToolAdmissionCanGrantRole).toBool()
                && list.data(list.index(0), ModelListModel::AgentToolAdmissionCanRevokeRole).toBool(),
        "C4: legacy replace: unavailable, nothing to grant, the stored value can be cleared");
    require(!list.data(list.index(5), ModelListModel::AgentToolAdmissionStateRole).isValid(), "C4: an invalid row has no value");
}

void testTheRunControllerChoicesCarryTheSameProjectionAndKeepTheirOldContract()
{
    TempWorkspace workspace;
    ai::backend::BackendRuntime runtime({workspace.databasePath});
    require(runtime.storageAvailable(), "C4: a private runtime on its own database");
    Rig rig(true);
    const std::string compatId = must(rig.service.createProvider({"Compat", "openai_compatible", "http://localhost:18081/v1", true, std::nullopt}), "provider");
    const std::string compatModel = rig.addModel(compatId, "m-compat", "Compat model");
    const std::string cloudProvider = must(rig.service.createProvider({"Cloud", "openai", "https://api.openai.com", true, std::nullopt}), "cloud");
    const std::string cloudModel = rig.addModel(cloudProvider, "gpt-x", "Cloud model");
    mustVoid(rig.service.setModelAgentToolAdmission(rig.modelId, true), "grant the first model");

    RunController runs(runtime.orchestrationService(), runtime.artifactService(), rig.service,
        runtime.manifestVerificationManualHandoffReadModelService(), true);
    const auto settled = [&] { return !runs.agentChoicesLoading(); };
    require(ai::ui::test_support::waitForCondition("choices loaded", settled, 15s), "C4: the choices load");

    const auto choiceOf = [&](const std::string& id) {
        for (const QVariant& entry : runs.agentChoices()) {
            if (entry.toMap().value("modelId").toString().toStdString() == id) return entry.toMap();
        }
        throw std::runtime_error("C4: the choice is missing: " + id);
    };
    require(runs.agentChoices().size() == 3, "C4: local models are not hidden: three choices");
    const QVariantMap first = choiceOf(rig.modelId);
    require(first.value("providerId").toString().toStdString() == rig.providerId && first.value("providerName").toString() == "Provider"
                && first.value("modelName").toString() == "Qwen 3" && first.value("label").toString() == QStringLiteral("Provider · Qwen 3"),
        "C4: the old keys and the label are unchanged");
    require(first.value("agentToolAdmissionState").toString() == "admitted" && first.value("agentToolAdmissionAllowed").toBool()
                && first.value("agentToolAdmissionRequired").toBool() && first.value("agentToolAdmissionCanGrant").toBool()
                && first.value("agentToolAdmissionCanRevoke").toBool() && first.value("agentToolAdmissionStateAvailable").toBool()
                && first.value("agentToolAdmissionMessage").toString() == adm::textAdmitted() && first.value("agentAdmissionAvailable").toBool(),
        "C4: the granted local model");
    require(choiceOf(compatModel).value("agentToolAdmissionState").toString() == "not_admitted", "C4: another local model is not admitted");
    const QVariantMap cloud = choiceOf(cloudModel);
    require(cloud.value("agentToolAdmissionState").toString() == "not_required" && !cloud.value("agentToolAdmissionRequired").toBool(),
        "C4: a cloud model is not required");
    // the same projection as the model list
    {
        const auto providers = must(rig.service.listProviders(), "list providers");
        const auto models = must(rig.service.listModels(), "list models");
        for (const auto& stored : models) {
            const QVariantMap expected = adm::toMap(adm::project(providers, stored));
            const QVariantMap actual = choiceOf(stored.id);
            require(actual.value("agentToolAdmissionState") == expected.value("state") && actual.value("agentToolAdmissionCanGrant") == expected.value("canGrant")
                        && actual.value("agentToolAdmissionCanRevoke") == expected.value("canRevoke")
                        && actual.value("agentToolAdmissionMessage") == expected.value("message"),
                "C4: the choice equals the pure projection of the same snapshot");
        }
    }

    // a fresh change in the catalog changes exactly the admission fields of that model
    int changed = 0;
    QObject listener;
    QObject::connect(&runs, &RunController::agentChoicesChanged, &listener, [&] { ++changed; });
    mustVoid(rig.service.setModelAgentToolAdmission(rig.modelId, false), "revoke");
    runs.refreshAgentChoices();
    require(ai::ui::test_support::waitForCondition("revoked choice", [&] { return choiceOf(rig.modelId).value("agentToolAdmissionState") == "not_admitted"; }, 15s),
        "C4: the revoke is visible in the choice");
    require(changed >= 1 && choiceOf(rig.modelId).value("label").toString() == QStringLiteral("Provider · Qwen 3") && runs.agentChoices().size() == 3,
        "C4: only the permission changed, the list and the label did not");

    // an unreadable catalog: the old choices may stay, but an old state never looks fresh and is not "not admitted"
    mustVoid(rig.service.setModelAgentToolAdmission(rig.modelId, true), "grant again");
    runs.refreshAgentChoices();
    require(ai::ui::test_support::waitForCondition("granted choice", [&] { return choiceOf(rig.modelId).value("agentToolAdmissionState") == "admitted"; }, 15s),
        "C4: the grant is visible");
    changed = 0;
    rig.models.listFailure = ai::common::Error {"db.down", "detail"};
    runs.refreshAgentChoices();
    require(ai::ui::test_support::waitForCondition("stale choice", [&] { return choiceOf(rig.modelId).value("agentToolAdmissionState") == "unavailable"; }, 15s),
        "C4: a failed read marks every choice unavailable");
    const QVariantMap stale = choiceOf(rig.modelId);
    require(!stale.value("agentToolAdmissionStateAvailable").toBool() && !stale.value("agentToolAdmissionCanGrant").toBool()
                && stale.value("agentToolAdmissionState").toString() != "not_admitted" && stale.value("modelName").toString() == "Qwen 3" && changed >= 1,
        "C4: unknown is not 'not admitted', the other fields stay, agentChoicesChanged fired");
    rig.models.listFailure.reset();
    runs.refreshAgentChoices();
    require(ai::ui::test_support::waitForCondition("recovered choice", [&] { return choiceOf(rig.modelId).value("agentToolAdmissionState") == "admitted"; }, 15s),
        "C4: the next successful load replaces it");
    // a controller built the old way carries the readiness false in every choice
    RunController off(runtime.orchestrationService(), runtime.artifactService(), rig.service, runtime.manifestVerificationManualHandoffReadModelService());
    require(ai::ui::test_support::waitForCondition("off controller", [&] { return !off.agentChoicesLoading(); }, 15s), "C4: the old constructor loads");
    require(!off.agentChoices().isEmpty() && !off.agentChoices().front().toMap().value("agentAdmissionAvailable").toBool(), "C4: readiness false");
}

// ---- C5 (and C2 of the desktop opt-in): the runtime getter and the REAL production composition of the bridge ------------------------------
QVariantMap choiceOf(BackendBridge& bridge, const QString& modelId)
{
    for (const QVariant& entry : bridge.runController().agentChoices()) {
        const QVariantMap choice = entry.toMap();
        if (choice.value("modelId").toString() == modelId) return choice;
    }
    return {};
}

// Re-reads the Run choices and waits (bounded) until `predicate` holds for the choice of `modelId`.
template<typename Predicate>
void awaitChoice(BackendBridge& bridge, const QString& modelId, const char* what, Predicate predicate)
{
    bridge.runController().refreshAgentChoices();
    require(ai::ui::test_support::waitForCondition(what, [&] { return !bridge.runController().agentChoicesLoading() && predicate(choiceOf(bridge, modelId)); }, 15s),
        std::string("C5: ") + what);
}

QVariant modelRole(ProviderCatalogController& catalog, const QString& modelId, const char* roleName)
{
    QAbstractItemModel* list = catalog.models();
    const QHash<int, QByteArray> names = list->roleNames();
    int role = -1;
    for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
        if (it.value() == roleName) role = it.key();
    }
    if (role < 0) throw std::runtime_error(std::string("C5: no role ") + roleName);
    for (int row = 0; row < list->rowCount(); ++row) {
        if (list->data(list->index(row, 0), ModelListModel::ModelIdRole).toString() == modelId) return list->data(list->index(row, 0), role);
    }
    throw std::runtime_error("C5: the model is not in the read model");
}

// What the permission commands must never touch: identity, name, default, the two flat prices and the price declaration.
QVariantList untouched(ProviderCatalogController& catalog, const QString& modelId)
{
    QVariantList values;
    for (const char* role : {"apiModelId", "displayName", "isDefault", "inputPriceMicros", "outputPriceMicros", "priceMode", "priceDeclaredFree"}) {
        values << modelRole(catalog, modelId, role);
    }
    return values;
}

void testTheRuntimeGetterIsTheSingleA2ValueAndTheDesktopBridgeFollowsTheBuild()
{
    // The expected value is the COMPILE predicate of this test target, never the getter that is being checked.
#if defined(AIO_TEST_REAL_AGENT_SESSIONS)
    constexpr bool kRealSessions = true;
#else
    constexpr bool kRealSessions = false;
#endif
    TempWorkspace workspace;
    int index = 0;
    for (const bool tools : {false, true}) {
        for (const bool validated : {false, true}) {
            ai::backend::BackendRuntimeConfig config {workspace.databaseNamed(("c5-" + std::to_string(++index) + ".sqlite").c_str())};
            config.enableAgentToolExecution = tools;
            config.enableLocalApplicationValidatedAgentSessions = validated;
            ai::backend::BackendRuntime runtime(std::move(config));
            const bool expected = kRealSessions && tools && validated;
            require(runtime.agentAdmissionAvailable() == expected,
                std::string("C5: tools=") + (tools ? "1" : "0") + " validated=" + (validated ? "1" : "0") + " expected " + (expected ? "true" : "false"));
        }
    }

    // C2: the production composition of the bridge (the desktop opt-in is in its BackendRuntimeConfig): it follows the real-adapter predicate of
    // the build, reaches the property, the getter, the catalog controller and the Run choices, and by itself admits, declares or enables nothing.
    QString localModel;
    QString compatModel;
    QString cloudModel;
    QVariantList localBefore;
    QVariantList cloudBefore;
    {
        auto bridge = std::make_unique<BackendBridge>(workspace.databasePathQt());
        ProviderCatalogController& catalog = bridge->providerCatalogController();
        require(bridge->storageAvailable(), "C5: the bridge has its own storage");
        require(bridge->agentAdmissionAvailable() == kRealSessions && bridge->property("agentAdmissionAvailable").toBool() == kRealSessions
                    && catalog.agentAdmissionAvailable() == kRealSessions && catalog.property("agentAdmissionAvailable").toBool() == kRealSessions,
            std::string("C5: the production bridge, its property and its catalog controller say ") + (kRealSessions ? "ready" : "not ready"));
        const QString localProvider = catalog.createProvider(QStringLiteral("Local"), QStringLiteral("local"), QString::fromUtf8(kLocalUrl));
        const QString compatProvider = catalog.createProvider(QStringLiteral("Compat"), QStringLiteral("openai_compatible"), QStringLiteral("http://localhost:18081/v1"));
        const QString cloudProvider = catalog.createProvider(QStringLiteral("Cloud"), QStringLiteral("openai"), QStringLiteral("https://api.openai.com"));
        require(!localProvider.isEmpty() && !compatProvider.isEmpty() && !cloudProvider.isEmpty(), "C5: three providers on the bridge");
        localModel = catalog.createModel(localProvider, QStringLiteral("qwen3:8b"), QStringLiteral("Qwen"), 32768, 4096, 0, 0);
        compatModel = catalog.createModel(compatProvider, QStringLiteral("m-compat"), QStringLiteral("Compat model"), 32768, 4096, 0, 0);
        cloudModel = catalog.createModel(cloudProvider, QStringLiteral("gpt-x"), QStringLiteral("Cloud model"), 128000, 8192, 1'000'000, 2'000'000);
        require(!localModel.isEmpty() && !compatModel.isEmpty() && !cloudModel.isEmpty(), "C5: three models on the bridge");

        // before any grant: every local model is "not admitted", nothing is declared free or priced by the flag, the cloud model needs nothing
        for (const QString& id : {localModel, compatModel}) {
            awaitChoice(*bridge, id, "choice of a local model", [&](const QVariantMap& choice) { return !choice.isEmpty(); });
            const QVariantMap choice = choiceOf(*bridge, id);
            require(choice.value("agentAdmissionAvailable").toBool() == kRealSessions && choice.value("agentToolAdmissionState").toString() == "not_admitted"
                        && choice.value("agentToolAdmissionRequired").toBool() && !choice.value("agentToolAdmissionAllowed").toBool(),
                "C5: a local model carries the readiness of the build and is not admitted before any grant");
            require(modelRole(catalog, id, "priceMode").toString() == "unknown" && !modelRole(catalog, id, "priceDeclaredFree").toBool(),
                "C5: the flag declared no price");
        }
        awaitChoice(*bridge, cloudModel, "choice of the cloud model", [&](const QVariantMap& choice) { return !choice.isEmpty(); });
        {
            const QVariantMap choice = choiceOf(*bridge, cloudModel);
            require(choice.value("agentToolAdmissionState").toString() == "not_required" && !choice.value("agentToolAdmissionRequired").toBool(),
                "C5: a cloud model never needs the local permission");
        }
        localBefore = untouched(catalog, localModel);
        cloudBefore = untouched(catalog, cloudModel);

        int changed = 0;
        std::vector<QString> codes;
        QObject listener;
        QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, &listener, [&] { ++changed; });
        QObject::connect(&catalog, &ProviderCatalogController::operationFailed, &listener, [&](const QString& code, const QString&) { codes.push_back(code); });
        if (kRealSessions) {
            // a cloud grant is refused by the service (nothing written); the explicit grant of a local model is one command
            require(!catalog.setModelAgentToolAdmission(cloudModel, true) && codes.size() == 1 && codes[0] == "agent_admission.not_applicable" && changed == 0,
                "C5: a cloud model cannot be allowed");
            require(untouched(catalog, cloudModel) == cloudBefore, "C5: the refusal changed nothing of the cloud model, not its price");
            require(catalog.setModelAgentToolAdmission(localModel, true), "C5: the explicit grant of a local model");
            require(changed == 1 && codes.size() == 1, "C5: ONE catalogChanged for the grant, no new failure");
            awaitChoice(*bridge, localModel, "the grant reaches the choice", [&](const QVariantMap& choice) { return choice.value("agentToolAdmissionState").toString() == "admitted"; });
            require(modelRole(catalog, localModel, "agentToolAdmissionState").toString() == "admitted"
                        && modelRole(catalog, compatModel, "agentToolAdmissionState").toString() == "not_admitted",
                "C5: only the model that was granted is admitted");
            require(untouched(catalog, localModel) == localBefore, "C5: the grant changed no identity, name, default, price or declaration");
        } else {
            // a build without the real adapters keeps the old refusal (this branch is compiled only there)
            require(!catalog.setModelAgentToolAdmission(localModel, true) && codes.size() == 1 && codes[0] == "agent_admission.unavailable" && changed == 0,
                "C5: not ready: the grant is refused with the fixed code");
        }
    }   // the first bridge and its runtime are gone: a new one reads the stored state

    if (kRealSessions) {
        auto bridge = std::make_unique<BackendBridge>(workspace.databasePathQt());
        ProviderCatalogController& catalog = bridge->providerCatalogController();
        require(bridge->storageAvailable() && bridge->agentAdmissionAvailable() == kRealSessions, "C5: the second bridge, same database");
        awaitChoice(*bridge, localModel, "the stored permission reaches the new bridge's choices", [&](const QVariantMap& choice) {
            return choice.value("agentToolAdmissionState").toString() == "admitted";
        });
        require(modelRole(catalog, localModel, "agentToolAdmissionState").toString() == "admitted"
                    && modelRole(catalog, compatModel, "agentToolAdmissionState").toString() == "not_admitted",
            "C5: the permission persisted without a second grant");
        require(untouched(catalog, localModel) == localBefore && untouched(catalog, cloudModel) == cloudBefore, "C5: nothing else changed across the restart");
        int changed = 0;
        QObject listener;
        QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, &listener, [&] { ++changed; });
        require(catalog.setModelAgentToolAdmission(localModel, false) && changed == 1, "C5: the explicit revoke is one command");
        awaitChoice(*bridge, localModel, "the revoke reaches the choice", [&](const QVariantMap& choice) { return choice.value("agentToolAdmissionState").toString() == "not_admitted"; });
        require(modelRole(catalog, localModel, "agentToolAdmissionState").toString() == "not_admitted" && untouched(catalog, localModel) == localBefore,
            "C5: revoked, and still nothing else changed");
    }
}

// ---- R1 of the C1 follow-up: the owned temporary directory is itself tested ---------------------------------------------------------------
std::string readAll(const fs::path& file)
{
    std::ifstream stream(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

void testTheOwnedTempDirectoryClaimsItsLeafAndAccountsForCleanup()
{
    using ai::ui::test_support::FaultSink;
    using ai::ui::test_support::OwnedTempDirectory;
    FaultSink& shared = FaultSink::shared();
    const std::size_t sharedBefore = shared.count();

    // every control below runs inside ONE owned parent; its own cleanup is accounted for in the shared sink like any other directory
    OwnedTempDirectory outer("aio-admission-ctl-");
    const fs::path parent = outer.path();
    require(fs::is_directory(parent) && fs::is_directory(parent / "state"), "R1: the owned leaf and its sub-directory exist");
    const auto options = [&parent](FaultSink& sink) {
        OwnedTempDirectory::Options value;
        value.parent = parent;
        value.subdirectories = {};
        value.sink = &sink;
        return value;
    };

    // (1) an occupied candidate is never adopted and never touched: the next name is used and the sentinel survives everything
    {
        const fs::path occupied = parent / "aio-c-fixed";
        require(fs::create_directory(occupied), "R1: the sentinel directory is created");
        {
            std::ofstream sentinel(occupied / "sentinel.txt", std::ios::binary);
            sentinel << "keep";
        }
        FaultSink local;
        auto taken = options(local);
        taken.naming = [](int attempt) { return attempt == 0 ? std::string("aio-c-fixed") : std::string("aio-c-free"); };
        fs::path leaf;
        {
            OwnedTempDirectory owned("aio-c-", taken);
            leaf = owned.path();
            require(leaf == parent / "aio-c-free", "R1: the occupied candidate was skipped, not adopted");
            require(owned.finish() && !fs::exists(leaf), "R1: the own leaf was cleaned");
        }
        require(readAll(occupied / "sentinel.txt") == "keep", "R1: the occupied candidate and its sentinel are exactly as they were");
        auto allTaken = options(local);
        allTaken.naming = [](int) { return std::string("aio-c-fixed"); };
        bool threw = false;
        try {
            OwnedTempDirectory never("aio-c-", allTaken);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        require(threw && readAll(occupied / "sentinel.txt") == "keep" && local.count() == 0, "R1: no free name: it throws and still touches nothing");
    }

    // (2) an ordinary cleanup and a cleanup while an exception unwinds both release the leaf and are idempotent
    {
        FaultSink local;
        fs::path ordinary;
        {
            OwnedTempDirectory owned("aio-c-", options(local));
            ordinary = owned.path();
            owned.makeSubdirectory("state/nested");
            std::ofstream(owned.file("state/nested/file.txt")) << "x";
            require(fs::exists(ordinary / "state/nested/file.txt"), "R1: a nested file exists");
            require(owned.finish() && !fs::exists(ordinary), "R1: finish removes the leaf with its content");
            require(owned.finish() && local.count() == 0, "R1: a second finish is a no-op");
        }
        fs::path unwound;
        try {
            OwnedTempDirectory owned("aio-c-", options(local));
            unwound = owned.path();
            throw std::runtime_error("boom");
        } catch (const std::runtime_error&) {
        }
        require(!unwound.empty() && !fs::exists(unwound) && local.count() == 0, "R1: the exception path released the leaf");
    }

    // (3) a cleanup failure is ONE fault, is never thrown and is never repeated; the control is red exactly as expected
    {
        const auto failingRemove = [](const fs::path&, std::error_code& ec) { ec = std::make_error_code(std::errc::permission_denied); };
        const auto silentRemove = [](const fs::path&, std::error_code&) {};
        const auto failingExists = [](const fs::path&, std::error_code& ec) {
            ec = std::make_error_code(std::errc::io_error);
            return false;
        };
        struct Case {
            const char* name;
            OwnedTempDirectory::Seams seams;
            const char* expected;
        };
        std::vector<Case> cases;
        cases.push_back({"remove_all reports an error (and removes nothing)", {nullptr, failingRemove, nullptr}, "remove_all failed"});
        cases.push_back({"remove_all reports success but the leaf is still there", {nullptr, silentRemove, nullptr}, "still there"});
        cases.push_back({"exists reports an error", {nullptr, nullptr, failingExists}, "exists failed"});
        for (const Case& item : cases) {
            FaultSink local;
            auto failing = options(local);
            failing.seams = item.seams;
            fs::path leaf;
            {
                OwnedTempDirectory owned("aio-c-", failing);
                leaf = owned.path();
                require(!owned.finish(), std::string("R1: finish is false: ") + item.name);
                require(local.count() == 1 && local.messages()[0].find(item.expected) != std::string::npos, std::string("R1: exactly one fault, naming the cause: ") + item.name);
                require(!owned.finish() && local.count() == 1, "R1: a repeated finish adds no second fault");
            }
            require(local.count() == 1, "R1: the destructor after finish adds nothing");
            // the control's own leftover (the seam kept the real removal away) is released by the test itself, checked, not ignored
            std::error_code ec;
            fs::remove_all(leaf, ec);
            if (!fs::exists(leaf) && !ec) continue;
            shared.report("R1 control could not release its own leaf: " + leaf.string());
        }
        // the failing destructor while an exception unwinds is counted and does not terminate
        FaultSink local;
        auto failing = options(local);
        failing.seams.removeAll = failingRemove;
        fs::path leaf;
        try {
            OwnedTempDirectory owned("aio-c-", failing);
            leaf = owned.path();
            throw std::runtime_error("boom");
        } catch (const std::runtime_error&) {
        }
        require(local.count() == 1, "R1: a failing cleanup during unwinding is counted once");
        std::error_code ec;
        fs::remove_all(leaf, ec);
        if (fs::exists(leaf) || ec) shared.report("R1 control could not release its own leaf: " + leaf.string());
    }

    // (4) a failure after the leaf was acquired releases only that leaf and keeps the original error
    {
        FaultSink local;
        auto failing = options(local);
        failing.subdirectories = {"state"};
        failing.seams.createDirectories = [](const fs::path&, std::error_code& ec) { ec = std::make_error_code(std::errc::io_error); };
        std::string lastName;
        failing.naming = [&lastName](int attempt) {
            lastName = "aio-c-sub" + std::to_string(attempt);
            return lastName;
        };
        bool threw = false;
        std::string message;
        try {
            OwnedTempDirectory never("aio-c-", failing);
        } catch (const std::runtime_error& error) {
            threw = true;
            message = error.what();
        }
        require(threw && message.find("cannot create state") != std::string::npos, "R1: the original error is kept");
        require(!lastName.empty() && !fs::exists(parent / lastName) && local.count() == 0, "R1: the acquired leaf was released");
        // a sub-directory that cannot be created below a FILE is an error, not silence
        OwnedTempDirectory owned("aio-c-", options(local));
        std::ofstream(owned.file("blocker")) << "file";
        bool blocked = false;
        try {
            owned.makeSubdirectory("blocker/inner");
        } catch (const std::runtime_error&) {
            blocked = true;
        }
        require(blocked, "R1: makeSubdirectory below a file throws");
        require(owned.finish() && local.count() == 0, "R1: and the leaf is still cleaned");
        // a parent that is not a directory is refused up front
        auto missingParent = options(local);
        missingParent.parent = parent / "does-not-exist";
        bool refused = false;
        try {
            OwnedTempDirectory never("aio-c-", missingParent);
        } catch (const std::runtime_error&) {
            refused = true;
        }
        require(refused, "R1: a missing parent is refused");
    }

    // (5) the guard of the deletion, component-wise
    {
        const std::string prefix = "aio-c-";
        const fs::path own = parent / "aio-c-1";
        require(OwnedTempDirectory::isOwnedChild(parent, own, prefix), "R1 guard: an owned direct child is accepted");
        require(OwnedTempDirectory::isOwnedChild(parent / "", own, prefix), "R1 guard: a parent spelled with a trailing separator is the same parent");
        require(!OwnedTempDirectory::isOwnedChild(parent, parent, prefix), "R1 guard: the parent itself is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent, parent.parent_path(), prefix), "R1 guard: the grandparent is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent, parent / "other", prefix), "R1 guard: a child with another prefix is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent, parent / "aio-c-", prefix), "R1 guard: a name equal to the prefix is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent, own / "deep", prefix), "R1 guard: a deeper path is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent, parent / ".." / parent.filename() / "aio-c-1", prefix), "R1 guard: a path with .. is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent, parent.parent_path() / "aio-c-1", prefix), "R1 guard: a sibling of the parent is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent, fs::path("aio-c-1"), prefix), "R1 guard: a relative path is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent, fs::path(), prefix) && !OwnedTempDirectory::isOwnedChild(fs::path(), own, prefix),
            "R1 guard: an empty path is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent, own, "") , "R1 guard: an empty prefix is refused");
        require(!OwnedTempDirectory::isOwnedChild(parent.root_path(), parent.root_path() / "aio-c-1", prefix), "R1 guard: a root is never an acceptable parent");
    }

    require(shared.count() == sharedBefore, "R1: the controls added nothing to the shared sink");
    require(outer.finish() && shared.count() == sharedBefore, "R1: the owner of the controls was cleaned too");
}

} // namespace

int runModelAgentAdmissionQtTests()
{
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        {"testTheProjectionJudgesEveryA1StateFromTheStoredTupleAndExposesNothingOfTheToken",
            testTheProjectionJudgesEveryA1StateFromTheStoredTupleAndExposesNothingOfTheToken},
        {"testTheCommandIsRefusedBeforeTheServiceWhileTheCompositionIsNotReady", testTheCommandIsRefusedBeforeTheServiceWhileTheCompositionIsNotReady},
        {"testAGrantAndARevokeAreOneServiceWriteEachAndOnlyTheRereadRolesChange", testAGrantAndARevokeAreOneServiceWriteEachAndOnlyTheRereadRolesChange},
        {"testACloudModelCannotBeAllowedAndALeftoverCanBeCleared", testACloudModelCannotBeAllowedAndALeftoverCanBeCleared},
        {"testRefusedAndFailedWritesNeverShowAnAdmittedStateOrRepeatAWrite", testRefusedAndFailedWritesNeverShowAnAdmittedStateOrRepeatAWrite},
        {"testTheModelListKeepsItsOldContractAndTheLegacyReplaceIsUnavailable", testTheModelListKeepsItsOldContractAndTheLegacyReplaceIsUnavailable},
        {"testTheRunControllerChoicesCarryTheSameProjectionAndKeepTheirOldContract", testTheRunControllerChoicesCarryTheSameProjectionAndKeepTheirOldContract},
        {"testTheRuntimeGetterIsTheSingleA2ValueAndTheDesktopBridgeFollowsTheBuild",
            testTheRuntimeGetterIsTheSingleA2ValueAndTheDesktopBridgeFollowsTheBuild},
        {"testTheOwnedTempDirectoryClaimsItsLeafAndAccountsForCleanup", testTheOwnedTempDirectoryClaimsItsLeafAndAccountsForCleanup},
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
    if (failures == 0) std::cerr << "[model-agent-admission-qt] " << std::size(cases) << " cases passed" << std::endl;
    return failures == 0 ? 0 : 1;
}
