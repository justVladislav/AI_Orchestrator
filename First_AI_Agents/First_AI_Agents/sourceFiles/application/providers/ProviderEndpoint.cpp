#include "ai/application/providers/ProviderEndpoint.hpp"

#include "ai/application/catalog/ProviderCatalogTypes.hpp"

#include <array>
#include <cstddef>
#include <utility>

namespace ai::application {

namespace {

constexpr std::size_t kMaxAddressBytes = 2048;

using Ipv4Bytes = std::array<std::uint8_t, 4>;
using Ipv6Bytes = std::array<std::uint8_t, 16>;

common::Error makeError(std::string code, std::string message)
{
    return {std::move(code), std::move(message)};
}

bool isAsciiSpace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

std::string_view trimAscii(std::string_view value) noexcept
{
    while (!value.empty() && isAsciiSpace(value.front())) value.remove_prefix(1);
    while (!value.empty() && isAsciiSpace(value.back())) value.remove_suffix(1);
    return value;
}

bool isDigit(char c) noexcept { return c >= '0' && c <= '9'; }

bool isHexDigit(char c) noexcept
{
    return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

char lowerChar(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string lowerText(std::string_view value)
{
    std::string result;
    result.reserve(value.size());
    for (const char c : value) result.push_back(lowerChar(c));
    return result;
}

bool startsWithIgnoreCase(std::string_view text, std::string_view prefix) noexcept
{
    if (text.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (lowerChar(text[i]) != prefix[i]) return false;  // prefix is given in lower case
    }
    return true;
}

std::uint16_t defaultPortFor(std::string_view scheme) noexcept
{
    return scheme == "https" ? 443 : 80;
}

// Strict dotted quad: exactly four decimal parts, 1..3 digits, no leading zero (except "0"), each 0..255.
std::optional<Ipv4Bytes> parseStrictIpv4(std::string_view text) noexcept
{
    Ipv4Bytes result {};
    std::size_t part = 0;
    std::size_t i = 0;
    while (true) {
        if (part >= 4) return std::nullopt;
        const std::size_t start = i;
        unsigned value = 0;
        while (i < text.size() && isDigit(text[i])) {
            value = value * 10 + static_cast<unsigned>(text[i] - '0');
            ++i;
            if (i - start > 3) return std::nullopt;
        }
        const std::size_t length = i - start;
        if (length == 0) return std::nullopt;
        if (length > 1 && text[start] == '0') return std::nullopt;
        if (value > 255) return std::nullopt;
        result[part++] = static_cast<std::uint8_t>(value);
        if (i == text.size()) break;
        if (text[i] != '.') return std::nullopt;
        ++i;
    }
    return part == 4 ? std::optional<Ipv4Bytes> {result} : std::nullopt;
}

bool parseIpv6Groups(
    std::string_view part,
    std::vector<std::uint16_t>& out,
    bool allowTrailingIpv4)
{
    if (part.empty()) return true;
    std::size_t pos = 0;
    while (true) {
        const std::size_t colon = part.find(':', pos);
        const bool last = colon == std::string_view::npos;
        const std::string_view token = part.substr(pos, last ? std::string_view::npos : colon - pos);
        if (token.empty()) return false;
        if (token.find('.') != std::string_view::npos) {
            if (!last || !allowTrailingIpv4) return false;
            const auto v4 = parseStrictIpv4(token);
            if (!v4) return false;
            out.push_back(static_cast<std::uint16_t>(((*v4)[0] << 8) | (*v4)[1]));
            out.push_back(static_cast<std::uint16_t>(((*v4)[2] << 8) | (*v4)[3]));
        } else {
            if (token.size() > 4) return false;
            unsigned value = 0;
            for (const char c : token) {
                if (!isHexDigit(c)) return false;
                const unsigned digit = isDigit(c) ? static_cast<unsigned>(c - '0')
                                                  : static_cast<unsigned>(lowerChar(c) - 'a' + 10);
                value = value * 16 + digit;
            }
            out.push_back(static_cast<std::uint16_t>(value));
        }
        if (last) break;
        pos = colon + 1;
    }
    return true;
}

// Text between the brackets of an IPv6 literal. At most one "::"; an embedded IPv4 only as the very last part.
std::optional<Ipv6Bytes> parseIpv6(std::string_view text)
{
    if (text.empty() || text.find(':') == std::string_view::npos) return std::nullopt;
    for (const char c : text) {
        if (!isHexDigit(c) && c != ':' && c != '.') return std::nullopt;
    }

    std::vector<std::uint16_t> head;
    std::vector<std::uint16_t> tail;
    const std::size_t doubleColon = text.find("::");
    if (doubleColon == std::string_view::npos) {
        if (!parseIpv6Groups(text, head, true) || head.size() != 8) return std::nullopt;
    } else {
        if (text.find("::", doubleColon + 1) != std::string_view::npos) return std::nullopt;  // second "::" or ":::"
        if (!parseIpv6Groups(text.substr(0, doubleColon), head, false)) return std::nullopt;
        if (!parseIpv6Groups(text.substr(doubleColon + 2), tail, true)) return std::nullopt;
        if (head.size() + tail.size() > 7) return std::nullopt;
    }

    std::vector<std::uint16_t> groups = head;
    if (doubleColon != std::string_view::npos) {
        groups.insert(groups.end(), 8 - head.size() - tail.size(), std::uint16_t {0});
        groups.insert(groups.end(), tail.begin(), tail.end());
    }
    if (groups.size() != 8) return std::nullopt;

    Ipv6Bytes bytes {};
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[i * 2] = static_cast<std::uint8_t>(groups[i] >> 8);
        bytes[i * 2 + 1] = static_cast<std::uint8_t>(groups[i] & 0xff);
    }
    return bytes;
}

bool isDnsName(std::string_view host) noexcept
{
    if (host.empty() || host.size() > 253) return false;
    std::size_t start = 0;
    while (true) {
        const std::size_t dot = host.find('.', start);
        const std::string_view label = host.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        if (label.empty() || label.size() > 63) return false;
        if (label.front() == '-' || label.back() == '-') return false;
        for (const char c : label) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || isDigit(c) || c == '-';
            if (!ok) return false;
        }
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return true;
}

bool isDigitsAndDotsOnly(std::string_view host) noexcept
{
    if (host.empty()) return false;
    for (const char c : host) {
        if (!isDigit(c) && c != '.') return false;
    }
    return true;
}

AddressClass classifyHost(const std::string& host)
{
    if (host == "localhost" || host == "127.0.0.1" || host == "[::1]") return AddressClass::Loopback;

    if (!host.empty() && host.front() == '[') {
        const auto bytes = parseIpv6(std::string_view {host}.substr(1, host.size() - 2));
        if (bytes) {
            const std::uint8_t first = (*bytes)[0];
            const std::uint8_t second = (*bytes)[1];
            if ((first & 0xfe) == 0xfc) return AddressClass::PrivateNetwork;                   // fc00::/7
            if (first == 0xfe && (second & 0xc0) == 0x80) return AddressClass::PrivateNetwork; // fe80::/10
        }
        return AddressClass::Other;
    }

    if (const auto v4 = parseStrictIpv4(host)) {
        const std::uint8_t a = (*v4)[0];
        const std::uint8_t b = (*v4)[1];
        if (a == 10) return AddressClass::PrivateNetwork;
        if (a == 172 && b >= 16 && b <= 31) return AddressClass::PrivateNetwork;
        if (a == 192 && b == 168) return AddressClass::PrivateNetwork;
        if (a == 169 && b == 254) return AddressClass::PrivateNetwork;
    }
    return AddressClass::Other;
}

bool isSegmentChar(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || isDigit(c) || c == '.' || c == '_' || c == '~' || c == '-';
}

EndpointSyntaxResult fail(AddressProblem problem)
{
    return {std::nullopt, problem};
}

const char* describeProblem(AddressProblem problem) noexcept
{
    switch (problem) {
    case AddressProblem::None: return "no problem";
    case AddressProblem::Empty: return "the address is empty";
    case AddressProblem::TooLong: return "the address is longer than 2048 bytes";
    case AddressProblem::BadCharacter: return "the address contains whitespace, a control character or a non-ASCII byte";
    case AddressProblem::Backslash: return "the address contains a backslash";
    case AddressProblem::Percent: return "the address contains '%' (percent-encoding and IPv6 zones are not supported)";
    case AddressProblem::Scheme: return "the address must start with http:// or https://";
    case AddressProblem::QueryOrFragment: return "the address must not contain a query or a fragment";
    case AddressProblem::Userinfo: return "the address must not contain user information";
    case AddressProblem::Host: return "the host name is empty or malformed";
    case AddressProblem::Ipv4Form: return "the host looks like an IPv4 address but is not a strict dotted quad";
    case AddressProblem::Ipv6: return "the IPv6 literal is malformed";
    case AddressProblem::Port: return "the port must be a number from 1 to 65535 without a leading zero";
    case AddressProblem::PathDotSegment: return "the path must not contain '.' or '..' segments";
    case AddressProblem::EmptyPathSegment: return "the path must not contain empty segments ('//')";
    case AddressProblem::PathCharacter: return "the path contains a character outside A-Z a-z 0-9 . _ ~ -";
    }
    return "unknown problem";
}

common::Error unknownKindError()
{
    return makeError("provider.unknown_kind", "Provider kind must be one of: openai, anthropic, openai_compatible, local");
}

common::Error pathError(const char* reason)
{
    return makeError("provider.path_invalid", std::string("Protocol path is invalid: ") + reason);
}

// Validates a relative protocol path and returns its first segment through firstSegment.
std::optional<common::Error> checkRelativePath(std::string_view relative, std::string_view& firstSegment)
{
    if (relative.empty()) return pathError("empty");
    if (relative.front() == '/') return pathError("leading '/'");
    if (relative.back() == '/') return pathError("trailing '/'");
    std::size_t start = 0;
    bool first = true;
    while (true) {
        const std::size_t slash = relative.find('/', start);
        const std::string_view segment = relative.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (segment.empty()) return pathError("empty segment");
        if (segment == "." || segment == "..") return pathError("dot segment");
        for (const char c : segment) {
            if (!isSegmentChar(c)) return pathError("character outside A-Z a-z 0-9 . _ ~ -");
        }
        if (first) {
            firstSegment = segment;
            first = false;
        }
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return std::nullopt;
}

std::string_view lastSegment(std::string_view basePath) noexcept
{
    const std::size_t slash = basePath.rfind('/');
    return slash == std::string_view::npos ? basePath : basePath.substr(slash + 1);
}

} // namespace

const char* addressProblemToken(AddressProblem problem) noexcept
{
    switch (problem) {
    case AddressProblem::None: return "none";
    case AddressProblem::Empty: return "empty";
    case AddressProblem::TooLong: return "too-long";
    case AddressProblem::BadCharacter: return "bad-character";
    case AddressProblem::Backslash: return "backslash";
    case AddressProblem::Percent: return "percent";
    case AddressProblem::Scheme: return "scheme";
    case AddressProblem::QueryOrFragment: return "query-or-fragment";
    case AddressProblem::Userinfo: return "userinfo";
    case AddressProblem::Host: return "host";
    case AddressProblem::Ipv4Form: return "ipv4-form";
    case AddressProblem::Ipv6: return "ipv6";
    case AddressProblem::Port: return "port";
    case AddressProblem::PathDotSegment: return "path-dot-segment";
    case AddressProblem::EmptyPathSegment: return "empty-path-segment";
    case AddressProblem::PathCharacter: return "path-character";
    }
    return "unknown";
}

const char* addressClassName(AddressClass addressClass) noexcept
{
    switch (addressClass) {
    case AddressClass::Loopback: return "loopback";
    case AddressClass::PrivateNetwork: return "private-network";
    case AddressClass::Other: return "other";
    }
    return "unknown";
}

std::string originOf(const ProviderEndpoint& endpoint)
{
    std::string origin = endpoint.scheme + "://" + endpoint.host;
    if (endpoint.port != defaultPortFor(endpoint.scheme)) {
        origin += ":" + std::to_string(endpoint.port);
    }
    return origin;
}

std::string ProviderEndpoint::canonical() const
{
    return originOf(*this) + basePath;
}

EndpointSyntaxResult parseEndpointSyntax(std::string_view raw)
{
    const std::string_view text = trimAscii(raw);
    if (text.empty()) return fail(AddressProblem::Empty);
    if (text.size() > kMaxAddressBytes) return fail(AddressProblem::TooLong);

    // Printable ASCII only; the first offending byte decides the problem.
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x21 || byte > 0x7e) return fail(AddressProblem::BadCharacter);
        if (c == '\\') return fail(AddressProblem::Backslash);
        if (c == '%') return fail(AddressProblem::Percent);
    }

