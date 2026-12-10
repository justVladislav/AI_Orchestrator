#pragma once

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/common/Result.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace ai::application {

/**
 * L1-4b, design section 3.5 rule C: a consistent copy of the connection fields of ONE provider, with the gate epoch at
 * which it was read. It carries NO secret, no secret hash and no header: only the opaque credential REFERENCE. It is the
 * identity that a later discovery report and the (later) publication rule P compare against.
 *
 * The snapshot is not an alternative channel for an arbitrary address: a discovery adapter re-checks every field of it
 * against the catalog before it uses it.
 */
struct ProviderConfigSnapshot {
    ProviderId providerId;
    std::string kind;
    std::string baseUrlBytes;                       // exactly the stored bytes (a legacy address is not rewritten)
    std::optional<std::string> credentialReference;
    std::uint64_t epoch {0};                        // the gate epoch observed on both sides of the read
};

/**
 * Rule C. g0 = gate.read(id); a busy gate (mutating != 0) is "provider.config_busy" and nothing else is read. Then the
 * current Provider is read through the catalog, then g1 = gate.read(id); only g1 == g0 yields a snapshot. A changed pair
 * is "provider.config_changed", a missing provider "provider.not_found", a repository error is returned as it is (never
 * disguised as a network error). Nothing here loads a secret or touches the network.
 *
 * This is a detector for the services that share the catalog's gate; a write made directly through a repository or to the
 * credential store behind the service's back is not seen, and the gate does not make either of them thread safe.
 */
[[nodiscard]] common::Result<ProviderConfigSnapshot> captureProviderConfig(
    const ProviderCatalogService& catalog, const ProviderId& id);

} // namespace ai::application
