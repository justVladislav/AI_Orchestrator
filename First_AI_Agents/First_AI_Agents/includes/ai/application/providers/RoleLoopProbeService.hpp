#pragma once

#include "ai/common/Result.hpp"
#include "ai/application/providers/RoleLoopProbeCoordinator.hpp"

#include <stop_token>
#include <vector>

namespace ai::application {

// In-memory facade for explicit checks of a saved provider/model pair from the Providers page.
// The catalog and the runtime's admission-checking session factory outlive the service.
// The caller must let all run() calls return before destroying the service.
class RoleLoopProbeService {
public:
    RoleLoopProbeService(const ProviderCatalogService& catalog, providers::IProviderAgentSessionFactory& factory);

    // Accepts a ticket and starts its deadline. The caller schedules run() separately.
    // The runner reads the saved route and model, and the factory enforces admission.
    [[nodiscard]] common::Result<RoleLoopProbeTicket> start(const RoleLoopProbeKey& key, std::stop_token stop = {});
    [[nodiscard]] RoleLoopProbeRunReport run(RoleLoopProbeTicket& ticket);
    bool cancel(RoleLoopProbeTicket& ticket);

    [[nodiscard]] RoleLoopProbeView snapshot(const RoleLoopProbeKey& key) const;
    [[nodiscard]] std::vector<RoleLoopProbeView> list() const;

private:
    RoleLoopProbeRunner runner_;
    RoleLoopProbeStore store_;
    RoleLoopProbeCoordinator coordinator_;
};

} // namespace ai::application
