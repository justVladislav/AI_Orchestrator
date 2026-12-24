// L1-3b: the provider catalog and credential services with the ONE configuration gate (design sections 3.1a and 3.5, rule M),
// the address rules of create/update, the separate setCredentialReference, and legacy address bytes.
// Application-only: fake repositories and a fake credential store, no Qt, no HTTP, no SQL, no OS keychain, no network. All
// secrets are synthetic. Every expected value is written out by hand. Same harness as ProviderEndpoint_tests: its own check()
// and a real non-zero exit code. Everything is single-threaded: callbacks of the fakes run inside the service call, which makes
// "the gate is busy at this very moment" deterministic; this is NOT a multi-thread test (the primitive has its own).

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/providers/CredentialManagementService.hpp"
#include "ai/application/providers/ICredentialStore.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"

#include <chrono>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace ai::application;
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

constexpr const char* kSecret = "L1-3B-SYNTHETIC-SECRET";
const std::chrono::system_clock::time_point kT0 {std::chrono::milliseconds(1000)};

std::string show(const GateState& state)
{
    return "(" + std::to_string(state.epoch) + "," + std::to_string(state.mutating) + ")";
}

common::Error makeError(std::string code, std::string message)
{
    return {std::move(code), std::move(message)};
}

// ---- fakes ----------------------------------------------------------------------------------------------------------------

struct Events {
    std::vector<std::string> list;
    void add(std::string event) { list.push_back(std::move(event)); }
    [[nodiscard]] std::string joined() const
    {
        std::string text;
        for (const auto& event : list) text += (text.empty() ? "" : ",") + event;
        return text;
    }
};

// R1-B/C 3b: a model repository that records every WRITE attempt and lets a test look at the gates while the write is running
// (onWrite runs at the very start of each write call, before any refusal) or refuse every write (failWrite).
struct FakeModels final : IModelRepository {
    Events* events {nullptr};
    std::map<ModelId, Model> rows;
    int insertCalls {0};
    int updateCalls {0};
    int setDefaultCalls {0};
    int removeCalls {0};
    int grantCalls {0};
    int revokeCalls {0};
    int priceCalls {0};
    mutable int findCalls {0};
    mutable int ownerCalls {0};   // the narrow owner read (the recovery commands use it, never findById)

    std::function<void(const std::string&)> onWrite;
    std::optional<common::Error> failWrite;   // every write attempt answers this error and stores nothing
    std::optional<common::Error> failFind;    // the FULL read fails (a damaged row), the narrow owner read still works
    std::optional<common::Error> failOwner;   // the narrow owner read fails

    [[nodiscard]] int writeCalls() const
    {
        return insertCalls + updateCalls + setDefaultCalls + removeCalls + grantCalls + revokeCalls + priceCalls;
    }

    void enter(const char* op)
    {
        if (events) events->add(op);
        if (onWrite) onWrite(op);
    }

    common::Result<Model> insert(Model model) override
    {
        ++insertCalls;
        enter("insert-model");
        if (failWrite) return common::Result<Model>::failure(*failWrite);
        model.agentToolAdmission.clear();
        rows[model.id] = model;
        return common::Result<Model>::ok(model);
    }

    common::Result<Model> update(Model model) override
    {
        ++updateCalls;
        enter("update-model");
        if (failWrite) return common::Result<Model>::failure(*failWrite);
        const auto found = rows.find(model.id);
        if (found == rows.end()) return common::Result<Model>::failure(makeError("model.not_found", "Model not found"));
        model.agentToolAdmission = found->second.agentToolAdmission;
        found->second = model;
        return common::Result<Model>::ok(model);
    }

    [[nodiscard]] common::Result<std::optional<Model>> findById(const ModelId& id) const override
    {
        ++findCalls;
        if (failFind) return common::Result<std::optional<Model>>::failure(*failFind);
        const auto found = rows.find(id);
        if (found == rows.end()) return common::Result<std::optional<Model>>::ok(std::nullopt);
        return common::Result<std::optional<Model>>::ok(found->second);
    }

    [[nodiscard]] common::Result<std::optional<ProviderId>> findOwnerProviderId(const ModelId& id) const override
    {
        ++ownerCalls;
        if (failOwner) return common::Result<std::optional<ProviderId>>::failure(*failOwner);
        const auto found = rows.find(id);
        if (found == rows.end()) return common::Result<std::optional<ProviderId>>::ok(std::nullopt);
        return common::Result<std::optional<ProviderId>>::ok(std::optional<ProviderId>(found->second.providerId));
    }

    [[nodiscard]] common::Result<std::vector<Model>> listAll(const std::optional<ProviderId>& providerId) const override
    {
        std::vector<Model> all;
        for (const auto& [id, row] : rows) {
            if (!providerId.has_value() || row.providerId == *providerId) all.push_back(row);
        }
        return common::Result<std::vector<Model>>::ok(std::move(all));
    }

    common::Result<void> setDefaultModel(const ProviderId& providerId, const ModelId& modelId) override
    {
        ++setDefaultCalls;
        enter("set-default-model");
        if (failWrite) return common::Result<void>::failure(*failWrite);
        for (auto& [id, row] : rows) {
            if (row.providerId == providerId) row.isDefault = (id == modelId);
        }
        return common::Result<void>::ok();
    }

    common::Result<void> remove(const ModelId& id) override
    {
        ++removeCalls;
        enter("remove-model");
        if (failWrite) return common::Result<void>::failure(*failWrite);
        rows.erase(id);
        return common::Result<void>::ok();
    }

    common::Result<void> grantAgentToolAdmission(const AgentToolAdmissionGrant& grant) override
    {
        ++grantCalls;
        enter("grant-admission");
        if (failWrite) return common::Result<void>::failure(*failWrite);
        const auto found = rows.find(grant.modelId);
        if (found == rows.end()) return common::Result<void>::failure(makeError("model.not_found", "Model not found"));
        found->second.agentToolAdmission = grant.token;
        return common::Result<void>::ok();
    }

    common::Result<void> revokeAgentToolAdmission(const ModelId& id) override
    {
        ++revokeCalls;
        enter("revoke-admission");
        if (failWrite) return common::Result<void>::failure(*failWrite);
        const auto found = rows.find(id);
        if (found == rows.end()) return common::Result<void>::failure(makeError("model.not_found", "Model not found"));
        found->second.agentToolAdmission.clear();
        return common::Result<void>::ok();
    }

    common::Result<void> setPriceDeclaration(const ModelId& id, ModelPriceDeclaration declaration) override
    {
        ++priceCalls;
        enter("set-price-declaration");
        if (failWrite) return common::Result<void>::failure(*failWrite);
        const auto found = rows.find(id);
        if (found == rows.end()) return common::Result<void>::failure(makeError("model.not_found", "Model not found"));
        found->second.priceDeclaration = declaration;
        return common::Result<void>::ok();
    }
};

struct FakeProviders final : IProviderRepository {
    Events* events {nullptr};
    std::map<ProviderId, Provider> rows;
    int insertCalls {0};
    int updateCalls {0};
    mutable int findCalls {0};

    std::function<void(const Provider&)> onInsertWritten;   // after the row is stored, before insert() returns
    std::function<void(const Provider&)> onUpdateWritten;   // after the row is stored, before update() returns
    std::optional<common::Error> failFind;
    std::optional<common::Error> failInsert;
    std::optional<common::Error> failUpdate;
    bool throwOnUpdate {false};

    common::Result<Provider> insert(Provider provider) override
    {
        ++insertCalls;
        if (events) events->add("insert");
        if (failInsert) return common::Result<Provider>::failure(*failInsert);
        rows[provider.id] = provider;
        if (onInsertWritten) onInsertWritten(provider);
        return common::Result<Provider>::ok(provider);
    }

    common::Result<Provider> update(Provider provider) override
    {
        ++updateCalls;
        if (events) events->add("update");
        if (throwOnUpdate) throw std::runtime_error("update exploded");
        if (failUpdate) return common::Result<Provider>::failure(*failUpdate);
        if (rows.find(provider.id) == rows.end()) {
            return common::Result<Provider>::failure(makeError("provider.not_found", "Provider not found"));
        }
        rows[provider.id] = provider;
        if (onUpdateWritten) onUpdateWritten(provider);
        return common::Result<Provider>::ok(provider);
    }

