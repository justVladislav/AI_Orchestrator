// L4-h A2: the ENFORCEMENT of the per-model agent-tool admission - ModelAdmittingAgentSessionFactory + PinnedAgentSession, the early plan
// (WorkflowRouter) and the route builders (buildTaskRouteResolver / buildManifestRunRoutingContext) - over the REAL in-memory catalog and
// service of A1 and a controlled inner factory/session. No file, no HTTP, no OS credential store, no Qt, no sleeps and no threads: every gate
// interleaving is made deterministic by a hook that runs INSIDE the inner factory call.
//
// Every refusal is checked together with its side-effect counters: an admission refusal before the inner factory means 0 inner calls,
// 0 created sessions and 0 begun sessions, and the repository-read counters say what was (not) read. The expected codes and texts are
// written out by hand. A failing check or any setup failure makes the process exit non-zero (the checks are not assert()s).

#include "ai/application/catalog/AgentToolAdmission.hpp"
#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/execution/ManifestRouting.hpp"
#include "ai/application/execution/TaskRouteResolver.hpp"
#include "ai/application/execution/WorkflowRouter.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/providers/ModelAdmittingAgentSessionFactory.hpp"
#include "ai/providers/PinnedAgentSession.hpp"

#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

using namespace ai::application;
using namespace ai::providers;
namespace common = ai::common;

namespace {

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

template <typename T>
T must(const common::Result<T>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code);
    return result.value();
}

void mustVoid(const common::Result<void>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code);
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

template <typename T>
std::string messageOf(const common::Result<T>& result)
{
    return result.success() ? std::string("<ok>") : result.error()->message;
}

// ---- controlled inner factory and session ----------------------------------------------------------------------------------------

struct Probe {
    int created {0};
    int destroyed {0};
    int beginCalls {0};
    int submitCalls {0};
    std::vector<ProviderAgentSessionRequest> begun;
    std::vector<std::vector<AgentToolResult>> submittedResults;
    std::vector<std::optional<NextTurnToolPolicy>> submittedPolicies;
    std::vector<bool> stopSeen;
    // L4-h B1: the facts the inner session leaves for ITS last begin/submit call, and how many times they were asked for.
    std::optional<FailedTurnFacts> factsToLeave;
    int takeCalls {0};
    // D3-1: the size fact the inner session leaves for ITS last begin/submit call, and how many times it was asked for.
    std::optional<RequestSizeFacts> sizeToLeave;
    int sizeTakeCalls {0};
};

class ProbeSession final : public IProviderAgentSession {
public:
    explicit ProbeSession(Probe& probe) : probe_(probe) { ++probe_.created; }
    ~ProbeSession() override { ++probe_.destroyed; }

    FailedTurnFacts takeFailedTurnFacts() noexcept override
    {
        ++probe_.takeCalls;
        FailedTurnFacts taken = pending_.value_or(FailedTurnFacts {});
        pending_.reset();
        return taken;
    }

    RequestSizeFacts takeRequestSizeFacts() noexcept override
    {
        ++probe_.sizeTakeCalls;
        const RequestSizeFacts taken = pendingSize_.value_or(RequestSizeFacts {});
        pendingSize_.reset();
        return taken;
    }

    common::Result<ProviderAgentTurnResponse> beginSession(const ProviderAgentSessionRequest& request, std::stop_token) override
    {
        ++probe_.beginCalls;
        pending_ = probe_.factsToLeave;
        pendingSize_ = probe_.sizeToLeave;
        probe_.begun.push_back(request);
        ProviderAgentTurnResponse response;
        response.assistantText = "begun";
        return common::Result<ProviderAgentTurnResponse>::ok(std::move(response));
    }

    common::Result<ProviderAgentTurnResponse> submitToolResults(
        std::vector<AgentToolResult> results, std::stop_token stopToken, std::optional<NextTurnToolPolicy> policy) override
    {
        ++probe_.submitCalls;
        pending_ = probe_.factsToLeave;
        pendingSize_ = probe_.sizeToLeave;
        probe_.submittedResults.push_back(std::move(results));
        probe_.submittedPolicies.push_back(std::move(policy));
        probe_.stopSeen.push_back(stopToken.stop_requested());
        ProviderAgentTurnResponse response;
        response.assistantText = "submitted";
        response.turnIndex = 1;
        return common::Result<ProviderAgentTurnResponse>::ok(std::move(response));
    }

private:
    Probe& probe_;
    std::optional<FailedTurnFacts> pending_;
    std::optional<RequestSizeFacts> pendingSize_;
};

// A session that does NOT report size facts (the default of every other adapter: the cloud ones, old doubles).
class SilentSession final : public IProviderAgentSession {
public:
    common::Result<ProviderAgentTurnResponse> beginSession(const ProviderAgentSessionRequest&, std::stop_token) override
    {
        return common::Result<ProviderAgentTurnResponse>::ok(ProviderAgentTurnResponse {});
    }
    common::Result<ProviderAgentTurnResponse> submitToolResults(
        std::vector<AgentToolResult>, std::stop_token, std::optional<NextTurnToolPolicy>) override
    {
        return common::Result<ProviderAgentTurnResponse>::ok(ProviderAgentTurnResponse {});
    }
};

class ProbeFactory final : public IProviderAgentSessionFactory {
public:
    explicit ProbeFactory(Probe& probe) : probe_(probe) {}

    int calls {0};
    std::vector<std::pair<ProviderId, std::string>> requested;
    // Runs INSIDE the call, before the result is returned (the gate interleavings of the tests).
    std::function<void()> onCreate;
    std::optional<common::Error> failWith;
    IProviderAgentSession* lastIssued {nullptr};

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(const ProviderId& providerId, const std::string& kind) override
    {
        ++calls;
        requested.emplace_back(providerId, kind);
        if (onCreate) onCreate();
        if (failWith.has_value()) return common::Result<std::unique_ptr<IProviderAgentSession>>::failure(*failWith);
        auto session = std::make_unique<ProbeSession>(probe_);
        lastIssued = session.get();
        return common::Result<std::unique_ptr<IProviderAgentSession>>::ok(std::move(session));
    }

private:
    Probe& probe_;
};

