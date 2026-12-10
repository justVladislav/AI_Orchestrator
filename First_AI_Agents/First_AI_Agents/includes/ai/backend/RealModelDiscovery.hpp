#pragma once

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/providers/ICredentialStore.hpp"
#include "ai/application/providers/IModelDiscovery.hpp"
#include "ai/http/IHttpClient.hpp"

#include <chrono>
#include <functional>

namespace ai::backend {

/**
 * L1-4b: the model-list discovery adapter (design sections 3.4 and 3.5). Snapshot -> gate admission -> optional key ->
 * ONE GET <canonical base>/models -> a typed report. It depends on the ports only (the catalog with its single gate, the
 * credential store, IHttpClient); no curl type, no Qt, no SQL, and the HTTP implementation is chosen by whoever composes
 * it (the real HttpClient, or a fake in tests).
 *
 * Admission (rule A), before any connection: the gate must be idle at the snapshot's epoch; the kind must be "local" or
 * "openai_compatible"; the stored address must parse and be loopback (otherwise a report with InvalidAddress or
 * RefusedByPolicy, never a request); the catalog's current kind/address/reference must equal the snapshot's; the gate
 * pair must not have moved. Only then is the key loaded (if there is a reference, never an anonymous fallback), and the
 * gate is read again: any change means "provider.config_changed" and no request. A mutation AFTER this point does not
 * recall the request that is already admitted; the report keeps the snapshot's identity so that the later publication
 * rule can drop a stale result. The gate is a change detector, not a lock: it does not make the repository or the
 * credential store thread safe.
 *
 * The single request: GET, no body, ConnectPolicy::LoopbackOnly, no environment proxy, no retry, body limit 1 MiB, connect
 * timeout at most 3 s, total timeout at most the rest of a shared 10 s budget that starts when discover() is entered. The
 * credential store's load() is synchronous and cannot be interrupted through this API, so its own duration can exceed the
 * budget; the budget is checked after it (spent -> TimedOut, nothing sent). The whole function therefore has no hard
 * deadline, and nothing here joins or stops a thread.
 *
 * References are NOT owned: the catalog, the store and the client must outlive the adapter.
 */
class RealModelDiscovery final : public application::IModelDiscovery {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    RealModelDiscovery(
        const application::ProviderCatalogService& catalog,
        const application::ICredentialStore& credentials,
        http::IHttpClient& httpClient);

    /// Same, with an injected monotonic clock. Meant for deterministic tests of the time budget; production uses the
    /// constructor above (std::chrono::steady_clock).
    RealModelDiscovery(
        const application::ProviderCatalogService& catalog,
        const application::ICredentialStore& credentials,
        http::IHttpClient& httpClient,
        Clock clock);

    [[nodiscard]] common::Result<application::ModelDiscoveryReport> discover(
        const application::ModelDiscoveryRequest& request) override;

private:
    const application::ProviderCatalogService& catalog_;
    const application::ICredentialStore& credentials_;
    http::IHttpClient& http_;
    Clock clock_;
};

} // namespace ai::backend