    std::string scheme;
    std::size_t afterScheme = 0;
    if (startsWithIgnoreCase(text, "http://")) {
        scheme = "http";
        afterScheme = 7;
    } else if (startsWithIgnoreCase(text, "https://")) {
        scheme = "https";
        afterScheme = 8;
    } else {
        return fail(AddressProblem::Scheme);
    }

    const std::string_view rest = text.substr(afterScheme);
    if (rest.find_first_of("?#") != std::string_view::npos) return fail(AddressProblem::QueryOrFragment);

    const std::size_t slash = rest.find('/');
    const std::string_view authority = rest.substr(0, slash);
    const std::string_view pathPart = slash == std::string_view::npos ? std::string_view {} : rest.substr(slash);
    if (authority.find('@') != std::string_view::npos) return fail(AddressProblem::Userinfo);
    if (authority.empty()) return fail(AddressProblem::Host);

    std::string host;
    bool hasPort = false;
    std::string_view portText;

    if (authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos) return fail(AddressProblem::Ipv6);
        const std::string_view inside = authority.substr(1, close - 1);
        if (!parseIpv6(inside)) return fail(AddressProblem::Ipv6);
        const std::string_view after = authority.substr(close + 1);
        if (!after.empty()) {
            if (after.front() != ':') return fail(AddressProblem::Ipv6);
            hasPort = true;
            portText = after.substr(1);
        }
        host = "[" + lowerText(inside) + "]";
    } else {
        const std::size_t colon = authority.find(':');
        const std::string_view hostText = authority.substr(0, colon);
        if (colon != std::string_view::npos) {
            hasPort = true;
            portText = authority.substr(colon + 1);
        }
        if (hostText.empty()) return fail(AddressProblem::Host);
        if (isDigitsAndDotsOnly(hostText)) {
            if (!parseStrictIpv4(hostText)) return fail(AddressProblem::Ipv4Form);
        } else if (!isDnsName(hostText)) {
            return fail(AddressProblem::Host);
        }
        host = lowerText(hostText);
    }