    [[nodiscard]] common::Result<std::optional<Provider>> findById(const ProviderId& id) const override
    {
        ++findCalls;
        if (events) events->add("find");
        if (failFind) return common::Result<std::optional<Provider>>::failure(*failFind);
        const auto found = rows.find(id);
        if (found == rows.end()) return common::Result<std::optional<Provider>>::ok(std::nullopt);
        return common::Result<std::optional<Provider>>::ok(found->second);
    }

    [[nodiscard]] common::Result<std::vector<Provider>> listAll() const override
    {
        std::vector<Provider> all;
        for (const auto& [id, row] : rows) all.push_back(row);
        return common::Result<std::vector<Provider>>::ok(std::move(all));
    }
};

struct FakeStore final : ICredentialStore {
    Events* events {nullptr};
    std::map<std::string, std::string> secrets;
    int storeCalls {0};
    int removeCalls {0};

    std::function<void()> onStored;        // after the secret is written, before store() returns
    std::function<void()> onRemoveBegin;   // at the start of remove()
    std::optional<common::Error> failStore;
    std::optional<common::Error> failRemove;
    std::function<void()> storeThrows;     // throws from store()

    common::Result<void> store(const std::string& reference, const std::string& secret) override
    {
        ++storeCalls;
        if (events) events->add("store");
        if (storeThrows) storeThrows();
        if (failStore) return common::Result<void>::failure(*failStore);
        secrets[reference] = secret;
        if (onStored) onStored();
        return common::Result<void>::ok();
    }

    [[nodiscard]] common::Result<std::optional<std::string>> load(const std::string& reference) const override
    {
        const auto found = secrets.find(reference);
        if (found == secrets.end()) return common::Result<std::optional<std::string>>::ok(std::nullopt);
        return common::Result<std::optional<std::string>>::ok(found->second);
    }

    common::Result<void> remove(const std::string& reference) override
    {
        ++removeCalls;
        if (events) events->add("remove");
        if (onRemoveBegin) onRemoveBegin();
        if (failRemove) return common::Result<void>::failure(*failRemove);
        secrets.erase(reference);
        return common::Result<void>::ok();
    }
};

struct Env {
    Events events;
    FakeProviders providers;
    FakeModels models;
    FakeStore store;
    ProviderCatalogService catalog;
    CredentialManagementService credentials;

    Env()
        : catalog(providers, models)
        , credentials(store, catalog)
    {
        providers.events = &events;
        models.events = &events;
        store.events = &events;
    }

    // Model rows are seeded through the fake (never through the service), so a test starts with idle gates.
    Model seedModel(const std::string& id, const std::string& providerId, const std::string& apiModelId, bool enabled = true,
        bool isDefault = false)
    {
        Model model;
        model.id = id;
        model.providerId = providerId;
        model.apiModelId = apiModelId;
        model.displayName = apiModelId;
        model.enabled = enabled;
        model.isDefault = isDefault;
        model.createdAt = kT0;
        model.updatedAt = kT0;
        models.rows[id] = model;
        return model;
    }

    [[nodiscard]] GateState modelGate(const ProviderId& id) const { return catalog.modelConfigGate().read(id); }

    // Legacy/direct rows are seeded through the fake (never through the now validating createProvider).
    Provider seed(const std::string& id, const std::string& kind, const std::string& baseUrl, bool enabled = true,
        std::optional<std::string> reference = std::nullopt, const std::string& name = "Seeded")
    {
        Provider provider;
        provider.id = id;
        provider.name = name;
        provider.kind = kind;
        provider.baseUrl = baseUrl;
        provider.enabled = enabled;
        provider.credentialReference = std::move(reference);
        provider.createdAt = kT0;
        provider.updatedAt = kT0;
        providers.rows[id] = provider;
        return provider;
    }

    [[nodiscard]] GateState gate(const ProviderId& id) const { return catalog.configGate().read(id); }
};

void expectGate(const Env& env, const ProviderId& id, std::uint64_t epoch, std::uint32_t mutating, const std::string& what)
{
    const GateState actual = env.gate(id);
    const GateState expected {epoch, mutating};
    check(actual == expected, what + ": expected " + show(expected) + ", got " + show(actual));
}

void expectModelGate(const Env& env, const ProviderId& id, std::uint64_t epoch, std::uint32_t mutating, const std::string& what)
{
    const GateState actual = env.modelGate(id);
    const GateState expected {epoch, mutating};
    check(actual == expected, what + ": model gate expected " + show(expected) + ", got " + show(actual));
}

[[nodiscard]] bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

// ---- create -------------------------------------------------------------------------------------------------------------

void testCreateRules()
{
    struct Row {
        const char* kind;
        std::string input;
        const char* expectedCode;     // nullptr = accepted
        std::string expectedStored;   // when accepted
    };
    const std::vector<Row> rows = {
        {"local", "http://localhost:11434/v1", nullptr, "http://localhost:11434/v1"},
        {"local", "HTTP://LOCALHOST:11434/v1/", nullptr, "http://localhost:11434/v1"},
        {"openai_compatible", "HTTPS://LOCALHOST:443/V1/", nullptr, "https://localhost/V1"},
        {"local", "http://127.0.0.1/", nullptr, "http://127.0.0.1"},
        {"local", "http://[::1]:8080", nullptr, "http://[::1]:8080"},
        {"local", "", "provider.address_invalid", ""},
        {"local", "not a url", "provider.address_invalid", ""},
        {"openai_compatible", "http://localhost:11434/v1?x=1", "provider.address_invalid", ""},
        {"local", std::string("http://localhost:11434/v1") + std::string(1, '\0') + "tail", "provider.address_invalid", ""},
        {"local", "http://example.com/v1", "provider.address_policy_refused", ""},
        {"openai_compatible", "http://192.168.1.10:8080/v1", "provider.address_policy_refused", ""},
        {"openai", "not a url", nullptr, "not a url"},                  // cloud kinds keep the given bytes
        {"openai", "  HTTP://X/ ", nullptr, "  HTTP://X/ "},
        {"anthropic", "", nullptr, ""},
    };
    for (const Row& row : rows) {
        Env env;
        const auto created = env.catalog.createProvider({"Name", row.kind, row.input, true, std::nullopt});
        const std::string label = std::string(row.kind) + " [" + row.input + "]";
        if (row.expectedCode == nullptr) {
            check(created.success(), "create accepted: " + label);
            if (created.success()) {
                const auto stored = env.providers.rows.find(created.value());
                check(stored != env.providers.rows.end() && stored->second.baseUrl == row.expectedStored,
                    "create stores the expected bytes: " + label);
            }
            check(env.providers.insertCalls == 1, "create inserts exactly once: " + label);
        } else {
            check(!created.success() && created.error()->code == row.expectedCode,
                std::string("create refused with ") + row.expectedCode + ": " + label);
            check(env.providers.insertCalls == 0 && env.providers.rows.empty(), "a refused create writes nothing: " + label);
        }
    }

    // The existing checks keep their codes and still precede any write.
    {
        Env env;
        const auto emptyName = env.catalog.createProvider({"", "local", "http://localhost:11434/v1", true, std::nullopt});
        check(!emptyName.success() && emptyName.error()->code == "provider.empty_name", "empty name keeps its code");
        const auto badKind = env.catalog.createProvider({"X", "nope", "whatever", true, std::nullopt});
        check(!badKind.success() && badKind.error()->code == "provider.unknown_kind", "unknown kind keeps its code");
        check(env.providers.insertCalls == 0, "neither refusal wrote anything");
    }

    // The other request fields reach the row; the scope of the new id covers the insert.
    {
        Env env;
        GateState duringInsert;
        env.providers.onInsertWritten = [&](const Provider& provider) { duringInsert = env.gate(provider.id); };
        const auto created = env.catalog.createProvider({"Disabled", "openai", "https://x.invalid", false, std::string("ref-1")});
        check(created.success(), "create with flags");
        const Provider& row = env.providers.rows.at(created.value());
        check(!row.enabled && row.credentialReference == std::optional<std::string>("ref-1"), "enabled and reference are stored");
        check(duringInsert == (GateState {1, 1}), "the new id is mutating while it is inserted, got " + show(duringInsert));
        expectGate(env, created.value(), 2, 0, "after create the gate is idle at epoch 2");
    }
    // A failed insert closes its scope too.
    {
        Env env;
        env.providers.failInsert = makeError("persistence.write_failed", "insert failed");
        const auto created = env.catalog.createProvider({"X", "openai", "https://x.invalid", true, std::nullopt});
        check(!created.success() && created.error()->code == "persistence.write_failed", "an insert failure is returned unchanged");
    }
}

