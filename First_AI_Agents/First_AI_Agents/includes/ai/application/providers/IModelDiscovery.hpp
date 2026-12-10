#pragma once

#include "ai/application/providers/ModelDiscoveryReport.hpp"
#include "ai/application/providers/ProviderConfigSnapshot.hpp"
#include "ai/common/Result.hpp"

#include <stop_token>

namespace ai::application {

struct ModelDiscoveryRequest {
    ProviderConfigSnapshot config;   // captured by captureProviderConfig (rule C); carries no secret
    std::stop_token stop;            // cancellation: checked before the key is loaded, after it, before the send, and by the transport
};

/**
 * L1-4b port A (design section 3.4): one action, "ask this provider which models it lists", with a budget of exactly one
 * model-list GET. The call is synchronous and blocking; it is the caller's job to run it off the UI thread.
 *
 * Operational failures (the request was not admitted, or its configuration or key is unusable) are a Result error with a
 * fixed code: provider.not_found, provider.config_busy, provider.config_changed, provider.unsupported_kind,
 * credential.unavailable, credential.missing, credential.invalid. Everything that concerns the server or the address
 * text (unreachable, bad status, bad body, refused address, cancellation) is a content-bearing ModelDiscoveryReport.
 */
class IModelDiscovery {
public:
    virtual ~IModelDiscovery() = default;

    [[nodiscard]] virtual common::Result<ModelDiscoveryReport> discover(const ModelDiscoveryRequest& request) = 0;
};

} // namespace ai::application
