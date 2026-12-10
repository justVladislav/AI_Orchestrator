#pragma once

#include "ai/application/providers/IModelDiscovery.hpp"

namespace ai::backend {

/**
 * L1-4c: the model-discovery port of a build that has no real provider adapter (AI_ORCHESTRATOR_HAVE_REAL_PROVIDERS off).
 * BackendRuntime::modelDiscovery() always returns a live object; in such a build it is this one. Every call returns the same
 * fixed error, "provider_runtime.unavailable". It does not look at the request (a valid snapshot, an already stopped token or
 * an empty request give the same answer), loads no key, opens no connection, writes nothing, and never fabricates a report or
 * an empty successful list. It has no dependency on the transport, the catalog or the credential store.
 */
class UnavailableModelDiscovery final : public application::IModelDiscovery {
public:
    [[nodiscard]] common::Result<application::ModelDiscoveryReport> discover(
        const application::ModelDiscoveryRequest& request) override;
};

} // namespace ai::backend