// ---- update ------------------------------------------------------------------------------------------------------------

void testLegacyAddressBytesSurviveUnrelatedUpdates()
{
    const std::vector<std::pair<std::string, std::string>> legacy = {
        {"empty", ""},
        {"not a url", "not a url"},
        {"uppercase non-canonical", "HTTP://LOCALHOST:80/V1/"},
        {"surrounding spaces", "  http://localhost:11434/v1  "},
        {"non-UTF-8 byte", std::string("http://localhost/") + std::string(1, '\xFF')},
        {"non-loopback", "http://example.com:8080/v1"},
        {"embedded NUL", std::string("http://localhost:11434/v1") + std::string(1, '\0') + "tail-after-nul"},
    };
    for (const char* kind : {"local", "openai_compatible", "openai", "anthropic"}) {
        for (const auto& [label, bytes] : legacy) {
            Env env;
            env.seed("p", kind, bytes, /*enabled=*/false, std::string("keep-ref"));
            const std::string where = std::string(kind) + " / " + label;
            const auto updated = env.catalog.updateProvider({"p", "Renamed", kind, bytes, std::string("keep-ref")});
            check(updated.success(), "a rename with unchanged address bytes succeeds: " + where);
            const Provider& row = env.providers.rows.at("p");
            check(row.baseUrl == bytes && row.baseUrl.size() == bytes.size(), "the address bytes are untouched: " + where);
            check(row.name == "Renamed", "the name changed: " + where);
            check(!row.enabled && row.createdAt == kT0, "enabled and createdAt are kept: " + where);
            check(row.updatedAt > kT0, "updatedAt moved: " + where);
            check(row.credentialReference == std::optional<std::string>("keep-ref"), "the reference is kept: " + where);
            check(env.providers.updateCalls == 1, "one write: " + where);
        }
    }
}

void testUpdateAddressAndKindChanges()
{
    // a. a changed, forbidden address of a configurable kind is refused without a write.
    {
        Env env;
        env.seed("p", "local", "not a url");
        const auto result = env.catalog.updateProvider({"p", "N", "local", "http://example.com/x", std::nullopt});
        check(!result.success() && result.error()->code == "provider.address_policy_refused", "a changed forbidden address is refused");
        check(env.providers.updateCalls == 0 && env.providers.rows.at("p").baseUrl == "not a url", "nothing was written");
    }
    // b. a changed valid address is stored canonically.
    {
        Env env;
        env.seed("p", "local", "not a url");
        check(env.catalog.updateProvider({"p", "N", "local", "HTTP://LOCALHOST:11434/V1/", std::nullopt}).success(), "valid change");
        check(env.providers.rows.at("p").baseUrl == "http://localhost:11434/V1", "the changed address is canonical");
    }
    // c. a kind change to a configurable kind validates even unchanged bytes.
    {
        Env env;
        env.seed("p", "openai", "not a url");
        const auto result = env.catalog.updateProvider({"p", "N", "local", "not a url", std::nullopt});
        check(!result.success() && result.error()->code == "provider.address_invalid", "openai -> local validates unchanged bytes");
        check(env.providers.updateCalls == 0, "and writes nothing");
    }
    // d. a kind change to a cloud kind keeps the bytes (no canonicalisation).
    {
        Env env;
        env.seed("p", "local", "HTTP://LOCALHOST:80/V1/");
        check(env.catalog.updateProvider({"p", "N", "openai", "HTTP://LOCALHOST:80/V1/", std::nullopt}).success(), "local -> openai");
        check(env.providers.rows.at("p").baseUrl == "HTTP://LOCALHOST:80/V1/", "the cloud kind keeps the legacy bytes");
        check(env.providers.rows.at("p").kind == "openai", "the kind changed");
    }
    // e. cloud -> configurable with a valid non-canonical address stores the canonical form.
    {
        Env env;
        env.seed("p", "openai", "HTTP://LOCALHOST:80/V1/");
        check(env.catalog.updateProvider({"p", "N", "openai_compatible", "HTTP://LOCALHOST:80/V1/", std::nullopt}).success(), "openai -> compatible");
        check(env.providers.rows.at("p").baseUrl == "http://localhost/V1", "validated and canonical after the kind change");
    }
    // f. a changed cloud address is stored as given.
    {
        Env env;
        env.seed("p", "anthropic", "https://api.anthropic.invalid");
        check(env.catalog.updateProvider({"p", "N", "anthropic", "whatever it is", std::nullopt}).success(), "cloud change");
        check(env.providers.rows.at("p").baseUrl == "whatever it is", "cloud semantics unchanged");
    }
    // g. a changed address that contains a NUL is refused for a configurable kind.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        const auto result = env.catalog.updateProvider({"p", "N", "local", std::string("http://localhost:11434/v1") + std::string(1, '\0') + "x", std::nullopt});
        check(!result.success() && result.error()->code == "provider.address_invalid", "a NEW address with a NUL is refused");
    }
    // h. existing error codes.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        const auto emptyName = env.catalog.updateProvider({"p", "", "local", "http://localhost:11434/v1", std::nullopt});
        check(!emptyName.success() && emptyName.error()->code == "provider.empty_name", "empty name");
        const auto badKind = env.catalog.updateProvider({"p", "N", "nope", "x", std::nullopt});
        check(!badKind.success() && badKind.error()->code == "provider.unknown_kind", "unknown kind");
        const auto missing = env.catalog.updateProvider({"absent", "N", "local", "http://localhost:11434/v1", std::nullopt});
        check(!missing.success() && missing.error()->code == "provider.not_found", "not found");
        env.providers.failFind = makeError("persistence.read_failed", "read failed");
        const auto readError = env.catalog.updateProvider({"p", "N", "local", "http://localhost:11434/v1", std::nullopt});
        check(!readError.success() && readError.error()->code == "persistence.read_failed", "a read error is returned unchanged");
        env.providers.failFind.reset();
        env.providers.failUpdate = makeError("persistence.write_failed", "write failed");
        const auto writeError = env.catalog.updateProvider({"p", "N", "local", "http://localhost:11434/v1", std::nullopt});
        check(!writeError.success() && writeError.error()->code == "persistence.write_failed", "a write error is returned unchanged");
    }
    // i. the gate: busy while the row is written, idle afterwards (also after refusals: a scope that opened closed again).
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        GateState during;
        env.providers.onUpdateWritten = [&](const Provider& provider) { during = env.gate(provider.id); };
        check(env.catalog.updateProvider({"p", "N", "local", "http://localhost:11434/v1", std::nullopt}).success(), "update");
        check(during == (GateState {1, 1}), "mutating while the row is written, got " + show(during));
        expectGate(env, "p", 2, 0, "idle after the update");
        static_cast<void>(env.catalog.updateProvider({"p", "N", "local", "http://example.com/x", std::nullopt}));
        expectGate(env, "p", 4, 0, "a refused update also leaves the gate idle with the epoch moved");
    }
}

void testSetCredentialReferenceChangesOnlyTheReference()
{
    Env env;
    env.seed("p", "local", "not a url", /*enabled=*/false, std::nullopt, "Seeded name");
    const auto set = env.catalog.setCredentialReference("p", std::string("provider:p"));
    check(set.success(), "setCredentialReference on a legacy-invalid address succeeds (no address validation)");
    const Provider& row = env.providers.rows.at("p");
    check(row.credentialReference == std::optional<std::string>("provider:p"), "the reference is set");
    check(row.name == "Seeded name" && row.kind == "local" && row.baseUrl == "not a url" && !row.enabled && row.createdAt == kT0,
        "name, kind, address, enabled and createdAt are untouched");
    check(row.updatedAt > kT0, "updatedAt moved");
    check(env.store.storeCalls == 0 && env.store.removeCalls == 0 && env.store.secrets.empty(), "the catalog never touches the store");
    expectGate(env, "p", 2, 0, "idle at epoch 2");

    check(env.catalog.setCredentialReference("p", std::nullopt).success(), "clearing the reference");
    check(!env.providers.rows.at("p").credentialReference.has_value(), "the reference is cleared");
    expectGate(env, "p", 4, 0, "idle at epoch 4");

    const auto missing = env.catalog.setCredentialReference("absent", std::string("x"));
    check(!missing.success() && missing.error()->code == "provider.not_found", "a missing provider is reported");
    env.providers.failUpdate = makeError("persistence.write_failed", "write failed");
    const auto failed = env.catalog.setCredentialReference("p", std::string("x"));
    check(!failed.success() && failed.error()->code == "persistence.write_failed", "a write error is returned unchanged");
    expectGate(env, "p", 6, 0, "a failed operation leaves the gate idle");
}

