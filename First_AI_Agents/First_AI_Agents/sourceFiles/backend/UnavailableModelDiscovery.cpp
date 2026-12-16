#include "ai/backend/UnavailableModelDiscovery.hpp"

namespace ai::backend {

common::Result<application::ModelDiscoveryReport> UnavailableModelDiscovery::discover(
    const application::ModelDiscoveryRequest&)
{
    return common::Result<application::ModelDiscoveryReport>::failure(
        {"provider_runtime.unavailable", "No real provider adapter is compiled into this build"});
}

} // namespace ai::backend