// A trusted factory double that only knows the OLD two-argument boundary (the default three-argument overload must reach it).
class OldBoundaryFactory final : public IProviderAgentSessionFactory {
public:
    int calls {0};
    ProviderId lastProvider;
    std::string lastKind;
    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(const ProviderId& providerId, const std::string& kind) override
    {
        ++calls;
        lastProvider = providerId;
        lastKind = kind;
        return common::Result<std::unique_ptr<IProviderAgentSession>>::failure({"test.old_boundary", "reached the two-argument overload"});
    }
};

// ---- read-counting / tampering repositories -------------------------------------------------------------------------------------

class CountingProviders final : public IProviderRepository {
public:
    explicit CountingProviders(IProviderRepository& inner) : inner_(inner) {}
    mutable int reads {0};
    common::Result<Provider> insert(Provider provider) override { return inner_.insert(std::move(provider)); }
    common::Result<Provider> update(Provider provider) override { return inner_.update(std::move(provider)); }
    common::Result<std::optional<Provider>> findById(const ProviderId& id) const override { ++reads; return inner_.findById(id); }
    common::Result<std::vector<Provider>> listAll() const override { ++reads; return inner_.listAll(); }

private:
    IProviderRepository& inner_;
};

class TamperingModels final : public IModelRepository {
public:
    explicit TamperingModels(IModelRepository& inner) : inner_(inner) {}
    mutable int reads {0};
    // A stored admission the policy must treat as it is (a value no grant could have written).
    std::map<ModelId, std::string> forced;

    common::Result<Model> insert(Model model) override { return inner_.insert(std::move(model)); }
    common::Result<Model> update(Model model) override { return inner_.update(std::move(model)); }
    common::Result<std::optional<Model>> findById(const ModelId& id) const override
    {
        ++reads;
        auto found = inner_.findById(id);
        if (found.success() && found.value().has_value()) {
            const auto it = forced.find(id);
            if (it != forced.end()) {
                Model copy = *found.value();
                copy.agentToolAdmission = it->second;
                return common::Result<std::optional<Model>>::ok(std::move(copy));
            }
        }
        return found;
    }
    common::Result<std::vector<Model>> listAll(const std::optional<ProviderId>& providerId) const override
    {
        ++reads;
        return inner_.listAll(providerId);
    }
    common::Result<void> setDefaultModel(const ProviderId& providerId, const ModelId& modelId) override
    {
        return inner_.setDefaultModel(providerId, modelId);
    }
    common::Result<void> remove(const ModelId& id) override { return inner_.remove(id); }
    common::Result<void> grantAgentToolAdmission(const AgentToolAdmissionGrant& grant) override { return inner_.grantAgentToolAdmission(grant); }
    common::Result<void> revokeAgentToolAdmission(const ModelId& id) override { return inner_.revokeAgentToolAdmission(id); }

private:
    IModelRepository& inner_;
};

struct Catalog {
    InMemoryProviderRepository rawProviders;
    CountingProviders providers {rawProviders};
    InMemoryModelRepository rawModels {rawProviders};
    TamperingModels models {rawModels};
    ProviderCatalogService service {providers, models};

    ProviderId addProvider(const std::string& kind, const std::string& baseUrl)
    {
        return must(service.createProvider({kind + " provider", kind, baseUrl, true, std::nullopt}), "create provider " + kind);
    }
    ModelId addModel(const ProviderId& providerId, const std::string& apiModelId)
    {
        CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = apiModelId;
        request.displayName = apiModelId;
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        return must(service.createModel(request), "create model " + apiModelId);
    }
    void grant(const ModelId& id) { mustVoid(service.setModelAgentToolAdmission(id, true), "grant"); }
    void revoke(const ModelId& id) { mustVoid(service.setModelAgentToolAdmission(id, false), "revoke"); }
    void resetReads()
    {
        providers.reads = 0;
        models.reads = 0;
    }
};

using SessionResult = common::Result<std::unique_ptr<IProviderAgentSession>>;

struct World {
    Catalog catalog;
    Probe probe;
    ProbeFactory* inner {nullptr};
    std::unique_ptr<ModelAdmittingAgentSessionFactory> factory;

    ProviderId localId, compatId, cloudId;
    ModelId localModel, compatModel, cloudModel;
    const std::string kLocalUrl = "http://127.0.0.1:11434/v1";
    const std::string kCompatUrl = "http://localhost:8080/v1";

    World()
    {
        localId = catalog.addProvider("local", kLocalUrl);
        localModel = catalog.addModel(localId, "qwen3:8b");
        compatId = catalog.addProvider("openai_compatible", kCompatUrl);
        compatModel = catalog.addModel(compatId, "vendor/model-x");
        cloudId = catalog.addProvider("openai", "https://api.openai.com");
        cloudModel = catalog.addModel(cloudId, "gpt-test");
        auto innerFactory = std::make_unique<ProbeFactory>(probe);
        inner = innerFactory.get();
        factory = std::make_unique<ModelAdmittingAgentSessionFactory>(std::move(innerFactory), catalog.service);
    }

    AgentSessionModelRef refOf(const ProviderId& providerId, const ModelId& modelId, const std::string& apiModelId) const
    {
        return {providerId, modelId, apiModelId};
    }
    SessionResult create(const ProviderId& providerId, const std::string& kind, const AgentSessionModelRef& ref)
    {
        return factory->createSession(providerId, kind, ref);
    }
    SessionResult createLocal() { return create(localId, "local", refOf(localId, localModel, "qwen3:8b")); }
    SessionResult createCompat() { return create(compatId, "openai_compatible", refOf(compatId, compatModel, "vendor/model-x")); }

    // Nothing reached the inner factory, no session exists, and the counters of a pure refusal are all zero.
    bool noInnerWork() const { return inner->calls == 0 && probe.created == 0 && probe.beginCalls == 0 && probe.submitCalls == 0; }
};

ProviderAgentSessionRequest requestFor(const ProviderId& providerId, const ModelId& modelId, const std::string& apiModelId)
{
    ProviderAgentSessionRequest request;
    request.providerId = providerId;
    request.modelId = modelId;
    request.apiModelId = apiModelId;
    request.systemPrompt = "system";
    request.userContent = "task";
    return request;
}

const char* kNotAdmittedMessage = "This model is not allowed to run agent tools. Allow it on the Providers page, then start the Run again.";
const char* kMismatchMessage = "The model settings changed after this Run was prepared. Start the Run again.";

// ---- the factory: refusals before the inner factory --------------------------------------------------------------------------