void testSetProviderEnabledIsCoveredByTheGate()
{
    Env env;
    env.seed("p", "local", "not a url", true);
    GateState during;
    env.providers.onUpdateWritten = [&](const Provider& provider) { during = env.gate(provider.id); };
    check(env.catalog.setProviderEnabled("p", false).success(), "disable");
    check(during == (GateState {1, 1}), "mutating while the row is written, got " + show(during));
    expectGate(env, "p", 2, 0, "idle afterwards");
    const Provider& row = env.providers.rows.at("p");
    check(!row.enabled && row.baseUrl == "not a url" && row.name == "Seeded", "only enabled changed; the legacy address is untouched");
    const auto missing = env.catalog.setProviderEnabled("absent", true);
    check(!missing.success() && missing.error()->code == "provider.not_found", "a missing provider is reported");
}

// ---- credentials: busy at the right moments ------------------------------------------------------------------------------

void testSetCredentialIsMutatingFromBeforeTheSecretToAfterTheMetadata()
{
    Env env;
    env.seed("p", "local", "not a url", false, std::nullopt, "Legacy");
    GateState atStore;
    GateState atMetadata;
    env.store.onStored = [&] { atStore = env.gate("p"); };
    env.providers.onUpdateWritten = [&](const Provider& provider) { atMetadata = env.gate(provider.id); };

    const auto result = env.credentials.setCredential("p", kSecret);
    check(result.success(), "setCredential succeeds on a provider with a legacy-invalid address");
    check(atStore == (GateState {1, 1}), "after the new secret is written but before store() returns the gate is busy, got " + show(atStore));
    check(atMetadata == (GateState {2, 2}), "while the metadata is written the nested scope is open too, got " + show(atMetadata));
    expectGate(env, "p", 4, 0, "after everything: idle, epoch 4");

    const Provider& row = env.providers.rows.at("p");
    check(row.credentialReference == std::optional<std::string>("provider:p"), "the reference points at provider:<id>");
    check(row.baseUrl == "not a url" && row.name == "Legacy" && !row.enabled, "address, name and enabled are untouched");
    check(env.store.secrets.at("provider:p") == kSecret, "the fake store holds the secret");
    check(env.store.storeCalls == 1 && env.providers.updateCalls == 1 && env.store.removeCalls == 0, "one store, one metadata write, no rollback");
    // The secret is written before the metadata update; the catalog sees only the reference.
    const std::string order = env.events.joined();
    check(order.find("store") < order.find("update"), "the secret is stored before the metadata is updated: " + order);
}

void testRemoveCredential()
{
    Env env;
    env.seed("p", "openai_compatible", "HTTP://LOCALHOST:80/V1/", true, std::string("provider:p"));
    env.store.secrets["provider:p"] = kSecret;
    GateState atRemove;
    GateState atMetadata;
    env.store.onRemoveBegin = [&] { atRemove = env.gate("p"); };
    env.providers.onUpdateWritten = [&](const Provider& provider) { atMetadata = env.gate(provider.id); };

    check(env.credentials.removeCredential("p").success(), "removeCredential succeeds");
    check(atRemove == (GateState {1, 1}), "busy when the store is asked to remove, got " + show(atRemove));
    check(atMetadata == (GateState {2, 2}), "busy (nested) while the reference is cleared, got " + show(atMetadata));
    expectGate(env, "p", 4, 0, "idle afterwards");
    check(!env.providers.rows.at("p").credentialReference.has_value() && env.store.secrets.empty(), "reference cleared and secret removed");
    check(env.providers.rows.at("p").baseUrl == "HTTP://LOCALHOST:80/V1/", "the legacy address bytes are untouched");

    // Idempotent without a reference: no store call, no metadata write, but the outer area still showed.
    Env bare;
    bare.seed("q", "local", "http://localhost:11434/v1");
    check(bare.credentials.removeCredential("q").success(), "nothing to remove is a success");
    check(bare.store.removeCalls == 0 && bare.providers.updateCalls == 0, "no store call and no write");
    expectGate(bare, "q", 2, 0, "the outer scope of the operation opened and closed");

    const auto missing = bare.credentials.removeCredential("absent");
    check(!missing.success() && missing.error()->code == "provider.not_found", "a missing provider is reported");
    const auto missingSet = bare.credentials.setCredential("absent", kSecret);
    check(!missingSet.success() && missingSet.error()->code == "provider.not_found", "a missing provider is reported for set");
    check(bare.store.storeCalls == 0, "no secret is stored for a missing provider");

    // Status is a pure read: it neither touches the store nor the gate.
    const GateState before = bare.gate("q");
    const auto status = bare.credentials.credentialStatus("q");
    check(status.success() && status.value() == CredentialStatus::NotConfigured, "status without a reference");
    check(bare.gate("q") == before, "reading the status does not move the gate");
}

// ---- credentials: failures and exceptions -------------------------------------------------------------------------------

void testCredentialFailuresKeepTheirCauseAndCloseEveryScope()
{
    // A. the provider cannot be read.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        env.providers.failFind = makeError("persistence.read_failed", "read failed");
        const auto result = env.credentials.setCredential("p", kSecret);
        check(!result.success() && result.error()->code == "persistence.read_failed", "A: the read error is returned");
        check(env.store.storeCalls == 0, "A: no secret stored");
        expectGate(env, "p", 2, 0, "A: idle");
    }
    // B. the store fails: metadata untouched.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        env.store.failStore = makeError("credential.store_failed", "store failed");
        const auto result = env.credentials.setCredential("p", kSecret);
        check(!result.success() && result.error()->code == "credential.store_failed", "B: the store error is returned");
        check(env.providers.updateCalls == 0 && !env.providers.rows.at("p").credentialReference.has_value(), "B: metadata untouched");
        expectGate(env, "p", 2, 0, "B: idle");
    }
    // C. the metadata update fails: the secret is rolled back INSIDE the outer scope, after the nested one closed.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        env.providers.failUpdate = makeError("persistence.write_failed", "write failed");
        GateState atRollback;
        env.store.onRemoveBegin = [&] { atRollback = env.gate("p"); };
        const auto result = env.credentials.setCredential("p", kSecret);
        check(!result.success() && result.error()->code == "persistence.write_failed", "C: the update error is returned");
        check(env.store.removeCalls == 1 && env.store.secrets.empty(), "C: the written secret was rolled back");
        check(atRollback == (GateState {3, 1}), "C: at the rollback the nested scope is closed but the outer one is still open, got " + show(atRollback));
        expectGate(env, "p", 4, 0, "C: idle afterwards");
        check(!env.providers.rows.at("p").credentialReference.has_value(), "C: metadata not claiming a secret");
    }
    // D. the rollback itself fails: the original error still wins (existing behaviour, D14 stays open).
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        env.providers.failUpdate = makeError("persistence.write_failed", "write failed");
        env.store.failRemove = makeError("credential.remove_failed", "remove failed");
        const auto result = env.credentials.setCredential("p", kSecret);
        check(!result.success() && result.error()->code == "persistence.write_failed", "D: still the update error");
        check(env.store.removeCalls == 1, "D: the rollback was attempted once");
        expectGate(env, "p", 4, 0, "D: idle");
    }
    // E. the store throws: the exception is the caller's, the gate is idle.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        env.store.storeThrows = [] { throw std::runtime_error("store exploded"); };
        bool caught = false;
        try {
            static_cast<void>(env.credentials.setCredential("p", kSecret));
        } catch (const std::runtime_error& error) {
            caught = std::string(error.what()) == "store exploded";
        }
        check(caught, "E: the store's exception propagates unchanged");
        expectGate(env, "p", 2, 0, "E: the scope was closed by the unwind");
        check(env.providers.updateCalls == 0, "E: no metadata write");
    }
    // F. the metadata update throws (current behaviour: no rollback on an exception; the secret stays stored).
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        env.providers.throwOnUpdate = true;
        bool caught = false;
        try {
            static_cast<void>(env.credentials.setCredential("p", kSecret));
        } catch (const std::runtime_error& error) {
            caught = std::string(error.what()) == "update exploded";
        }
        check(caught, "F: the repository's exception propagates unchanged");
        expectGate(env, "p", 4, 0, "F: both scopes were closed by the unwind");
        check(env.store.removeCalls == 0 && env.store.secrets.count("provider:p") == 1,
            "F: no rollback runs on an exception (existing behaviour, D14 stays open)");
    }
    // G. an overflow_error thrown by the STORE is not mistaken for the gate's exhaustion.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        env.store.storeThrows = [] { throw std::overflow_error("store overflow"); };
        bool asException = false;
        try {
            static_cast<void>(env.credentials.setCredential("p", kSecret));
        } catch (const std::overflow_error& error) {
            asException = std::string(error.what()) == "store overflow";
        }
        check(asException, "G: the store's overflow_error stays an exception (not converted into a gate-exhaustion error)");
        expectGate(env, "p", 2, 0, "G: idle");
    }
    // H. removing: the store fails -> metadata untouched.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1", true, std::string("provider:p"));
        env.store.failRemove = makeError("credential.remove_failed", "remove failed");
        const auto result = env.credentials.removeCredential("p");
        check(!result.success() && result.error()->code == "credential.remove_failed", "H: the store error is returned");
        check(env.providers.updateCalls == 0 && env.providers.rows.at("p").credentialReference.has_value(), "H: still Configured");
        expectGate(env, "p", 2, 0, "H: idle");
    }
    // I. removing: the secret is gone but clearing the reference fails -> the distinct code.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1", true, std::string("provider:p"));
        env.store.secrets["provider:p"] = kSecret;
        env.providers.failUpdate = makeError("persistence.write_failed", "write failed");
        const auto result = env.credentials.removeCredential("p");
        check(!result.success() && result.error()->code == "credential.metadata_clear_failed", "I: the distinct code");
        check(result.error().has_value() && contains(result.error()->message, "write failed"), "I: the cause is included");
        check(env.store.secrets.empty(), "I: the secret is gone");
        expectGate(env, "p", 4, 0, "I: idle");
    }
    // J. no error text of any of the paths above contains the synthetic secret.
    {
        Env env;
        env.seed("p", "local", "http://localhost:11434/v1");
        env.providers.failUpdate = makeError("persistence.write_failed", "write failed");
        const auto a = env.credentials.setCredential("p", kSecret);
        check(a.error().has_value() && !contains(a.error()->message, kSecret) && !contains(a.error()->code, kSecret), "J: set error has no secret");
        env.providers.failUpdate.reset();
        env.store.failStore = makeError("credential.store_failed", "store failed");
        const auto b = env.credentials.setCredential("p", kSecret);
        check(b.error().has_value() && !contains(b.error()->message, kSecret), "J: store error has no secret");
    }
}

