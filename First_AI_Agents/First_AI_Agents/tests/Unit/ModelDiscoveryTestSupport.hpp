#pragma once

// L1-4b test support: independent fakes for the ports the discovery adapter depends on (provider repository, model
// repository, credential store, IHttpClient). Header-only; no Qt, no SQL, no OS keychain, no network. Every secret in
// tests built on this is a synthetic string. Callbacks of the fakes run INSIDE the call of the adapter on the same thread,
// which makes "the configuration changes at exactly this moment" deterministic without sleeping or threads.

#include "ai/application/catalog/IModelRepository.hpp"
#include "ai/application/catalog/IProviderRepository.hpp"
#include "ai/application/providers/ICredentialStore.hpp"
#include "ai/http/IHttpClient.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ai::testing {

namespace app = ai::application;
namespace cm = ai::common;

inline cm::Error fakeError(std::string code, std::string message)
{
    return {std::move(code), std::move(message)};
}

struct FakeModelRepository final : app::IModelRepository {
    cm::Result<app::Model> insert(app::Model) override { return cm::Result<app::Model>::failure(fakeError("fake.unused", "unused")); }
    cm::Result<app::Model> update(app::Model) override { return cm::Result<app::Model>::failure(fakeError("fake.unused", "unused")); }
    [[nodiscard]] cm::Result<std::optional<app::Model>> findById(const app::ModelId&) const override
    {
        return cm::Result<std::optional<app::Model>>::ok(std::nullopt);
    }
    [[nodiscard]] cm::Result<std::vector<app::Model>> listAll(const std::optional<app::ProviderId>&) const override
    {
        return cm::Result<std::vector<app::Model>>::ok({});
    }
    cm::Result<void> setDefaultModel(const app::ProviderId&, const app::ModelId&) override { return cm::Result<void>::ok(); }
    cm::Result<void> remove(const app::ModelId&) override { return cm::Result<void>::ok(); }
};

struct FakeProviderRepository final : app::IProviderRepository {
    std::map<app::ProviderId, app::Provider> rows;
    mutable int findCalls {0};
    std::optional<cm::Error> failFind;
    // Runs inside findById, after the row was looked up and before the result is returned.
    std::function<void()> onFind;

    cm::Result<app::Provider> insert(app::Provider provider) override
    {
        rows[provider.id] = provider;
        return cm::Result<app::Provider>::ok(provider);
    }
    cm::Result<app::Provider> update(app::Provider provider) override
    {
        if (rows.find(provider.id) == rows.end()) {
            return cm::Result<app::Provider>::failure(fakeError("provider.not_found", "Provider not found"));
        }
        rows[provider.id] = provider;
        return cm::Result<app::Provider>::ok(provider);
    }
    [[nodiscard]] cm::Result<std::optional<app::Provider>> findById(const app::ProviderId& id) const override
    {
        ++findCalls;
        if (failFind) return cm::Result<std::optional<app::Provider>>::failure(*failFind);
        const auto found = rows.find(id);
        std::optional<app::Provider> row;
        if (found != rows.end()) row = found->second;
        if (onFind) onFind();
        return cm::Result<std::optional<app::Provider>>::ok(std::move(row));
    }
    [[nodiscard]] cm::Result<std::vector<app::Provider>> listAll() const override
    {
        std::vector<app::Provider> all;
        for (const auto& [id, row] : rows) all.push_back(row);
        return cm::Result<std::vector<app::Provider>>::ok(std::move(all));
    }
};

struct FakeCredentialStore final : app::ICredentialStore {
    std::map<std::string, std::string> secrets;
    mutable int loadCalls {0};
    mutable std::vector<std::string> loadedReferences;
    std::optional<cm::Error> failLoad;
    // Runs inside load(), before the value is returned.
    std::function<void()> onLoad;

    cm::Result<void> store(const std::string& reference, const std::string& secret) override
    {
        secrets[reference] = secret;
        return cm::Result<void>::ok();
    }
    [[nodiscard]] cm::Result<std::optional<std::string>> load(const std::string& reference) const override
    {
        ++loadCalls;
        loadedReferences.push_back(reference);
        if (onLoad) onLoad();
        if (failLoad) return cm::Result<std::optional<std::string>>::failure(*failLoad);
        const auto found = secrets.find(reference);
        if (found == secrets.end()) return cm::Result<std::optional<std::string>>::ok(std::nullopt);
        return cm::Result<std::optional<std::string>>::ok(found->second);
    }
    cm::Result<void> remove(const std::string& reference) override
    {
        secrets.erase(reference);
        return cm::Result<void>::ok();
    }
};

// Records every request and answers with a scripted response. The request is captured BEFORE the hook and the reply.
struct FakeHttpClient final : ai::http::IHttpClient {
    std::vector<ai::http::HttpRequest> requests;
    ai::http::HttpResponse reply;
    // Runs inside send(), after the request was captured. May change `reply` or the world.
    std::function<void(const ai::http::HttpRequest&)> onSend;

    ai::http::HttpResponse send(const ai::http::HttpRequest& request) override
    {
        requests.push_back(request);
        if (onSend) onSend(request);
        return reply;
    }
};

// A manually advanced monotonic clock for the time-budget tests.
struct FakeClock {
    std::chrono::steady_clock::time_point now {std::chrono::steady_clock::time_point {} + std::chrono::hours(1)};
    void advance(std::chrono::milliseconds amount) { now += amount; }
    [[nodiscard]] std::function<std::chrono::steady_clock::time_point()> function()
    {
        return [this] { return now; };
    }
};

inline const std::chrono::system_clock::time_point kFixtureTime {std::chrono::milliseconds(1000)};

inline app::Provider makeProviderRow(
    std::string id, std::string kind, std::string baseUrl, std::optional<std::string> reference = std::nullopt)
{
    app::Provider row;
    row.id = std::move(id);
    row.name = "Fixture";
    row.kind = std::move(kind);
    row.baseUrl = std::move(baseUrl);
    row.enabled = true;
    row.credentialReference = std::move(reference);
    row.createdAt = kFixtureTime;
    row.updatedAt = kFixtureTime;
    return row;
}

} // namespace ai::testing