void testNotAdmittedAndRevokedAreRefusedBeforeTheInnerFactory()
{
    for (const bool compat : {false, true}) {
        World w;
        const std::string label = compat ? "openai_compatible" : "local";
        const auto make = [&] { return compat ? w.createCompat() : w.createLocal(); };
        const ModelId model = compat ? w.compatModel : w.localModel;

        const auto empty = make();
        check(codeOf(empty) == "agent_admission.not_admitted" && messageOf(empty) == kNotAdmittedMessage, label + ": a never-allowed model is refused with the policy's own text");
        check(w.noInnerWork(), label + ": ...with 0 inner calls, 0 sessions, 0 begins");

        w.catalog.grant(model);
        const auto allowed = make();
        check(allowed.success(), label + ": after the grant a session is created");
        check(w.inner->calls == 1 && w.probe.created == 1 && w.probe.beginCalls == 0, label + ": exactly one inner create and no begin");
        check(w.inner->requested.size() == 1 && w.inner->requested[0].second == w.catalog.service.findProvider(compat ? w.compatId : w.localId).value()->kind,
            label + ": the inner factory is asked with the STORED kind");

        w.catalog.revoke(model);
        const int callsBefore = w.inner->calls;
        const auto revoked = make();
        check(codeOf(revoked) == "agent_admission.not_admitted", label + ": a revoked model is refused again");
        check(w.inner->calls == callsBefore, label + ": ...without a new inner call");
    }
}

void testStaleBindingUnknownTokenDisabledAndForeignRecords()
{
    World w;
    w.catalog.grant(w.localModel);

    // stale binding: the identifier changed after the grant
    UpdateModelRequest edit;
    edit.id = w.localModel;
    edit.apiModelId = "qwen3:14b";
    edit.displayName = "Qwen 3";
    edit.contextWindowTokens = 32768;
    edit.maxOutputTokens = 4096;
    mustVoid(w.catalog.service.updateModel(edit), "identifier edit");
    check(codeOf(w.create(w.localId, "local", w.refOf(w.localId, w.localModel, "qwen3:14b"))) == "agent_admission.binding_changed",
        "the new identifier of a model allowed under the old one: binding_changed");
    check(codeOf(w.create(w.localId, "local", w.refOf(w.localId, w.localModel, "qwen3:8b"))) == "agent_admission.request_identity_mismatch",
        "the OLD identifier is not what is stored: request_identity_mismatch");
    check(w.noInnerWork(), "both refusals left the inner factory untouched");
    edit.apiModelId = "qwen3:8b";
    mustVoid(w.catalog.service.updateModel(edit), "change it back");
    check(w.createLocal().success(), "A -> B -> A: changed back, the earlier permission applies again");

    // an address change after the grant
    {
        World v;
        v.catalog.grant(v.localModel);
        const Provider p = *v.catalog.service.findProvider(v.localId).value();
        mustVoid(v.catalog.service.updateProvider({p.id, p.name, p.kind, "http://127.0.0.1:11999/v1", p.credentialReference}), "address edit");
        check(codeOf(v.createLocal()) == "agent_admission.binding_changed", "a server address changed through the service before the creation: binding_changed");
        check(v.noInnerWork(), "...with 0 inner work");
    }

    // unknown and foreign stored values
    {
        World v;
        v.catalog.models.forced[v.localModel] = "not a token";
        check(codeOf(v.createLocal()) == "agent_admission.unrecognized", "an unknown stored value: unrecognized");
        v.catalog.models.forced[v.localModel] = "app_validated.v1:" + std::string(64, '0');
        check(codeOf(v.createLocal()) == "agent_admission.binding_changed", "a well-formed token of another tuple: binding_changed");
        check(v.noInnerWork(), "...with 0 inner work");
    }

    // disabled provider / model (checked before the policy, on the stored records)
    {
        World v;
        v.catalog.grant(v.localModel);
        mustVoid(v.catalog.service.setModelEnabled(v.localModel, false), "disable model");
        check(codeOf(v.createLocal()) == "model.disabled", "a disabled model is refused");
        mustVoid(v.catalog.service.setModelEnabled(v.localModel, true), "enable model");
        mustVoid(v.catalog.service.setProviderEnabled(v.localId, false), "disable provider");
        check(codeOf(v.createLocal()) == "provider.disabled", "a disabled provider is refused");
        check(v.noInnerWork(), "...with 0 inner work");
    }

    // a model of another provider, a missing model, a missing provider
    {
        World v;
        v.catalog.grant(v.localModel);
        v.catalog.grant(v.compatModel);
        check(codeOf(v.create(v.localId, "local", v.refOf(v.localId, v.compatModel, "vendor/model-x"))) == "model.provider_mismatch",
            "another provider's model under this provider id: model.provider_mismatch");
        check(codeOf(v.create(v.localId, "local", v.refOf(v.localId, "no-such-model", "qwen3:8b"))) == "model.not_found", "a missing model");
        check(codeOf(v.create("no-such-provider", "local", v.refOf("no-such-provider", v.localModel, "qwen3:8b"))) == "provider.not_found", "a missing provider");
        check(v.noInnerWork(), "...with 0 inner work");
    }
}