// ---- gate exhaustion at the service boundary ----------------------------------------------------------------------------

void testGateExhaustionIsRefusedBeforeAnySideEffect()
{
    Env env;
    env.seed("full", "local", "http://localhost:11434/v1", true, std::string("provider:full"));
    env.seed("other", "local", "http://localhost:11434/v1");
    std::vector<std::unique_ptr<MutationScope>> fill;
    fill.reserve(65535);
    for (int i = 0; i < 65535; ++i) fill.push_back(std::make_unique<MutationScope>(env.catalog.configGate(), "full"));
    expectGate(env, "full", 65535, 65535, "the test gate is full");

    const auto expectExhausted = [&](const common::Result<void>& result, const std::string& what) {
        check(!result.success() && result.error()->code == "provider.config_gate_exhausted", what + ": provider.config_gate_exhausted");
        check(result.error().has_value() && !contains(result.error()->message, kSecret), what + ": no secret in the error");
    };
    expectExhausted(env.credentials.setCredential("full", kSecret), "setCredential");
    expectExhausted(env.credentials.removeCredential("full"), "removeCredential");
    expectExhausted(env.catalog.updateProvider({"full", "N", "local", "http://localhost:11434/v1", std::nullopt}), "updateProvider");
    expectExhausted(env.catalog.setCredentialReference("full", std::string("x")), "setCredentialReference");
    expectExhausted(env.catalog.setProviderEnabled("full", false), "setProviderEnabled");
    check(env.store.storeCalls == 0 && env.store.removeCalls == 0, "the store was never called");
    check(env.providers.updateCalls == 0 && env.providers.findCalls == 0, "the repository was never called (refused before any effect)");
    expectGate(env, "full", 65535, 65535, "the refusals changed nothing");

    // Another provider is unaffected.
    check(env.credentials.setCredential("other", kSecret).success(), "another provider still works while one is exhausted");

    fill.clear();
    expectGate(env, "full", 131070, 0, "after the area is released the gate is idle");
    check(env.credentials.setCredential("full", kSecret).success(), "and the provider works again");
    expectGate(env, "full", 131074, 0, "outer + nested scopes added four to the epoch");
}

// ---- R1-B/C 3b: the model-record gate -------------------------------------------------------------------------------------------
// A second, independent gate keyed by the OWNER's providerId. Every actual write attempt of the model catalog is inside a scope of it;
// requests refused by an input check or the owner lookup never open one; a refused or failed write still moves the epoch.

struct Outcome {
    bool ok {false};
    std::string code;
};

Outcome outcomeOf(const common::Result<void>& result)
{
    return {result.success(), result.success() ? std::string() : result.error()->code};
}

Outcome outcomeOf(const common::Result<ModelId>& result)
{
    return {result.success(), result.success() ? std::string() : result.error()->code};
}

// Provider "p" (local, owns md default, m1, m2, dis disabled, pm priced), "q" (owns qm), "c" (cloud, owns cm), and a model of a missing provider.
void seedModelWorld(Env& env)
{
    env.seed("p", "local", "http://localhost:11434/v1");
    env.seed("q", "local", "http://localhost:11434/v1");
    env.seed("c", "openai", "https://api.openai.com/v1");
    env.seedModel("md", "p", "md-api", true, true);
    env.seedModel("m1", "p", "m1-api");
    env.seedModel("m2", "p", "m2-api");
    env.seedModel("dis", "p", "dis-api", false);
    env.seedModel("pm", "p", "pm-api");
    env.models.rows["pm"].inputPriceMicrosPerMillionTokens = 5;
    env.seedModel("qm", "q", "qm-api");
    env.seedModel("cm", "c", "cm-api");
    env.seedModel("orphan", "ghost", "orphan-api");
}

struct ModelOp {
    const char* name;
    std::function<Outcome(Env&)> run;
};

// Each of the eight write commands, in a form that succeeds on the seeded world and stores/changes only what it must.
std::vector<ModelOp> modelWriteOps()
{
    std::vector<ModelOp> ops;
    ops.push_back({"createModel", [](Env& env) {
        CreateModelRequest request;
        request.providerId = "p";
        request.apiModelId = "new-api";
        return outcomeOf(env.catalog.createModel(request));
    }});
    ops.push_back({"updateModel", [](Env& env) {
        UpdateModelRequest request;
        request.id = "m1";
        request.apiModelId = "m1-renamed";
        return outcomeOf(env.catalog.updateModel(request));
    }});
    ops.push_back({"setModelEnabled", [](Env& env) { return outcomeOf(env.catalog.setModelEnabled("m1", false)); }});
    ops.push_back({"grant admission", [](Env& env) { return outcomeOf(env.catalog.setModelAgentToolAdmission("m1", true)); }});
    ops.push_back({"revoke admission", [](Env& env) { return outcomeOf(env.catalog.setModelAgentToolAdmission("m1", false)); }});
    ops.push_back({"setModelPriceDeclaration", [](Env& env) {
        return outcomeOf(env.catalog.setModelPriceDeclaration("m1", ModelPriceDeclaration::ExplicitFree));
    }});
    ops.push_back({"setDefaultModel", [](Env& env) { return outcomeOf(env.catalog.setDefaultModel("p", "m1")); }});
    ops.push_back({"deleteModel", [](Env& env) { return outcomeOf(env.catalog.deleteModel("m2")); }});
    return ops;
}

