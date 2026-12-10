#pragma once

#include "ai/common/Result.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ai::application {

/**
 * Pure provider-address logic: parsing and canonicalisation of a configurable provider address, the loopback-only
 * connection policy of the first sub-stage, protocol-path building and the key requirement per provider kind.
 *
 * No network, no DNS, no Qt, no catalog, no storage: every function here is a deterministic function of its
 * arguments. Nothing in this header reads or rewrites an address already stored in the catalog; whether an
 * already stored address keeps its bytes is decided by the callers, not here.
 *
 * Which kinds use this component: only "local" and "openai_compatible" carry a configurable address. "openai" and
 * "anthropic" use fixed endpoints and ignore Provider::baseUrl, so they are NOT routed through it.
 */

// Why an address text is not acceptable. Stable, closed set; addressProblemToken() gives the spelling used in messages.
enum class AddressProblem {
    None,
    Empty,              // nothing left after trimming ASCII whitespace
    TooLong,            // more than 2048 bytes after trimming
    BadCharacter,       // whitespace inside, control character, NUL, DEL or any non-ASCII byte
    Backslash,          // '\'
    Percent,            // '%' (no percent-encoding, no IPv6 zone identifier)
    Scheme,             // not http:// or https://
    QueryOrFragment,    // '?' or '#'
    Userinfo,           // '@' in the authority
    Host,               // empty or malformed DNS name
    Ipv4Form,           // digits-and-dots host that is not a strict dotted quad
    Ipv6,               // malformed [IPv6] literal
    Port,               // empty, non-numeric, leading zero or outside 1..65535
    PathDotSegment,     // "." or ".." segment
    EmptyPathSegment,   // "//" inside the path
    PathCharacter       // path character outside [A-Za-z0-9._~-]
};

[[nodiscard]] const char* addressProblemToken(AddressProblem problem) noexcept;

// Where the host points, decided from the literal text only (never by resolving a name).
enum class AddressClass {
    Loopback,        // exactly "localhost", "127.0.0.1" or "[::1]" (no wider 127/8, no other IPv6 spellings)
    PrivateNetwork,  // IPv4 10/8, 172.16/12, 192.168/16, 169.254/16; IPv6 fc00::/7, fe80::/10
    Other            // everything else, including names and the rest of 127/8
};

[[nodiscard]] const char* addressClassName(AddressClass addressClass) noexcept;

// A syntactically valid address. Canonical form: lower-case scheme and host, default port omitted, trailing slashes and
// the final empty path removed; the path keeps its case. An IPv6 host keeps its brackets and is only lower-cased (it is
// not re-compressed).
struct ProviderEndpoint {
    std::string scheme;     // "http" or "https"
    std::string host;       // lower-case; "[...]" for IPv6
    std::uint16_t port {0}; // effective port (80/443 filled in when the text had none)
    std::string basePath;   // "" or "/seg[/seg...]" without a trailing slash
    AddressClass addressClass {AddressClass::Other};

    [[nodiscard]] std::string canonical() const;

    friend bool operator==(const ProviderEndpoint&, const ProviderEndpoint&) = default;
};

// scheme://host[:port] (default port omitted), without the base path.
[[nodiscard]] std::string originOf(const ProviderEndpoint& endpoint);

// Syntax only, no policy. endpoint is set exactly when problem == None.
struct EndpointSyntaxResult {
    std::optional<ProviderEndpoint> endpoint;
    AddressProblem problem {AddressProblem::None};
};

[[nodiscard]] EndpointSyntaxResult parseEndpointSyntax(std::string_view text);

// Notes attached to an accepted address; they are information, not failures.
inline constexpr const char* kEndpointNotePathEmpty = "path-empty";  // OpenAI-compatible servers usually expose /v1

struct ParsedProviderEndpoint {
    ProviderEndpoint endpoint;
    std::vector<std::string> notes;
};

/**
 * Syntax + connection policy for a configurable-address kind.
 *
 * Codes: "provider.unknown_kind" (kind is not one of the four known kinds), "provider.endpoint_not_applicable"
 * ("openai"/"anthropic": fixed endpoints), "provider.address_invalid" (message names the AddressProblem token),
 * "provider.address_policy_refused" (valid text, but not an address on this computer). Policy of the first sub-stage:
 * only AddressClass::Loopback is accepted, over http or https, for both "local" and "openai_compatible".
 * The text is never "repaired": no path is invented, no "/v1" appended.
 */
[[nodiscard]] common::Result<ParsedProviderEndpoint> parseProviderEndpoint(std::string_view kind, std::string_view text);

// true for "local"/"openai_compatible", false for "openai"/"anthropic"; "provider.unknown_kind" otherwise.
[[nodiscard]] common::Result<bool> usesConfigurableEndpoint(std::string_view kind);

enum class CredentialRequirement { Required, Optional };

// "openai"/"anthropic": Required. "openai_compatible"/"local": Optional. An unknown kind is never "optional by default":
// it yields "provider.unknown_kind".
[[nodiscard]] common::Result<CredentialRequirement> credentialRequirement(std::string_view kind);

/**
 * Protocol paths are relative, without a leading slash and without the base prefix: "models", "chat/completions",
 * "responses". joinApiPath() puts exactly one '/' between the base path and the relative path. The only repeated-prefix
 * guard is the explicit version prefix: a base path whose LAST segment is exactly "v1" refuses a relative path whose FIRST
 * segment is exactly "v1" ("/v1" + "v1/models", "/api/v1" + "v1"). Equal segment names are otherwise legal and are not
 * compared ("/models" + "models" is "/models/models", "/chat" + "chat/completions" is "/chat/chat/completions"); no other
 * version is guessed, no case is folded, nothing is repaired. joinOriginPath() builds from the origin instead (native
 * paths such as "api/ps") and has no repeated-prefix guard. Both return "provider.path_invalid" for an empty relative
 * path, a leading or trailing '/', empty or dot segments, or characters outside [A-Za-z0-9._~-] and '/'.
 */
[[nodiscard]] common::Result<std::string> joinApiPath(const ProviderEndpoint& endpoint, std::string_view relativePath);
[[nodiscard]] common::Result<std::string> joinOriginPath(const ProviderEndpoint& endpoint, std::string_view relativePath);

} // namespace ai::application