void testRequestIdentityKindSwapAndTheTwoArgumentBypass()
{
    World w;
    w.catalog.grant(w.localModel);
    w.catalog.grant(w.compatModel);

    // the reference must agree with the provider id and the stored model
    check(codeOf(w.create(w.localId, "local", w.refOf(w.compatId, w.localModel, "qwen3:8b"))) == "agent_admission.request_identity_mismatch",
        "ref.providerId differs from providerId: request_identity_mismatch (the field is not ignored)");
    check(codeOf(w.create(w.localId, "local", w.refOf(w.localId, w.localModel, "other-api-id"))) == "agent_admission.request_identity_mismatch",
        "a requested apiModelId that is not the stored one: request_identity_mismatch");
    check(messageOf(w.create(w.localId, "local", w.refOf(w.localId, w.localModel, "other-api-id"))) == kMismatchMessage, "...with the exact fixed text");

    // incomplete references
    for (int field = 0; field < 3; ++field) {
        AgentSessionModelRef ref = w.refOf(w.localId, w.localModel, "qwen3:8b");
        (field == 0 ? ref.providerId : field == 1 ? ref.modelId : ref.apiModelId).clear();
        const auto result = w.create(w.localId, "local", ref);
        check(codeOf(result) == "agent_admission.model_required" && messageOf(result) == "This model could not be checked for agent use.",
            "an empty field " + std::to_string(field) + " of the reference: model_required");
    }

    // the kind cannot be swapped in either direction
    const auto asCloud = w.create(w.localId, "openai", w.refOf(w.localId, w.localModel, "qwen3:8b"));
    check(codeOf(asCloud) == "provider.config_changed", "a local provider asked as 'openai' (to skip the permission): provider.config_changed");
    check(codeOf(w.create(w.cloudId, "local", w.refOf(w.cloudId, w.cloudModel, "gpt-test"))) == "provider.config_changed",
        "a cloud provider asked as 'local': provider.config_changed");
    check(codeOf(w.create(w.compatId, "local", w.refOf(w.compatId, w.compatModel, "vendor/model-x"))) == "provider.config_changed",
        "openai_compatible asked as 'local': provider.config_changed");
    check(w.noInnerWork(), "none of these reached the inner factory");

    // the two-argument overload is no bypass for a kind that needs the permission
    const auto twoArgument = w.factory->createSession(w.localId, "local");
    check(codeOf(twoArgument) == "agent_admission.model_required", "the two-argument overload for a local provider: model_required");
    check(codeOf(w.factory->createSession(w.compatId, "openai_compatible")) == "agent_admission.model_required", "...also for openai_compatible");
    check(w.noInnerWork(), "...with 0 inner work");
}

void testUnknownKindIsNeverCloud()
{
    World w;
    Provider odd;
    odd.id = "odd-provider";
    odd.name = "Odd";
    odd.kind = "quantum";
    odd.baseUrl = "http://127.0.0.1:1";
    odd.enabled = true;
    must(w.catalog.rawProviders.insert(odd), "insert an unknown-kind provider around the service");
    w.catalog.resetReads();
    check(codeOf(w.factory->createSession("odd-provider", "quantum")) == "provider.unsupported_kind", "an unknown kind (two arguments): provider.unsupported_kind");
    check(codeOf(w.create("odd-provider", "quantum", w.refOf("odd-provider", "m", "x"))) == "provider.unsupported_kind", "...and with a reference");
    check(codeOf(w.create("odd-provider", "openai", w.refOf("odd-provider", "m", "x"))) == "provider.config_changed", "...asked as 'openai': the stored kind decides");
    check(w.noInnerWork() && w.catalog.models.reads == 0, "an unknown kind is neither delegated nor does it read a model");
}

void testCloudKindsNeedNoPermissionAndAreDelegatedAsIs()
{
    World w;
    w.catalog.resetReads();
    const auto created = w.factory->createSession(w.cloudId, "openai");
    check(created.success(), "a cloud kind without a reference is delegated");
    check(w.inner->lastIssued != nullptr && created.value().get() == w.inner->lastIssued, "...the very session of the inner factory (not wrapped, not pinned)");
    check(w.catalog.models.reads == 0, "...and no model was read");
    check(w.inner->requested.size() == 1 && w.inner->requested[0].second == "openai", "...with the stored kind");

    // with a model reference too - even a reference to nothing
    const auto withRef = w.create(w.cloudId, "openai", w.refOf("", "", ""));
    check(withRef.success() && withRef.value().get() == w.inner->lastIssued && w.catalog.models.reads == 0, "a cloud kind ignores the reference: no admission, no pin, no model read");

    // an error of the inner factory comes back as it is
    w.inner->failWith = common::Error {"credential.missing", "No credential is configured for this provider"};
    const auto failed = w.factory->createSession(w.cloudId, "openai");
    check(codeOf(failed) == "credential.missing" && messageOf(failed) == "No credential is configured for this provider", "a cloud failure is returned unchanged");

    // the default three-argument overload of a trusted two-argument double
    OldBoundaryFactory old;
    const auto viaDefault = static_cast<IProviderAgentSessionFactory&>(old).createSession("p", "local", AgentSessionModelRef {"p", "m", "a"});
    check(codeOf(viaDefault) == "test.old_boundary" && old.calls == 1 && old.lastProvider == "p" && old.lastKind == "local",
        "the default three-argument overload forwards to the old two-argument one");
}

// ---- the pin -------------------------------------------------------------------------------------------------------------------

void testPinRejectsEveryOtherIdentityBeforeTheInnerSession()
{
    World w;
    w.catalog.grant(w.localModel);
    auto created = w.createLocal();
    check(created.success(), "a session is created for the admitted model");
    IProviderAgentSession& session = *created.value();
    check(dynamic_cast<PinnedAgentSession*>(&session) != nullptr, "...and it is a PinnedAgentSession");

    ProviderAgentSessionRequest wrongProvider = requestFor("other-provider", w.localModel, "qwen3:8b");
    ProviderAgentSessionRequest wrongModel = requestFor(w.localId, "other-model", "qwen3:8b");
    ProviderAgentSessionRequest wrongApi = requestFor(w.localId, w.localModel, "qwen3:8b ");
    for (const auto* request : {&wrongProvider, &wrongModel, &wrongApi}) {
        const auto result = session.beginSession(*request, {});
        check(codeOf(result) == "agent_admission.request_identity_mismatch" && messageOf(result) == kMismatchMessage, "a request for another identity is refused with the fixed text");
        check(w.probe.beginCalls == 0 && w.probe.begun.empty(), "...and the inner session was not called");
    }

    // the refusals did not consume the session: the correct request is still accepted
    const auto good = session.beginSession(requestFor(w.localId, w.localModel, "qwen3:8b"), {});
    check(good.success() && good.value().assistantText == "begun", "the matching request is delegated");
    check(w.probe.beginCalls == 1 && w.probe.begun.size() == 1 && w.probe.begun[0].apiModelId == "qwen3:8b", "...exactly once, with the request unchanged");
}

