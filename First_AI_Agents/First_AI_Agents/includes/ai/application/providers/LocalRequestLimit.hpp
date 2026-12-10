#pragma once

#include "ai/application/providers/ProviderEndpoint.hpp"
#include "ai/common/Result.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace ai::application {

/**
 * P2-1: the pure vocabulary of the owner's limit of simultaneous LOCAL generation requests to one local server.
 *
 * The resource is a conservative GROUP, not a process and not a GPU: every loopback spelling of one effective port (localhost,
 * 127.0.0.1, [::1], any scheme, any base path) is the same resource "loopback:<port>". Two different ports are two resources, so two
 * ports with a limit N each allow up to 2N requests in total: this is not a hardware limit and not an inter-process limit.
 *
 * A limit is an integer 1..32 that the owner sets explicitly. No stored limit means "no additional limit" (the behaviour before this
 * feature). 0, a negative value, a value above 32 and a malformed key are refused by name; removing a limit is its own command, never a
 * value. Nothing here reads a database, a network or a clock.
 */
inline constexpr std::uint32_t kLocalRequestLimitMin = 1;
inline constexpr std::uint32_t kLocalRequestLimitMax = 32;

inline constexpr const char* kLocalLimitInvalidKeyCode = "local_limit.invalid_key";
inline constexpr const char* kLocalLimitInvalidValueCode = "local_limit.invalid_value";
inline constexpr const char* kLocalLimitStoreFailedCode = "local_limit.store_failed";
inline constexpr const char* kLocalLimitStoredInvalidCode = "local_limit.stored_invalid";
inline constexpr const char* kLocalLimitRuntimeSyncFailedCode = "local_limit.runtime_sync_failed";
inline constexpr const char* kLocalLimitPolicyUnavailableCode = "local_limit.policy_unavailable";

// Exactly "loopback:" + a decimal port 1..65535 without a sign, a leading zero, whitespace, NUL or any trailing character.
[[nodiscard]] bool isValidLocalResourceKey(std::string_view key) noexcept;

// The resource key of an endpoint that already passed parseProviderEndpoint: its effective port, only for AddressClass::Loopback (any other
// class has no key and is never limited implicitly). The host, the scheme and the base path are NOT part of the key.
[[nodiscard]] common::Result<std::string> localResourceKeyFor(const ProviderEndpoint& endpoint);

[[nodiscard]] bool isValidLocalRequestLimit(std::int64_t value) noexcept;

} // namespace ai::application
