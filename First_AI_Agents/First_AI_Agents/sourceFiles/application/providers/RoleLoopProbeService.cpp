#include "ai/application/providers/RoleLoopProbeService.hpp"

#include "ai/application/agents/AgentToolTurnLoopRunner.hpp"

#include <cstdint>
#include <random>
#include <string>
#include <utility>

namespace ai::application {
namespace {

RoleLoopProbeSettings providerPageSettings(const RoleLoopProbeKey& key)
{
    const auto timeout = key.role == RoleLoopProbeRole::Planner
        ? kAgentToolTurnLoopDefaultTurnTimeout
        : kWorkerProposeTurnTimeout;
    return RoleLoopProbeSettings {timeout, kRoleLoopProbeScenarioVersion};
}

std::string makeProbeMarker()
{
    std::random_device random;
    std::uniform_int_distribution<std::uint64_t> word;
    const auto high = word(random);
    return formatRoleLoopProbeMarker(high, word(random));
}

} // namespace

RoleLoopProbeService::RoleLoopProbeService(
    const ProviderCatalogService& catalog, providers::IProviderAgentSessionFactory& factory)
    : runner_(catalog, factory)
    , store_(catalog)
    , coordinator_(catalog, runner_, store_)
{
}

common::Result<RoleLoopProbeTicket> RoleLoopProbeService::start(const RoleLoopProbeKey& key, std::stop_token stop)
{
    if (key.providerId.empty() || key.modelId.empty()) {
        return common::Result<RoleLoopProbeTicket>::failure(
            {"role_probe.target_invalid", "Select a saved provider and model."});
    }
    if (key.role != RoleLoopProbeRole::Planner && key.role != RoleLoopProbeRole::Worker) {
        return common::Result<RoleLoopProbeTicket>::failure(
            {"role_probe.role_invalid", "Select the Planner or Worker role."});
    }
    RoleLoopProbeRequest request;
    request.providerId = key.providerId;
    request.modelId = key.modelId;
    request.role = key.role;
    request.marker = makeProbeMarker();
    request.roleTurnTimeout = providerPageSettings(key).roleTurnTimeout;
    return common::Result<RoleLoopProbeTicket>::ok(coordinator_.accept(request, std::move(stop)));
}

RoleLoopProbeRunReport RoleLoopProbeService::run(RoleLoopProbeTicket& ticket)
{
    return coordinator_.run(ticket);
}

bool RoleLoopProbeService::cancel(RoleLoopProbeTicket& ticket)
{
    return coordinator_.cancel(ticket);
}

RoleLoopProbeView RoleLoopProbeService::snapshot(const RoleLoopProbeKey& key) const
{
    return store_.snapshot(key, providerPageSettings(key));
}

std::vector<RoleLoopProbeView> RoleLoopProbeService::list() const
{
    return store_.list(providerPageSettings);
}

} // namespace ai::application