void testPinForwardsSubmitUnchanged()
{
    World w;
    w.catalog.grant(w.localModel);
    auto created = w.createLocal();
    IProviderAgentSession& session = *created.value();
    must(session.beginSession(requestFor(w.localId, w.localModel, "qwen3:8b"), {}), "begin");

    std::stop_source source;
    source.request_stop();
    AgentToolResult result;
    result.callId = "call-1";
    result.toolName = "read_file";
    result.success = true;
    result.contentJson = "{}";
    NextTurnToolPolicy policy;
    policy.allowedToolNames = {"read_file"};
    policy.disallowParallelToolCalls = true;
    const auto turn = session.submitToolResults({result}, source.get_token(), policy);
    check(turn.success() && turn.value().assistantText == "submitted" && turn.value().turnIndex == 1, "submitToolResults returns the inner turn");
    check(w.probe.submitCalls == 1 && w.probe.submittedResults.size() == 1 && w.probe.submittedResults[0].size() == 1
            && w.probe.submittedResults[0][0].callId == "call-1" && w.probe.submittedResults[0][0].toolName == "read_file",
        "the results are forwarded untouched");
    check(w.probe.stopSeen.size() == 1 && w.probe.stopSeen[0], "the stop token is forwarded");
    check(w.probe.submittedPolicies[0].has_value() && w.probe.submittedPolicies[0]->allowedToolNames == std::vector<std::string> {"read_file"}
            && w.probe.submittedPolicies[0]->disallowParallelToolCalls,
        "the next-turn policy is forwarded");
    const auto plain = session.submitToolResults({}, {}, std::nullopt);
    check(plain.success() && !w.probe.submittedPolicies[1].has_value(), "an absent policy stays absent");
}

void testPinOutlivesFactoryAndCatalogAndSessionsAreIndependent()
{
    Probe probe;
    std::vector<std::unique_ptr<IProviderAgentSession>> sessions;
    ProviderId providerA, providerB;
    ModelId modelA, modelB;
    {
        auto catalog = std::make_unique<Catalog>();
        providerA = catalog->addProvider("local", "http://127.0.0.1:11434/v1");
        modelA = catalog->addModel(providerA, "qwen3:8b");
        providerB = catalog->addProvider("openai_compatible", "http://localhost:8080/v1");
        modelB = catalog->addModel(providerB, "vendor/model-x");
        catalog->grant(modelA);
        catalog->grant(modelB);
        auto innerFactory = std::make_unique<ProbeFactory>(probe);
        auto factory = std::make_unique<ModelAdmittingAgentSessionFactory>(std::move(innerFactory), catalog->service);
        for (int which = 0; which < 2; ++which) {
            auto issued = which == 0
                ? factory->createSession(providerA, "local", AgentSessionModelRef {providerA, modelA, "qwen3:8b"})
                : factory->createSession(providerB, "openai_compatible", AgentSessionModelRef {providerB, modelB, "vendor/model-x"});
            if (!issued.success()) throw std::runtime_error("setup failed: session " + std::to_string(which) + ": " + issued.error()->code);
            sessions.push_back(std::move(issued.value()));
        }
        // the factory, the service and every repository go out of scope here
    }
    check(probe.created == 2 && probe.destroyed == 0, "two sessions outlive their factory and catalog");
    check(codeOf(sessions[0]->beginSession(requestFor(providerB, modelB, "vendor/model-x"), {})) == "agent_admission.request_identity_mismatch",
        "session A refuses model B's request");
    check(codeOf(sessions[1]->beginSession(requestFor(providerA, modelA, "qwen3:8b"), {})) == "agent_admission.request_identity_mismatch",
        "session B refuses model A's request");
    check(probe.beginCalls == 0, "...without touching either inner session");
    check(sessions[0]->beginSession(requestFor(providerA, modelA, "qwen3:8b"), {}).success()
            && sessions[1]->beginSession(requestFor(providerB, modelB, "vendor/model-x"), {}).success()
            && probe.beginCalls == 2,
        "each session works for its own identity after the catalog is gone");
}

void testRevokeAndEditAfterIssueDoNotTouchTheOldPinButStopTheNextCreation()
{
    World w;
    w.catalog.grant(w.localModel);
    auto old = w.createLocal();
    check(old.success(), "a session was issued under the permission");
    w.catalog.revoke(w.localModel);
    check(codeOf(w.createLocal()) == "agent_admission.not_admitted", "after the revoke the NEXT creation is refused");
    const auto begun = old.value()->beginSession(requestFor(w.localId, w.localModel, "qwen3:8b"), {});
    check(begun.success() && w.probe.beginCalls == 1, "the session issued before the revoke keeps its own pin (a Run is stopped by cancelling it)");
}

// L4-h B1: the failed-turn facts through the pin. An identity mismatch is the pin's OWN NotSent refusal (taken once, and the facts the inner
// session still held from an earlier call are dropped, never returned for this call); after a really delegated call the inner facts are
// returned exactly once.
void testPinFactsAreOwnForARefusalAndDelegatedOnceOtherwise()
{
    World w;
    w.catalog.grant(w.localModel);
    auto created = w.createLocal();
    IProviderAgentSession& session = *created.value();
    FailedTurnFacts innerFacts;
    innerFacts.dispatch = TurnDispatch::MaybeSent;
    innerFacts.reportedUsage = ai::models::TokenUsage {};
    innerFacts.reportedUsage->inputTokens = 37;
    innerFacts.reportedUsage->outputTokens = 11;
    check(session.takeFailedTurnFacts().dispatch == TurnDispatch::Unspecified, "a fresh pin holds no facts");
    check(w.probe.takeCalls == 0, "...and asked nobody");

    // a delegated call: the inner facts come back once
    w.probe.factsToLeave = innerFacts;
    check(session.beginSession(requestFor(w.localId, w.localModel, "qwen3:8b"), {}).success(), "a matching begin is delegated");
    const auto delegated = session.takeFailedTurnFacts();
    check(delegated.dispatch == TurnDispatch::MaybeSent && delegated.reportedUsage.has_value() && delegated.reportedUsage->inputTokens == 37 && delegated.reportedUsage->outputTokens == 11,
        "the delegated call's facts are the inner session's own: MaybeSent, 37/11");
    check(w.probe.takeCalls == 1, "the inner session was asked exactly once");
    check(session.takeFailedTurnFacts().dispatch == TurnDispatch::Unspecified && w.probe.takeCalls == 1, "consume-once: the second ask returns {} and does not reach the inner session");

    // untaken inner facts, then a mismatching begin: the pin's own NotSent, the stale inner facts are dropped
    w.probe.factsToLeave = innerFacts;
    check(session.submitToolResults({}, {}, std::nullopt).success(), "a delegated submit leaves facts that are not taken");
    const int takeBeforeMismatch = w.probe.takeCalls;
    check(codeOf(session.beginSession(requestFor("other-provider", w.localModel, "qwen3:8b"), {})) == "agent_admission.request_identity_mismatch", "a mismatching begin is refused");
    const auto own = session.takeFailedTurnFacts();
    check(own.dispatch == TurnDispatch::NotSent && !own.reportedUsage.has_value(), "the facts of the refusal are the pin's own: NotSent, no usage");
    check(w.probe.takeCalls == takeBeforeMismatch + 1, "the stale inner facts were consumed (dropped) once when the mismatch happened, not returned");
    check(session.takeFailedTurnFacts().dispatch == TurnDispatch::Unspecified, "the pin's own facts are also taken once");

    // after the refusal a correct call is delegated again and brings its own facts
    w.probe.factsToLeave = FailedTurnFacts {TurnDispatch::NotSent, std::nullopt};
    check(session.submitToolResults({}, {}, std::nullopt).success(), "a later delegated call");
    check(session.takeFailedTurnFacts().dispatch == TurnDispatch::NotSent, "...returns its own facts, not the older ones");
}