void testEveryModelWriteIsCoveredByTheModelGate()
{
    for (const auto& op : modelWriteOps()) {
        Env env;
        seedModelWorld(env);
        const std::string who = std::string(op.name) + ": ";
        expectModelGate(env, "p", 0, 0, who + "idle before");

        bool called = false;
        GateState modelInside;
        GateState providerInside;
        GateState otherModelInside;
        env.models.onWrite = [&](const std::string&) {
            called = true;
            modelInside = env.modelGate("p");
            providerInside = env.gate("p");
            otherModelInside = env.modelGate("q");
        };
        const Outcome outcome = op.run(env);

        check(outcome.ok, who + "succeeds, code '" + outcome.code + "'");
        check(called && env.models.writeCalls() == 1, who + "exactly one repository write attempt");
        check(modelInside == (GateState {1, 1}), who + "inside the write the owner's model gate is open: " + show(modelInside));
        check(providerInside == (GateState {0, 0}), who + "the provider gate of the owner is untouched inside the write");
        check(otherModelInside == (GateState {0, 0}), who + "another provider's model gate is untouched inside the write");
        expectModelGate(env, "p", 2, 0, who + "closed after the write");
        expectGate(env, "p", 0, 0, who + "the provider gate stayed idle");
        expectModelGate(env, "q", 0, 0, who + "another provider's model gate stayed idle");
    }
}

void testARefusedRepositoryWriteStillChangesTheEpochAndKeepsItsCode()
{
    const common::Error refusal = makeError("persistence.write_failed", "synthetic write failure");
    for (const auto& op : modelWriteOps()) {
        Env env;
        seedModelWorld(env);
        const std::string who = std::string(op.name) + " refused: ";
        env.models.failWrite = refusal;
        GateState inside;
        env.models.onWrite = [&](const std::string&) { inside = env.modelGate("p"); };

        const Outcome first = op.run(env);
        check(!first.ok && first.code == "persistence.write_failed", who + "the repository's code is returned unchanged: '" + first.code + "'");
        check(env.models.writeCalls() == 1, who + "one attempt");
        check(inside == (GateState {1, 1}), who + "the scope was open during the attempt: " + show(inside));
        expectModelGate(env, "p", 2, 0, who + "closed, and the epoch moved although nothing was stored");
        expectGate(env, "p", 0, 0, who + "the provider gate is untouched");

        const Outcome second = op.run(env);
        check(!second.ok && env.models.writeCalls() == 2, who + "a repeated attempt is another attempt");
        expectModelGate(env, "p", 4, 0, who + "every attempt adds to the epoch");
    }

    // The stored rows did not change either.
    Env env;
    seedModelWorld(env);
    env.models.failWrite = refusal;
    check(!env.catalog.setModelEnabled("m1", false).success() && env.models.rows.at("m1").enabled, "a refused disable leaves the model enabled");
    check(!env.catalog.setDefaultModel("p", "m1").success() && env.models.rows.at("md").isDefault && !env.models.rows.at("m1").isDefault,
        "a refused default change keeps the old default");
    check(!env.catalog.deleteModel("m2").success() && env.models.rows.count("m2") == 1, "a refused delete keeps the row");

    // The grant keeps its conflict code and still opens the scope.
    Env conflict;
    seedModelWorld(conflict);
    conflict.models.failWrite = makeError("agent_admission.conflict", "changed meanwhile");
    const auto grant = conflict.catalog.setModelAgentToolAdmission("m1", true);
    check(!grant.success() && grant.error()->code == "agent_admission.conflict", "a grant conflict keeps its code");
    expectModelGate(conflict, "p", 2, 0, "a grant conflict still moved the model gate");
}

void testRefusedRequestsNeverOpenTheModelGate()
{
    struct Refusal {
        const char* name;
        std::function<Outcome(Env&)> run;
        const char* code;
    };
    const std::vector<Refusal> refusals = {
        {"create: empty apiModelId", [](Env& env) { CreateModelRequest r; r.providerId = "p"; return outcomeOf(env.catalog.createModel(r)); },
            "model.empty_api_model_id"},
        {"create: unknown provider", [](Env& env) { CreateModelRequest r; r.providerId = "nobody"; r.apiModelId = "x"; return outcomeOf(env.catalog.createModel(r)); },
            "provider.not_found"},
        {"create: duplicate apiModelId", [](Env& env) { CreateModelRequest r; r.providerId = "p"; r.apiModelId = "m1-api"; return outcomeOf(env.catalog.createModel(r)); },
            "model.duplicate_api_model_id"},
        {"update: empty apiModelId", [](Env& env) { UpdateModelRequest r; r.id = "m1"; return outcomeOf(env.catalog.updateModel(r)); },
            "model.empty_api_model_id"},
        {"update: unknown model", [](Env& env) { UpdateModelRequest r; r.id = "nope"; r.apiModelId = "x"; return outcomeOf(env.catalog.updateModel(r)); },
            "model.not_found"},
        {"update: duplicate apiModelId", [](Env& env) { UpdateModelRequest r; r.id = "m2"; r.apiModelId = "m1-api"; return outcomeOf(env.catalog.updateModel(r)); },
            "model.duplicate_api_model_id"},
        {"enable: unknown model", [](Env& env) { return outcomeOf(env.catalog.setModelEnabled("nope", true)); }, "model.not_found"},
        {"enable: disabling the default", [](Env& env) { return outcomeOf(env.catalog.setModelEnabled("md", false)); },
            "model.default_must_stay_enabled"},
        {"grant: unknown model", [](Env& env) { return outcomeOf(env.catalog.setModelAgentToolAdmission("nope", true)); }, "model.not_found"},
        {"grant: the owner provider is missing", [](Env& env) { return outcomeOf(env.catalog.setModelAgentToolAdmission("orphan", true)); },
            "provider.not_found"},
        {"grant: a cloud provider", [](Env& env) { return outcomeOf(env.catalog.setModelAgentToolAdmission("cm", true)); },
            "agent_admission.not_applicable"},
        {"revoke: unknown model", [](Env& env) { return outcomeOf(env.catalog.setModelAgentToolAdmission("nope", false)); }, "model.not_found"},
        {"price: an unknown enum value", [](Env& env) {
             return outcomeOf(env.catalog.setModelPriceDeclaration("m1", static_cast<ModelPriceDeclaration>(77)));
         }, "model.price_declaration_invalid"},
        {"price: unknown model (unspecified)", [](Env& env) { return outcomeOf(env.catalog.setModelPriceDeclaration("nope", ModelPriceDeclaration::Unspecified)); },
            "model.not_found"},
        {"price: unknown model (free)", [](Env& env) { return outcomeOf(env.catalog.setModelPriceDeclaration("nope", ModelPriceDeclaration::ExplicitFree)); },
            "model.not_found"},
        {"price: free over a priced model", [](Env& env) { return outcomeOf(env.catalog.setModelPriceDeclaration("pm", ModelPriceDeclaration::ExplicitFree)); },
            "model.price_conflicts_with_free_declaration"},
        {"default: unknown model", [](Env& env) { return outcomeOf(env.catalog.setDefaultModel("p", "nope")); }, "model.not_found"},
        {"default: another provider's model", [](Env& env) { return outcomeOf(env.catalog.setDefaultModel("q", "m1")); }, "model.provider_mismatch"},
        {"default: a disabled model", [](Env& env) { return outcomeOf(env.catalog.setDefaultModel("p", "dis")); },
            "model.disabled_cannot_be_default"},
        {"delete: unknown model", [](Env& env) { return outcomeOf(env.catalog.deleteModel("nope")); }, "model.not_found"},
        {"delete: the default", [](Env& env) { return outcomeOf(env.catalog.deleteModel("md")); }, "model.default_cannot_be_deleted"},
    };
    for (const auto& refusal : refusals) {
        Env env;
        seedModelWorld(env);
        const Outcome outcome = refusal.run(env);
        const std::string who = std::string(refusal.name) + ": ";
        check(!outcome.ok && outcome.code == refusal.code, who + "the code is '" + refusal.code + "', got '" + outcome.code + "'");
        check(env.models.writeCalls() == 0, who + "no repository write was attempted");
        for (const char* owner : {"p", "q", "c", "ghost", "nobody"}) {
            expectModelGate(env, owner, 0, 0, who + "no model scope for " + owner);
            expectGate(env, owner, 0, 0, who + "no provider scope for " + owner);
        }
    }

    // A failed full read of the model is decided before the scope, with the repository's own code. The two recovery commands (revoke,
    // Unspecified) never use the full read, so they are not among the refused ones (see testTheRecoveryCommandsNeedOnlyTheOwnerRead).
    Env env;
    seedModelWorld(env);
    env.models.failFind = makeError("persistence.read_failed", "synthetic read failure");
    for (const auto& op : modelWriteOps()) {
        const std::string name = op.name;
        if (name == "createModel") continue;        // a create has no model to look up (its owner is the request's provider)
        if (name == "revoke admission") continue;   // recovery command: the owner id only
        const Outcome outcome = op.run(env);
        check(!outcome.ok && outcome.code == "persistence.read_failed", name + ": an unreadable model is refused with the read code, got '" + outcome.code + "'");
    }
    check(env.models.writeCalls() == 0, "no write was attempted while the model could not be read");
    expectModelGate(env, "p", 0, 0, "...and the model gate stayed idle");
}