    std::uint16_t port = defaultPortFor(scheme);
    if (hasPort) {
        if (portText.empty() || portText.size() > 5 || portText.front() == '0') return fail(AddressProblem::Port);
        unsigned value = 0;
        for (const char c : portText) {
            if (!isDigit(c)) return fail(AddressProblem::Port);
            value = value * 10 + static_cast<unsigned>(c - '0');
        }
        if (value < 1 || value > 65535) return fail(AddressProblem::Port);
        port = static_cast<std::uint16_t>(value);
    }

    // Path: trailing slashes are removed first; what is left is split into non-empty, non-dot segments.
    std::string_view path = pathPart;
    while (!path.empty() && path.back() == '/') path.remove_suffix(1);
    std::string basePath;
    if (!path.empty()) {
        std::size_t start = 1;  // path starts with '/'
        while (true) {
            const std::size_t next = path.find('/', start);
            const std::string_view segment = path.substr(start, next == std::string_view::npos ? std::string_view::npos : next - start);
            if (segment.empty()) return fail(AddressProblem::EmptyPathSegment);
            if (segment == "." || segment == "..") return fail(AddressProblem::PathDotSegment);
            for (const char c : segment) {
                if (!isSegmentChar(c)) return fail(AddressProblem::PathCharacter);
            }
            if (next == std::string_view::npos) break;
            start = next + 1;
        }
        basePath = std::string {path};
    }