// D3-1: the size fact through the pin. It has its OWN pending flag: the two getters can be read in either order, each exactly once; the
// pin's own refusal has no size fact and drops a stale inner one; the default of a session that reports none is "no fact".
void testPinSizeFactsAreIndependentAndConsumedOnce()
{
    World w;
    w.catalog.grant(w.localModel);
    auto created = w.createLocal();
    IProviderAgentSession& session = *created.value();
    FailedTurnFacts failed;
    failed.dispatch = TurnDispatch::MaybeSent;
    failed.reportedUsage = ai::models::TokenUsage {};
    failed.reportedUsage->inputTokens = 37;
    failed.reportedUsage->outputTokens = 11;
    const RequestSizeFacts size {true, 4242, 3};
    check(!session.takeRequestSizeFacts().available && w.probe.sizeTakeCalls == 0, "a fresh pin holds no size fact and asked nobody");

    for (const bool sizeFirst : {true, false}) {
        w.probe.factsToLeave = failed;
        w.probe.sizeToLeave = size;
        check(session.beginSession(requestFor(w.localId, w.localModel, "qwen3:8b"), {}).success(), "a matching begin is delegated");
        RequestSizeFacts gotSize;
        FailedTurnFacts gotFailed;
        if (sizeFirst) {
            gotSize = session.takeRequestSizeFacts();
            gotFailed = session.takeFailedTurnFacts();
        } else {
            gotFailed = session.takeFailedTurnFacts();
            gotSize = session.takeRequestSizeFacts();
        }
        check(gotSize.available && gotSize.bodyBytes == 4242 && gotSize.turnIndex == 3, "the size fact is the inner session's own, whichever getter is read first");
        check(gotFailed.dispatch == TurnDispatch::MaybeSent && gotFailed.reportedUsage.has_value() && gotFailed.reportedUsage->inputTokens == 37,
            "the failed-turn facts are the inner session's own, whichever getter is read first");
        const int sizeAsks = w.probe.sizeTakeCalls;
        check(!session.takeRequestSizeFacts().available && w.probe.sizeTakeCalls == sizeAsks, "consume-once: a second ask returns {} and does not reach the inner session");
        check(session.takeFailedTurnFacts().dispatch == TurnDispatch::Unspecified, "...and the failed-turn facts are empty too");
    }

    // untaken inner size fact, then a mismatching begin: the pin's refusal has none and the stale one is dropped
    w.probe.factsToLeave.reset();
    w.probe.sizeToLeave = size;
    check(session.submitToolResults({}, {}, std::nullopt).success(), "a delegated submit leaves a size fact that is not taken");
    const int asksBeforeMismatch = w.probe.sizeTakeCalls;
    const int beginsBeforeMismatch = w.probe.beginCalls;
    check(codeOf(session.beginSession(requestFor("other-provider", w.localModel, "qwen3:8b"), {})) == "agent_admission.request_identity_mismatch", "a mismatching begin is refused");
    check(w.probe.beginCalls == beginsBeforeMismatch, "the inner session was not called for the refusal");
    check(w.probe.sizeTakeCalls == asksBeforeMismatch + 1, "the stale inner size fact was consumed (dropped) once at the refusal");
    check(!session.takeRequestSizeFacts().available && w.probe.sizeTakeCalls == asksBeforeMismatch + 1, "the refusal has no size fact and the inner session is not asked again");
    check(session.takeFailedTurnFacts().dispatch == TurnDispatch::NotSent, "...while its failed-turn facts (the pin's own NotSent) are still there: the getters are independent");

    // after the refusal a correct call is delegated again with its own size fact
    w.probe.sizeToLeave = RequestSizeFacts {true, 77, 0};
    check(session.beginSession(requestFor(w.localId, w.localModel, "qwen3:8b"), {}).success(), "a correct begin after the refusal is still possible");
    const auto later = session.takeRequestSizeFacts();
    check(later.available && later.bodyBytes == 77 && later.turnIndex == 0, "...and brings its own size fact, not the older one");

    // a session that reports nothing: the default is "no fact", through the pin too
    auto silent = std::make_unique<ai::providers::PinnedAgentSession>(std::make_unique<SilentSession>(), AgentSessionModelRef {w.localId, w.localModel, "qwen3:8b"});
    check(silent->beginSession(requestFor(w.localId, w.localModel, "qwen3:8b"), {}).success(), "a silent inner session answers");
    const auto none = silent->takeRequestSizeFacts();
    check(!none.available && none.bodyBytes == 0 && none.turnIndex == 0, "a session that reports no size fact gives {} (never zero bytes as a fact)");
    check(!ai::providers::PinnedAgentSession(nullptr, AgentSessionModelRef {w.localId, w.localModel, "qwen3:8b"}).takeRequestSizeFacts().available, "a pin without an inner session has no size fact");
}

// ---- the gate ------------------------------------------------------------------------------------------------------------------

void testBusyGateIsRefusedBeforeAnyRead()
{
    World w;
    w.catalog.grant(w.localModel);
    std::optional<MutationScope> scope;
    check(!w.catalog.service.openMutationScope(scope, w.localId).has_value(), "a provider mutation scope is open");
    w.catalog.resetReads();
    const auto result = w.createLocal();
    check(codeOf(result) == "provider.config_busy", "a busy gate: provider.config_busy");
    check(w.catalog.providers.reads == 0 && w.catalog.models.reads == 0, "...before the first provider or model read");
    check(w.noInnerWork(), "...and before the inner factory");
    scope.reset();
    check(w.createLocal().success(), "the same call succeeds once the scope is closed");
}