// The two recovery commands - revoke of an admission and Unspecified of a price declaration - must still work on a row whose FULL read
// fails (a damaged admission or price column): they learn the owner through the narrow read only.
void testTheRecoveryCommandsNeedOnlyTheOwnerRead()
{
    Env env;
    seedModelWorld(env);
    env.models.failFind = makeError("persistence.invalid_data", "synthetic damaged row");
    env.models.rows.at("m1").agentToolAdmission = "damaged";
    env.models.rows.at("m1").priceDeclaration = ModelPriceDeclaration::ExplicitFree;

    check(env.catalog.setModelAgentToolAdmission("m1", false).success(), "revoke works while the full read of the model fails");
    check(env.models.rows.at("m1").agentToolAdmission.empty(), "...and cleared the value");
    expectModelGate(env, "p", 2, 0, "revoke: only the model gate of the owner moved");
    check(env.catalog.setModelPriceDeclaration("m1", ModelPriceDeclaration::Unspecified).success(),
        "Unspecified works while the full read of the model fails");
    check(env.models.rows.at("m1").priceDeclaration == ModelPriceDeclaration::Unspecified, "...and reset the declaration");
    expectModelGate(env, "p", 4, 0, "Unspecified: only the model gate of the owner moved");
    expectGate(env, "p", 0, 0, "the provider gate was never touched");
    expectModelGate(env, "q", 0, 0, "another owner is untouched");
    check(env.models.findCalls == 0 && env.models.ownerCalls == 2, "both used the narrow read only (no full read at all)");

    // ExplicitFree keeps the full read and the rate check: it is refused with the damaged-row code, before any scope.
    const auto freeResult = env.catalog.setModelPriceDeclaration("m1", ModelPriceDeclaration::ExplicitFree);
    check(!freeResult.success() && freeResult.error()->code == "persistence.invalid_data", "ExplicitFree still needs the full read");
    check(env.models.findCalls == 1, "...which it made once");
    expectModelGate(env, "p", 4, 0, "...and opened nothing");

    // The narrow read failing is refused before the scope, with its own code, for exactly these two commands.
    env.models.failOwner = makeError("persistence.read_failed", "synthetic owner read failure");
    const int writes = env.models.writeCalls();
    const auto revoke = env.catalog.setModelAgentToolAdmission("m1", false);
    check(!revoke.success() && revoke.error()->code == "persistence.read_failed", "revoke: an unreadable owner keeps the read code");
    const auto reset = env.catalog.setModelPriceDeclaration("m1", ModelPriceDeclaration::Unspecified);
    check(!reset.success() && reset.error()->code == "persistence.read_failed", "Unspecified: an unreadable owner keeps the read code");
    check(env.models.writeCalls() == writes, "...with no write attempted");
    expectModelGate(env, "p", 4, 0, "...and no scope opened");

    // Unknown model through the narrow read: the same code as before.
    env.models.failOwner.reset();
    const auto missing = env.catalog.setModelAgentToolAdmission("nope", false);
    check(!missing.success() && missing.error()->code == "model.not_found", "revoke of an unknown model: model.not_found");
    const auto missingPrice = env.catalog.setModelPriceDeclaration("nope", ModelPriceDeclaration::Unspecified);
    check(!missingPrice.success() && missingPrice.error()->code == "model.not_found", "Unspecified of an unknown model: model.not_found");
    expectModelGate(env, "p", 4, 0, "...opening nothing");
}

void testRevokeAndRegrantOfTheSameAdmissionMoveTheEpoch()
{
    Env env;
    seedModelWorld(env);
    expectModelGate(env, "p", 0, 0, "start");

    check(env.catalog.setModelAgentToolAdmission("m1", true).success(), "grant");
    const std::string token = env.models.rows.at("m1").agentToolAdmission;
    check(!token.empty(), "the grant stored a token");
    expectModelGate(env, "p", 2, 0, "grant");

    check(env.catalog.setModelAgentToolAdmission("m1", false).success(), "revoke");
    check(env.models.rows.at("m1").agentToolAdmission.empty(), "the revoke cleared the token");
    expectModelGate(env, "p", 4, 0, "revoke");

    check(env.catalog.setModelAgentToolAdmission("m1", true).success(), "grant again");
    check(env.models.rows.at("m1").agentToolAdmission == token, "the same stored identity gives the same admission");
    expectModelGate(env, "p", 6, 0, "re-grant: the gate differs from the one read after the first grant although the token is equal");

    check(env.catalog.setModelAgentToolAdmission("m1", true).success(), "granting what is already stored succeeds");
    expectModelGate(env, "p", 8, 0, "an idempotent grant is still a write attempt");

    check(env.catalog.setModelAgentToolAdmission("m1", false).success() && env.catalog.setModelAgentToolAdmission("m1", false).success(),
        "revoking twice succeeds");
    expectModelGate(env, "p", 12, 0, "each revoke is a write attempt, also when the value is already empty");
    expectGate(env, "p", 0, 0, "the provider gate was never touched by admission");

    // The revoke path needs no Provider record: it neither reads the provider nor depends on its state.
    check(env.catalog.setModelAgentToolAdmission("m1", true).success(), "grant before the provider disappears");
    const int providerReads = env.providers.findCalls;
    env.providers.rows.erase("p");
    check(env.catalog.setModelAgentToolAdmission("m1", false).success(), "revoke works without the provider row");
    check(env.providers.findCalls == providerReads, "revoke did not read the provider");
    check(env.models.rows.at("m1").agentToolAdmission.empty(), "...and cleared the token");
    expectModelGate(env, "p", 16, 0, "grant and revoke added four more");

    // An unreadable owner: the repository's code, no revoke attempt, no scope.
    env.models.failOwner = makeError("persistence.read_failed", "synthetic read failure");
    const auto unreadable = env.catalog.setModelAgentToolAdmission("m1", false);
    check(!unreadable.success() && unreadable.error()->code == "persistence.read_failed", "revoke of an unreadable owner keeps the read code");
    expectModelGate(env, "p", 16, 0, "...and opened nothing");
}

void testTheTwoGatesAndTheOwnersAreIndependent()
{
    Env env;
    seedModelWorld(env);

    check(env.catalog.setModelEnabled("m1", false).success(), "a model write of p");
    expectModelGate(env, "p", 2, 0, "p model gate");
    expectGate(env, "p", 0, 0, "p provider gate");
    expectModelGate(env, "q", 0, 0, "q model gate");
    expectGate(env, "q", 0, 0, "q provider gate");

    check(env.catalog.setModelEnabled("qm", false).success(), "a model write of q");
    expectModelGate(env, "q", 2, 0, "q model gate");
    expectModelGate(env, "p", 2, 0, "p model gate is unchanged by a write of q");

    check(env.credentials.setCredential("p", kSecret).success(), "a credential write of p");
    const GateState providerAfterCredential = env.gate("p");
    check(providerAfterCredential.epoch > 0 && providerAfterCredential.mutating == 0, "the credential write moved the provider gate");
    expectModelGate(env, "p", 2, 0, "...and left the model gate alone");

    check(env.catalog.setProviderEnabled("p", false).success(), "a provider write of p");
    expectGate(env, "p", providerAfterCredential.epoch + 2, 0, "the provider write moved the provider gate by one scope");
    expectModelGate(env, "p", 2, 0, "...and left the model gate alone");
    expectGate(env, "q", 0, 0, "q provider gate is untouched");

    // Open areas of one gate neither block nor change the other.
    {
        std::optional<MutationScope> providerScope;
        check(!env.catalog.openMutationScope(providerScope, "p").has_value(), "a provider scope of p is open");
        const GateState providerOpen = env.gate("p");
        check(providerOpen.mutating == 1, "the provider gate shows one open scope");
        check(env.catalog.setModelEnabled("m2", false).success(), "a model write inside an open provider scope");
        check(env.gate("p") == providerOpen, "the provider gate did not move");
        expectModelGate(env, "p", 4, 0, "the model gate moved by one scope");
    }
    {
        std::optional<MutationScope> modelScope;
        modelScope.emplace(env.catalog.modelConfigGate(), "p");
        expectModelGate(env, "p", 5, 1, "a model scope of p is open");
        const GateState before = env.gate("p");
        check(env.catalog.setProviderEnabled("p", true).success(), "a provider write inside an open model scope");
        expectGate(env, "p", before.epoch + 2, 0, "the provider gate moved by one scope");
        expectModelGate(env, "p", 5, 1, "the open model scope is unchanged");
    }
    expectModelGate(env, "p", 6, 0, "the model scope closed");
}