    ProviderEndpoint endpoint;
    endpoint.scheme = std::move(scheme);
    endpoint.host = std::move(host);
    endpoint.port = port;
    endpoint.basePath = std::move(basePath);
    endpoint.addressClass = classifyHost(endpoint.host);
    return {std::move(endpoint), AddressProblem::None};
}

common::Result<bool> usesConfigurableEndpoint(std::string_view kind)
{
    if (!isKnownProviderKind(kind)) return common::Result<bool>::failure(unknownKindError());
    return common::Result<bool>::ok(kind == "local" || kind == "openai_compatible");
}

common::Result<CredentialRequirement> credentialRequirement(std::string_view kind)
{
    if (!isKnownProviderKind(kind)) return common::Result<CredentialRequirement>::failure(unknownKindError());
    const bool cloud = kind == "openai" || kind == "anthropic";
    return common::Result<CredentialRequirement>::ok(cloud ? CredentialRequirement::Required : CredentialRequirement::Optional);
}

common::Result<ParsedProviderEndpoint> parseProviderEndpoint(std::string_view kind, std::string_view text)
{
    using Result = common::Result<ParsedProviderEndpoint>;

    const auto applies = usesConfigurableEndpoint(kind);
    if (!applies.success()) return Result::failure(*applies.error());
    if (!applies.value()) {
        return Result::failure(makeError(
            "provider.endpoint_not_applicable",
            "This provider kind uses a fixed endpoint; its base URL is not used"));
    }

    const EndpointSyntaxResult syntax = parseEndpointSyntax(text);
    if (!syntax.endpoint) {
        return Result::failure(makeError(
            "provider.address_invalid",
            std::string("Provider address is invalid (") + addressProblemToken(syntax.problem) + "): "
                + describeProblem(syntax.problem)));
    }

    if (syntax.endpoint->addressClass != AddressClass::Loopback) {
        return Result::failure(makeError(
            "provider.address_policy_refused",
            std::string("Only addresses on this computer are allowed in this version (localhost, 127.0.0.1, [::1]); "
                        "this address is classified as ") + addressClassName(syntax.endpoint->addressClass)));
    }

    ParsedProviderEndpoint parsed;
    parsed.endpoint = *syntax.endpoint;
    if (parsed.endpoint.basePath.empty()) parsed.notes.emplace_back(kEndpointNotePathEmpty);
    return Result::ok(std::move(parsed));
}

common::Result<std::string> joinApiPath(const ProviderEndpoint& endpoint, std::string_view relativePath)
{
    std::string_view first;
    if (const auto problem = checkRelativePath(relativePath, first)) {
        return common::Result<std::string>::failure(*problem);
    }
    // Only an explicitly repeated version prefix is refused: base path ending in "/v1" and a relative path starting with "v1".
    // Equal segment names in general are legal ("/models" + "models"); no other version is guessed and no case is folded.
    if (!endpoint.basePath.empty() && lastSegment(endpoint.basePath) == "v1" && first == "v1") {
        return common::Result<std::string>::failure(pathError("repeats the \"v1\" prefix already present in the base path"));
    }
    return common::Result<std::string>::ok(originOf(endpoint) + endpoint.basePath + "/" + std::string {relativePath});
}

common::Result<std::string> joinOriginPath(const ProviderEndpoint& endpoint, std::string_view relativePath)
{
    std::string_view first;
    if (const auto problem = checkRelativePath(relativePath, first)) {
        return common::Result<std::string>::failure(*problem);
    }
    return common::Result<std::string>::ok(originOf(endpoint) + "/" + std::string {relativePath});
}

} // namespace ai::application