void testGateChangeWhileTheInnerFactoryRunsDiscardsTheSession()
{
    // (a) a mutation scope is still open when the inner factory returns
    {
        World w;
        w.catalog.grant(w.localModel);
        std::optional<MutationScope> scope;
        w.inner->onCreate = [&] { check(!w.catalog.service.openMutationScope(scope, w.localId).has_value(), "scope opened inside the inner call"); };
        const auto result = w.createLocal();
        check(codeOf(result) == "provider.config_changed", "(a) a mutation still open at g1: provider.config_changed");
        check(w.probe.created == 1 && w.probe.destroyed == 1, "(a) the created session was destroyed, not returned");
        check(w.probe.beginCalls == 0, "(a) begin was never called");
    }
    // (b) a provider edit finished inside the inner call: the epoch moved
    {
        World w;
        w.catalog.grant(w.localModel);
        w.inner->onCreate = [&] { mustVoid(w.catalog.service.setProviderEnabled(w.localId, true), "provider edit inside the inner call"); };
        const auto result = w.createLocal();
        check(codeOf(result) == "provider.config_changed", "(b) g1 differs from g0: provider.config_changed");
        check(w.probe.created == 1 && w.probe.destroyed == 1 && w.probe.beginCalls == 0, "(b) the session was destroyed and never begun");
    }
    // (c) a stable gate passes the inner failure through unchanged
    {
        World w;
        w.catalog.grant(w.localModel);
        w.inner->failWith = common::Error {"credential.missing", "No credential is configured for this provider"};
        const auto result = w.createLocal();
        check(codeOf(result) == "credential.missing" && w.probe.created == 0, "(c) a stable gate: the inner failure is returned as it is");
    }
    // (d) a changed gate hides the inner failure behind config_changed
    {
        World w;
        w.catalog.grant(w.localModel);
        w.inner->failWith = common::Error {"credential.missing", "No credential is configured for this provider"};
        w.inner->onCreate = [&] { mustVoid(w.catalog.service.setProviderEnabled(w.localId, true), "provider edit inside the inner call"); };
        check(codeOf(w.createLocal()) == "provider.config_changed", "(d) a changed gate wins over an inner failure");
    }
}

// ---- the early plan and the route builders -----------------------------------------------------------------------------------

StageModelAssignment assignmentFor(const std::string& stage, const ProviderId& providerId, const ModelId& modelId, bool lead, bool workspace,
    std::uint32_t position)
{
    StageModelAssignment assignment;
    assignment.stageType = stage;
    assignment.providerId = providerId;
    assignment.modelId = modelId;
    assignment.timeout = std::chrono::milliseconds(60000);
    assignment.agentName = stage;
    assignment.role = lead ? "Architect" : "Implementer";
    assignment.instructions = "do the work";
    assignment.position = position;
    assignment.leadArchitect = lead;
    assignment.workspaceAccess = workspace;
    return assignment;
}

StartRunRequest rosterRequest(const std::string& workflowId, std::vector<StageModelAssignment> assignments)
{
    StartRunRequest request;
    request.projectId = "project-1";
    request.title = "t";
    request.task = "task";
    request.workflowId = workflowId;
    request.assignmentOverrides = std::move(assignments);
    return request;
}

void testEarlyPlanChecksOnlyTheAgentMembers()
{
    World w;
    InMemoryExecutionProfileRepository profiles;
    WorkflowRouter strict(profiles, w.catalog.providers, w.catalog.models, true);
    WorkflowRouter lenient(profiles, w.catalog.providers, w.catalog.models);

    // single-assignment Manifest: the only member is the agent
    const auto single = rosterRequest(kExecutionManifestWorkflowId, {assignmentFor("architect", w.localId, w.localModel, true, false, 0)});
    check(codeOf(strict.resolvePlan(single)) == "agent_admission.not_admitted", "single-assignment Manifest, not admitted: refused at plan resolution");
    check(messageOf(strict.resolvePlan(single)) == kNotAdmittedMessage, "...with the policy's own text");
    check(lenient.resolvePlan(single).success(), "...and the router without the requirement (default) still accepts it: the old behaviour");
    w.catalog.grant(w.localModel);
    check(strict.resolvePlan(single).success(), "after the grant the plan resolves");
    w.catalog.revoke(w.localModel);

    // a cloud member needs nothing
    const auto cloud = rosterRequest(kExecutionManifestWorkflowId, {assignmentFor("architect", w.cloudId, w.cloudModel, true, false, 0)});
    check(strict.resolvePlan(cloud).success(), "a cloud member is not asked for a permission");

    // legacy roster: only workspaceAccess members run an agent session
    const auto legacyPlain = rosterRequest(kExecutionProfileWorkflowId, {assignmentFor("architect", w.localId, w.localModel, true, false, 0)});
    check(strict.resolvePlan(legacyPlain).success(), "a legacy roster member without workspace access is an ordinary provider stage: not asked");
    const auto legacyAgent = rosterRequest(kExecutionProfileWorkflowId, {assignmentFor("architect", w.localId, w.localModel, true, true, 0)});
    check(codeOf(strict.resolvePlan(legacyAgent)) == "agent_admission.not_admitted", "a legacy roster member with workspace access is an agent: refused");

    // Manifest roster: the lead Architect and the workspace workers are agents, a plain member is not
    {
        World r;
        const ModelId leadModel = r.localModel;
        const ModelId workerModel = r.compatModel;
        const std::vector<StageModelAssignment> roster = {
            assignmentFor("lead", r.localId, leadModel, true, false, 0), assignmentFor("worker", r.compatId, workerModel, false, true, 1)};
        InMemoryExecutionProfileRepository emptyProfiles;
        WorkflowRouter router(emptyProfiles, r.catalog.providers, r.catalog.models, true);
        const auto request = rosterRequest(kExecutionManifestWorkflowId, roster);
        check(codeOf(router.resolvePlan(request)) == "agent_admission.not_admitted", "roster: neither lead nor worker admitted -> refused");
        r.catalog.grant(workerModel);
        check(codeOf(router.resolvePlan(request)) == "agent_admission.not_admitted", "roster: the lead (it plans, it needs no workspace) is still not admitted -> refused");
        r.catalog.grant(leadModel);
        check(router.resolvePlan(request).success(), "roster: both agents admitted -> resolved");
        r.catalog.revoke(workerModel);
        check(codeOf(router.resolvePlan(request)) == "agent_admission.not_admitted", "roster: a revoked worker -> refused");
    }

    // saved and default profiles
    {
        World r;
        InMemoryExecutionProfileRepository saved;
        ExecutionProfile profile;
        profile.id = "profile-1";
        profile.name = "Manifest profile";
        profile.workflowId = kExecutionManifestWorkflowId;
        profile.enabled = true;
        profile.isDefault = true;
        profile.assignments = {assignmentFor("architect", r.localId, r.localModel, true, false, 0)};
        must(saved.insert(profile), "insert the profile");
        WorkflowRouter router(saved, r.catalog.providers, r.catalog.models, true);
        StartRunRequest bySelection;
        bySelection.projectId = "project-1";
        bySelection.workflowId = kExecutionManifestWorkflowId;
        bySelection.executionProfileId = "profile-1";
        StartRunRequest byDefault = bySelection;
        byDefault.executionProfileId.reset();
        check(codeOf(router.resolvePlan(bySelection)) == "agent_admission.not_admitted", "a saved profile without the permission: refused");
        check(codeOf(router.resolvePlan(byDefault)) == "agent_admission.not_admitted", "the default profile without the permission: refused");
        r.catalog.grant(r.localModel);
        check(router.resolvePlan(bySelection).success() && router.resolvePlan(byDefault).success(), "both resolve after the grant");
        r.catalog.revoke(r.localModel);
        check(codeOf(router.resolvePlan(bySelection)) == "agent_admission.not_admitted", "a revoked permission is seen at the next resolution");
    }

    // the Mock plan never needs it
    StartRunRequest mock;
    mock.projectId = "project-1";
    check(strict.resolvePlan(mock).success(), "the Mock plan is not touched by the requirement");
}