void testModelGateExhaustionIsRefusedBeforeTheWriteAndOnlyForThatGate()
{
    {
        Env env;
        seedModelWorld(env);
        std::vector<std::unique_ptr<MutationScope>> fill;
        fill.reserve(65535);
        for (int i = 0; i < 65535; ++i) fill.push_back(std::make_unique<MutationScope>(env.catalog.modelConfigGate(), "p"));
        expectModelGate(env, "p", 65535, 65535, "the model gate of p is full");

        for (const auto& op : modelWriteOps()) {
            const Outcome outcome = op.run(env);
            check(!outcome.ok && outcome.code == "model.config_gate_exhausted",
                std::string(op.name) + ": model.config_gate_exhausted, got '" + outcome.code + "'");
        }
        check(env.models.writeCalls() == 0, "no repository write was attempted");
        expectModelGate(env, "p", 65535, 65535, "the refusals changed nothing");
        expectGate(env, "p", 0, 0, "the provider gate of p is untouched");

        check(env.catalog.setProviderEnabled("p", false).success(), "the provider of p can still be written");
        check(env.catalog.setModelEnabled("qm", false).success(), "another provider's models can still be written");
        expectModelGate(env, "q", 2, 0, "q model gate");

        fill.clear();
        expectModelGate(env, "p", 131070, 0, "after the area is released the gate is idle");
        check(env.catalog.setModelEnabled("m1", false).success(), "and the models of p work again");
        expectModelGate(env, "p", 131072, 0, "one scope added two");
    }
    {
        // The other way round: a full provider gate does not block model writes of that provider.
        Env env;
        seedModelWorld(env);
        std::vector<std::unique_ptr<MutationScope>> fill;
        fill.reserve(65535);
        for (int i = 0; i < 65535; ++i) fill.push_back(std::make_unique<MutationScope>(env.catalog.configGate(), "p"));
        expectGate(env, "p", 65535, 65535, "the provider gate of p is full");
        check(env.catalog.setModelEnabled("m1", false).success(), "a model write of p works while its provider gate is full");
        expectModelGate(env, "p", 2, 0, "the model gate moved");
        const auto refused = env.catalog.setProviderEnabled("p", false);
        check(!refused.success() && refused.error()->code == "provider.config_gate_exhausted", "the provider write keeps its own code");
        expectGate(env, "p", 65535, 65535, "the provider gate is unchanged");
    }
}

// ---- stale copies and the documented limit ------------------------------------------------------------------------------

void testReferenceUpdateDoesNotOverwriteFreshFields()
{
    Env env;
    env.seed("p", "local", "http://localhost:11434/v1", true, std::nullopt, "Old name");
    // Another writer changes unrelated fields while the secret is being stored (deterministic single-thread callback).
    env.store.onStored = [&] {
        Provider& row = env.providers.rows.at("p");
        row.name = "Edited meanwhile";
        row.baseUrl = "http://localhost:9999/v1";
        row.enabled = false;
    };
    check(env.credentials.setCredential("p", kSecret).success(), "setCredential");
    const Provider& row = env.providers.rows.at("p");
    check(row.name == "Edited meanwhile" && row.baseUrl == "http://localhost:9999/v1" && !row.enabled,
        "fields changed meanwhile are NOT overwritten with the copy read before the secret was stored");
    check(row.credentialReference == std::optional<std::string>("provider:p"), "the reference is set");
}

void testExternalStoreChangeIsNotSeenByTheGate()
{
    // Documented limit: the gate tracks changes made through these services in this process only.
    Env env;
    env.seed("p", "local", "http://localhost:11434/v1", true, std::string("provider:p"));
    env.store.secrets["provider:p"] = "first";
    const GateState before = env.gate("p");
    env.store.secrets["provider:p"] = "replaced behind the service's back";
    check(env.gate("p") == before, "a store change that bypasses the services leaves the epoch unchanged (documented limit)");
}

void testStaticContract()
{
    static_assert(!std::is_copy_constructible_v<ProviderCatalogService>, "the catalog owns the gate: not copyable");
    static_assert(!std::is_move_constructible_v<ProviderCatalogService>, "the catalog owns the gate: not movable");
    static_assert(!std::is_copy_assignable_v<ProviderCatalogService>, "the catalog owns the gate: not assignable");
    Env env;
    // The credential service uses the catalog's gate, not one of its own: its outer scope shows on the catalog's gate.
    check(env.credentials.removeCredential("nobody").success() == false, "unknown provider");
    expectGate(env, "nobody", 2, 0, "the credential service's scope is visible on the catalog's gate");
    // Const access is read-only.
    const ProviderCatalogService& readOnly = env.catalog;
    check(readOnly.configGate().read("nobody") == (GateState {2, 0}), "the const accessor reads the same gate");
    check(&readOnly.configGate() == &env.catalog.configGate(), "const and non-const accessors are the same gate");
    // R1-B/C 3b: the model gate is a second object, with its own accessors; the credential service does not touch it.
    check(&env.catalog.modelConfigGate() != &env.catalog.configGate(), "the model gate is not the provider gate");
    check(&readOnly.modelConfigGate() == &env.catalog.modelConfigGate(), "const and non-const model-gate accessors are the same gate");
    check(readOnly.modelConfigGate().read("nobody") == (GateState {0, 0}), "the credential service's scope is NOT visible on the model gate");
}

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"create rules", testCreateRules},
        {"legacy address bytes survive unrelated updates", testLegacyAddressBytesSurviveUnrelatedUpdates},
        {"update address and kind changes", testUpdateAddressAndKindChanges},
        {"setCredentialReference changes only the reference", testSetCredentialReferenceChangesOnlyTheReference},
        {"setProviderEnabled is covered by the gate", testSetProviderEnabledIsCoveredByTheGate},
        {"setCredential is mutating from before the secret to after the metadata", testSetCredentialIsMutatingFromBeforeTheSecretToAfterTheMetadata},
        {"removeCredential", testRemoveCredential},
        {"credential failures keep their cause and close every scope", testCredentialFailuresKeepTheirCauseAndCloseEveryScope},
        {"gate exhaustion is refused before any side effect", testGateExhaustionIsRefusedBeforeAnySideEffect},
        {"every model write is covered by the model gate", testEveryModelWriteIsCoveredByTheModelGate},
        {"a refused repository write still changes the epoch and keeps its code", testARefusedRepositoryWriteStillChangesTheEpochAndKeepsItsCode},
        {"refused requests never open the model gate", testRefusedRequestsNeverOpenTheModelGate},
        {"the recovery commands need only the owner read", testTheRecoveryCommandsNeedOnlyTheOwnerRead},
        {"revoke and re-grant of the same admission move the epoch", testRevokeAndRegrantOfTheSameAdmissionMoveTheEpoch},
        {"the two gates and the owners are independent", testTheTwoGatesAndTheOwnersAreIndependent},
        {"model gate exhaustion is refused before the write and only for that gate", testModelGateExhaustionIsRefusedBeforeTheWriteAndOnlyForThatGate},
        {"a reference update does not overwrite fresh fields", testReferenceUpdateDoesNotOverwriteFreshFields},
        {"an external store change is not seen by the gate", testExternalStoreChangeIsNotSeenByTheGate},
        {"static contract", testStaticContract},
    };
    int exceptions = 0;
    for (const auto& [name, run] : tests) {
        const int failuresBefore = failures;
        try {
            run();
        } catch (const std::exception& error) {
            ++exceptions;
            std::cerr << "EXCEPTION in '" << name << "': " << error.what() << '\n';
        }
        std::cout << (failures != failuresBefore ? "[FAIL] " : "[PASS] ") << name << '\n';
    }
    std::cout << "ProviderCatalogMutation_tests: " << checks << " checks, " << failures << " failures, " << exceptions << " exceptions\n";
    if (exceptions != 0) return 3;
    return failures == 0 ? 0 : 1;
}