void testRouteBuildersCoverRetryAndQueuedRuns()
{
    World w;
    const std::vector<StageModelAssignment> single = {assignmentFor("architect", w.localId, w.localModel, true, false, 0)};
    const auto singleRouting = ManifestRouting::fromAssignments(single);

    // the Run was admitted at plan time; later the permission is revoked (a Retry replays the frozen snapshot)
    w.catalog.grant(w.localModel);
    check(buildManifestRunRoutingContext(singleRouting, single, w.catalog.providers, w.catalog.models, 4096, true).success(),
        "while the permission holds the routing context builds");
    w.catalog.revoke(w.localModel);
    const auto refused = buildManifestRunRoutingContext(singleRouting, single, w.catalog.providers, w.catalog.models, 4096, true);
    check(codeOf(refused) == "agent_admission.not_admitted" && messageOf(refused) == kNotAdmittedMessage,
        "after the revoke the routing context is refused with the policy's own code and text (not under the umbrella route code)");
    check(buildManifestRunRoutingContext(singleRouting, single, w.catalog.providers, w.catalog.models, 4096).success(),
        "the default (false) builder is unchanged: it still builds");
    check(codeOf(buildTaskRouteResolver(singleRouting, single, w.catalog.providers, w.catalog.models, 4096, true)) == "agent_admission.not_admitted",
        "the task-route builder refuses too");
    check(buildTaskRouteResolver(singleRouting, single, w.catalog.providers, w.catalog.models, 4096).success(), "...and is unchanged by default");

    // a model that disappeared keeps the old umbrella code
    {
        std::vector<StageModelAssignment> gone = single;
        gone[0].modelId = "no-such-model";
        const auto goneRouting = ManifestRouting::fromAssignments(gone);
        check(codeOf(buildManifestRunRoutingContext(goneRouting, gone, w.catalog.providers, w.catalog.models, 4096, true))
                == kRouteResolutionFailedCode,
            "a vanished model is still the old route_resolution_failed");
    }

    // roster: the lead and every workspace worker count, a plain member does not
    World r;
    const ModelId leadModel = r.localModel;
    const ModelId workerModel = r.compatModel;
    const ProviderId plainProvider = r.cloudId;
    const std::vector<StageModelAssignment> roster = {
        assignmentFor("lead", r.localId, leadModel, true, false, 0),
        assignmentFor("worker", r.compatId, workerModel, false, true, 1),
        assignmentFor("plain", plainProvider, r.cloudModel, false, false, 2)};
    const auto rosterRouting = ManifestRouting::fromAssignments(roster);
    const auto build = [&] { return buildManifestRunRoutingContext(rosterRouting, roster, r.catalog.providers, r.catalog.models, 4096, true); };
    check(codeOf(build()) == "agent_admission.not_admitted", "roster routing: lead and worker not admitted -> refused");
    r.catalog.grant(workerModel);
    check(codeOf(build()) == "agent_admission.not_admitted", "roster routing: the lead alone is missing -> refused");
    r.catalog.grant(leadModel);
    check(build().success(), "roster routing: lead + worker admitted -> builds (the plain cloud member needs nothing)");
    r.catalog.revoke(workerModel);
    check(codeOf(build()) == "agent_admission.not_admitted", "roster routing: a revoked worker -> refused");
}

} // namespace

int main()
{
    try {
        testNotAdmittedAndRevokedAreRefusedBeforeTheInnerFactory();
        testStaleBindingUnknownTokenDisabledAndForeignRecords();
        testRequestIdentityKindSwapAndTheTwoArgumentBypass();
        testUnknownKindIsNeverCloud();
        testCloudKindsNeedNoPermissionAndAreDelegatedAsIs();
        testPinRejectsEveryOtherIdentityBeforeTheInnerSession();
        testPinForwardsSubmitUnchanged();
        testPinFactsAreOwnForARefusalAndDelegatedOnceOtherwise();
        testPinSizeFactsAreIndependentAndConsumedOnce();
        testPinOutlivesFactoryAndCatalogAndSessionsAreIndependent();
        testRevokeAndEditAfterIssueDoNotTouchTheOldPinButStopTheNextCreation();
        testBusyGateIsRefusedBeforeAnyRead();
        testGateChangeWhileTheInnerFactoryRunsDiscardsTheSession();
        testEarlyPlanChecksOnlyTheAgentMembers();
        testRouteBuildersCoverRetryAndQueuedRuns();
    } catch (const std::exception& failure) {
        std::cerr << "FATAL: " << failure.what() << '\n';
        return 2;
    }
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
