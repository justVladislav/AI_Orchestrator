// L1-1: pure provider-address logic (syntax, canonical form, loopback policy, protocol paths, credential requirement).
// No network, no DNS, no storage.
// Every expected value below is written out by hand; none of them is computed by the function under test.

#include "ai/application/catalog/ProviderCatalogTypes.hpp"
#include "ai/application/providers/ProviderEndpoint.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace ai::application;

namespace {

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

std::string shown(std::string_view text)
{
    std::string out;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte > 0x7e) {
            static const char* hex = "0123456789abcdef";
            out += "\\x";
            out += hex[byte >> 4];
            out += hex[byte & 15];
        } else {
            out += c;
        }
    }
    return out.size() > 90 ? out.substr(0, 90) + "...(" + std::to_string(out.size()) + " chars)" : out;
}

// ---------------------------------------------------------------------------------------------------------------
// V1: syntax, canonical form, problem tokens
// ---------------------------------------------------------------------------------------------------------------

struct Accepted {
    const char* input;
    const char* canonical;
    const char* scheme;
    const char* host;
    std::uint16_t port;
    const char* basePath;
    AddressClass addressClass;
};

void testSyntaxAccepted()
{
    const std::vector<Accepted> cases = {
        {"http://localhost:11434/v1", "http://localhost:11434/v1", "http", "localhost", 11434, "/v1", AddressClass::Loopback},
        {"HTTP://LocalHost:11434/v1/", "http://localhost:11434/v1", "http", "localhost", 11434, "/v1", AddressClass::Loopback},
        {"http://127.0.0.1:80/v1", "http://127.0.0.1/v1", "http", "127.0.0.1", 80, "/v1", AddressClass::Loopback},
        {"https://localhost:443", "https://localhost", "https", "localhost", 443, "", AddressClass::Loopback},
        {"https://localhost:8443/api/v1", "https://localhost:8443/api/v1", "https", "localhost", 8443, "/api/v1", AddressClass::Loopback},
        {"http://[::1]:11434/v1", "http://[::1]:11434/v1", "http", "[::1]", 11434, "/v1", AddressClass::Loopback},
        {"http://[::1]/v1", "http://[::1]/v1", "http", "[::1]", 80, "/v1", AddressClass::Loopback},
        {"http://localhost/v1///", "http://localhost/v1", "http", "localhost", 80, "/v1", AddressClass::Loopback},
        {"  http://localhost:11434/v1 \t\r\n", "http://localhost:11434/v1", "http", "localhost", 11434, "/v1", AddressClass::Loopback},
        {"http://localhost", "http://localhost", "http", "localhost", 80, "", AddressClass::Loopback},
        {"http://localhost/", "http://localhost", "http", "localhost", 80, "", AddressClass::Loopback},
        {"http://localhost:1/x", "http://localhost:1/x", "http", "localhost", 1, "/x", AddressClass::Loopback},
        {"http://localhost:65535", "http://localhost:65535", "http", "localhost", 65535, "", AddressClass::Loopback},
        {"http://localhost/V1/Models", "http://localhost/V1/Models", "http", "localhost", 80, "/V1/Models", AddressClass::Loopback},
        {"HTTPS://Example.COM:8080/Api", "https://example.com:8080/Api", "https", "example.com", 8080, "/Api", AddressClass::Other},
        {"http://localhost/a_b.c~d-e/v1", "http://localhost/a_b.c~d-e/v1", "http", "localhost", 80, "/a_b.c~d-e/v1", AddressClass::Loopback},
        // Syntactically valid, but not loopback: classified (the refusal is policy, tested in V3).
        {"http://10.0.0.5:11434/v1", "http://10.0.0.5:11434/v1", "http", "10.0.0.5", 11434, "/v1", AddressClass::PrivateNetwork},
        {"http://172.16.0.1", "http://172.16.0.1", "http", "172.16.0.1", 80, "", AddressClass::PrivateNetwork},
        {"http://172.31.255.255", "http://172.31.255.255", "http", "172.31.255.255", 80, "", AddressClass::PrivateNetwork},
        {"http://172.32.0.1", "http://172.32.0.1", "http", "172.32.0.1", 80, "", AddressClass::Other},
        {"http://172.15.0.1", "http://172.15.0.1", "http", "172.15.0.1", 80, "", AddressClass::Other},
        {"http://192.168.1.10", "http://192.168.1.10", "http", "192.168.1.10", 80, "", AddressClass::PrivateNetwork},
        {"http://192.169.1.10", "http://192.169.1.10", "http", "192.169.1.10", 80, "", AddressClass::Other},
        {"http://169.254.1.1", "http://169.254.1.1", "http", "169.254.1.1", 80, "", AddressClass::PrivateNetwork},
        {"http://169.253.1.1", "http://169.253.1.1", "http", "169.253.1.1", 80, "", AddressClass::Other},
        {"http://11.0.0.1", "http://11.0.0.1", "http", "11.0.0.1", 80, "", AddressClass::Other},
        {"http://127.0.0.2", "http://127.0.0.2", "http", "127.0.0.2", 80, "", AddressClass::Other},
        {"http://0.0.0.0", "http://0.0.0.0", "http", "0.0.0.0", 80, "", AddressClass::Other},
        {"http://[fe80::1]/v1", "http://[fe80::1]/v1", "http", "[fe80::1]", 80, "/v1", AddressClass::PrivateNetwork},
        {"http://[febf::1]", "http://[febf::1]", "http", "[febf::1]", 80, "", AddressClass::PrivateNetwork},
        {"http://[fec0::1]", "http://[fec0::1]", "http", "[fec0::1]", 80, "", AddressClass::Other},
        {"http://[FD12:3456::1]:8080", "http://[fd12:3456::1]:8080", "http", "[fd12:3456::1]", 8080, "", AddressClass::PrivateNetwork},
        {"http://[fc00::1]", "http://[fc00::1]", "http", "[fc00::1]", 80, "", AddressClass::PrivateNetwork},
        {"http://[2001:db8::1]:8080/v1", "http://[2001:db8::1]:8080/v1", "http", "[2001:db8::1]", 8080, "/v1", AddressClass::Other},
        {"http://[0:0:0:0:0:0:0:1]", "http://[0:0:0:0:0:0:0:1]", "http", "[0:0:0:0:0:0:0:1]", 80, "", AddressClass::Other},
        {"http://[::ffff:127.0.0.1]", "http://[::ffff:127.0.0.1]", "http", "[::ffff:127.0.0.1]", 80, "", AddressClass::Other},
        {"http://[::]", "http://[::]", "http", "[::]", 80, "", AddressClass::Other},
        {"http://[1:2:3:4:5:6:7::]", "http://[1:2:3:4:5:6:7::]", "http", "[1:2:3:4:5:6:7::]", 80, "", AddressClass::Other},
        {"http://[1:2:3:4:5:6:1.2.3.4]", "http://[1:2:3:4:5:6:1.2.3.4]", "http", "[1:2:3:4:5:6:1.2.3.4]", 80, "", AddressClass::Other},
        {"http://localhost.localdomain", "http://localhost.localdomain", "http", "localhost.localdomain", 80, "", AddressClass::Other},
        {"http://0x7f.1", "http://0x7f.1", "http", "0x7f.1", 80, "", AddressClass::Other},
    };

    for (const Accepted& c : cases) {
        const EndpointSyntaxResult result = parseEndpointSyntax(c.input);
        const std::string label = "accepted [" + shown(c.input) + "]";
        check(result.endpoint.has_value() && result.problem == AddressProblem::None, label + " is accepted");
        if (!result.endpoint) continue;
        const ProviderEndpoint& e = *result.endpoint;
        check(e.canonical() == c.canonical, label + " canonical expected " + c.canonical + " got " + e.canonical());
        check(e.scheme == c.scheme, label + " scheme");
        check(e.host == c.host, label + " host expected " + c.host + " got " + e.host);
        check(e.port == c.port, label + " port expected " + std::to_string(c.port) + " got " + std::to_string(e.port));
        check(e.basePath == c.basePath, label + " basePath expected '" + c.basePath + "' got '" + e.basePath + "'");
        check(e.addressClass == c.addressClass,
            label + " class expected " + addressClassName(c.addressClass) + " got " + addressClassName(e.addressClass));
    }
}

struct Rejected {
    std::string input;
    AddressProblem problem;
};

void testSyntaxRejected()
{
    const std::string nulText("http://local\0host/", 18);
    const std::vector<Rejected> cases = {
        {"", AddressProblem::Empty},
        {"   \t\r\n ", AddressProblem::Empty},
        {"localhost:11434", AddressProblem::Scheme},
        {"ftp://localhost", AddressProblem::Scheme},
        {"http:/localhost", AddressProblem::Scheme},
        {"//localhost", AddressProblem::Scheme},
        {"file:///etc/passwd", AddressProblem::Scheme},
        {"http://", AddressProblem::Host},
        {"http:///v1", AddressProblem::Host},
        {"http://:11434", AddressProblem::Host},
        {"http://user@localhost", AddressProblem::Userinfo},
        {"http://user:pw@localhost", AddressProblem::Userinfo},
        {"http://localhost@evil.example/", AddressProblem::Userinfo},
        {"http://@localhost", AddressProblem::Userinfo},
        {"http://localhost?x=1", AddressProblem::QueryOrFragment},
        {"http://localhost/v1?x", AddressProblem::QueryOrFragment},
        {"http://localhost/v1#frag", AddressProblem::QueryOrFragment},
        {"http://localhost#", AddressProblem::QueryOrFragment},
        {"http://local host", AddressProblem::BadCharacter},
        {"http://localhost/v1/mo dels", AddressProblem::BadCharacter},
        {"http://localhost/v1\tx", AddressProblem::BadCharacter},
        {"http://localhost/v1\nx", AddressProblem::BadCharacter},
        {"http://localhost/v1\x01", AddressProblem::BadCharacter},
        {"http://localhost/v1\x7f", AddressProblem::BadCharacter},
        {nulText, AddressProblem::BadCharacter},
        {"http://\xD0\xBB\xD0\xBE\xD0\xBA\xD0\xB0\xD0\xBB/", AddressProblem::BadCharacter},
        {"http://localhost/\xC3\xA9", AddressProblem::BadCharacter},
        {"http://localhost\\@evil.example/", AddressProblem::Backslash},
        {"http://localhost/a\\b", AddressProblem::Backslash},
        {"http://localhost/%2e%2e", AddressProblem::Percent},
        {"http://localhost%00", AddressProblem::Percent},
        {"http://[fe80::1%25eth0]/", AddressProblem::Percent},
        {"http://localhost:0", AddressProblem::Port},
        {"http://localhost:65536", AddressProblem::Port},
        {"http://localhost:99999", AddressProblem::Port},
        {"http://localhost:123456", AddressProblem::Port},
        {"http://localhost:-1", AddressProblem::Port},
        {"http://localhost:abc", AddressProblem::Port},
        {"http://localhost:", AddressProblem::Port},
        {"http://localhost:08080", AddressProblem::Port},
        {"http://localhost:+80", AddressProblem::Port},
        {"http://localhost:80:80", AddressProblem::Port},
        {"http://[::1]:", AddressProblem::Port},
        {"http://[::1]:0", AddressProblem::Port},
        {"http://local_host", AddressProblem::Host},
        {"http://-a.example", AddressProblem::Host},
        {"http://a-.example", AddressProblem::Host},
        {"http://a..example", AddressProblem::Host},
        {"http://.example", AddressProblem::Host},
        {"http://localhost.", AddressProblem::Host},
        {"http://" + std::string(64, 'a'), AddressProblem::Host},
        {"http://" + std::string(63, 'a') + "." + std::string(63, 'b') + "." + std::string(63, 'c') + "." + std::string(63, 'd') + "."
             + std::string(10, 'e'),
            AddressProblem::Host},
        {"http://a]b", AddressProblem::Host},
        {"http://2130706433/", AddressProblem::Ipv4Form},
        {"http://127.1/", AddressProblem::Ipv4Form},
        {"http://127.0.0.1.5/", AddressProblem::Ipv4Form},
        {"http://256.0.0.1/", AddressProblem::Ipv4Form},
        {"http://127.0.0.01/", AddressProblem::Ipv4Form},
        {"http://1.2.3./", AddressProblem::Ipv4Form},
        {"http://127..0.1/", AddressProblem::Ipv4Form},
        {"http://1234.0.0.1/", AddressProblem::Ipv4Form},
        {"http://[::1/", AddressProblem::Ipv6},
        {"http://[]/", AddressProblem::Ipv6},
        {"http://[::1]x/", AddressProblem::Ipv6},
        {"http://[1:2:3:4:5:6:7:8:9]/", AddressProblem::Ipv6},
        {"http://[1:2:3:4:5:6:7]/", AddressProblem::Ipv6},
        {"http://[::g]/", AddressProblem::Ipv6},
        {"http://[:::1]/", AddressProblem::Ipv6},
        {"http://[1::2::3]/", AddressProblem::Ipv6},
        {"http://[12345::]/", AddressProblem::Ipv6},
        {"http://[1:2:3:4:5:6:7:8::]/", AddressProblem::Ipv6},
        {"http://[:1:2:3:4:5:6:7]/", AddressProblem::Ipv6},
        {"http://[1:2:3:4:5:6:7:]/", AddressProblem::Ipv6},
        {"http://[1.2.3.4]/", AddressProblem::Ipv6},
        {"http://[::1.2.3]/", AddressProblem::Ipv6},
        {"http://[1.2.3.4::]/", AddressProblem::Ipv6},
        {"http://localhost/v1/../x", AddressProblem::PathDotSegment},
        {"http://localhost/./v1", AddressProblem::PathDotSegment},
        {"http://localhost/v1/..", AddressProblem::PathDotSegment},
        {"http://localhost//v1", AddressProblem::EmptyPathSegment},
        {"http://localhost/v1//models", AddressProblem::EmptyPathSegment},
        {"http://localhost/v1/a,b", AddressProblem::PathCharacter},
        {"http://localhost/v1/a:b", AddressProblem::PathCharacter},
        {"http://localhost/@x", AddressProblem::PathCharacter},
        {"http://localhost/v1/a;b", AddressProblem::PathCharacter},
        {"http://localhost/v1/a=b", AddressProblem::PathCharacter},
        {"http://localhost/v1/a+b", AddressProblem::PathCharacter},
        {"http://localhost/[x]", AddressProblem::PathCharacter},
    };

    for (const Rejected& c : cases) {
        const EndpointSyntaxResult result = parseEndpointSyntax(c.input);
        const std::string label = "rejected [" + shown(c.input) + "]";
        check(!result.endpoint.has_value(), label + " is not accepted");
        check(result.problem == c.problem,
            label + " problem expected " + addressProblemToken(c.problem) + " got " + addressProblemToken(result.problem));
    }
}

void testLengthLimit()
{
    const std::string prefix = "http://localhost/";
    const std::string at2048 = prefix + std::string(2048 - prefix.size(), 'a');
    const std::string at2049 = at2048 + "a";
    check(at2048.size() == 2048 && at2049.size() == 2049, "length fixtures have the intended sizes");

    const EndpointSyntaxResult ok = parseEndpointSyntax(at2048);
    check(ok.endpoint.has_value() && ok.endpoint->canonical() == at2048, "2048 bytes are accepted and unchanged");
    const EndpointSyntaxResult tooLong = parseEndpointSyntax(at2049);
    check(!tooLong.endpoint.has_value() && tooLong.problem == AddressProblem::TooLong, "2049 bytes are refused as too-long");

    // The limit counts the trimmed text.
    const EndpointSyntaxResult padded = parseEndpointSyntax("   " + at2048 + "\n\n");
    check(padded.endpoint.has_value(), "2048 trimmed bytes with surrounding whitespace are accepted");
    const EndpointSyntaxResult paddedLong = parseEndpointSyntax(" " + at2049 + " ");
    check(!paddedLong.endpoint.has_value() && paddedLong.problem == AddressProblem::TooLong, "2049 trimmed bytes are refused");
}

void testProblemTokens()
{
    struct T { AddressProblem problem; const char* token; };
    const std::vector<T> tokens = {
        {AddressProblem::None, "none"},
        {AddressProblem::Empty, "empty"},
        {AddressProblem::TooLong, "too-long"},
        {AddressProblem::BadCharacter, "bad-character"},
        {AddressProblem::Backslash, "backslash"},
        {AddressProblem::Percent, "percent"},
        {AddressProblem::Scheme, "scheme"},
        {AddressProblem::QueryOrFragment, "query-or-fragment"},
        {AddressProblem::Userinfo, "userinfo"},
        {AddressProblem::Host, "host"},
        {AddressProblem::Ipv4Form, "ipv4-form"},
        {AddressProblem::Ipv6, "ipv6"},
        {AddressProblem::Port, "port"},
        {AddressProblem::PathDotSegment, "path-dot-segment"},
        {AddressProblem::EmptyPathSegment, "empty-path-segment"},
        {AddressProblem::PathCharacter, "path-character"},
    };
    for (const T& t : tokens) check(std::string(addressProblemToken(t.problem)) == t.token, std::string("token for ") + t.token);

    check(std::string(addressClassName(AddressClass::Loopback)) == "loopback", "class name loopback");
    check(std::string(addressClassName(AddressClass::PrivateNetwork)) == "private-network", "class name private-network");
    check(std::string(addressClassName(AddressClass::Other)) == "other", "class name other");
}

// ---------------------------------------------------------------------------------------------------------------
// V2: paths
// ---------------------------------------------------------------------------------------------------------------

ProviderEndpoint endpointOf(const char* text)
{
    const EndpointSyntaxResult result = parseEndpointSyntax(text);
    check(result.endpoint.has_value(), std::string("fixture endpoint parses: ") + text);
    return result.endpoint.value_or(ProviderEndpoint {});
}

void testPathJoin()
{
    struct J { const char* endpoint; const char* relative; const char* expected; };
    const std::vector<J> joins = {
        {"http://localhost:11434/v1", "models", "http://localhost:11434/v1/models"},
        {"http://localhost:11434/v1", "chat/completions", "http://localhost:11434/v1/chat/completions"},
        {"http://localhost:11434/v1", "responses", "http://localhost:11434/v1/responses"},
        {"http://localhost:11434", "models", "http://localhost:11434/models"},
        {"http://localhost:11434/", "models", "http://localhost:11434/models"},
        {"http://localhost/v1/", "models", "http://localhost/v1/models"},
        {"http://localhost/v1///", "models", "http://localhost/v1/models"},
        {"https://localhost:8443/api/v1", "models", "https://localhost:8443/api/v1/models"},
        {"http://127.0.0.1:80/v1", "models", "http://127.0.0.1/v1/models"},
        {"https://localhost:443/v1", "models", "https://localhost/v1/models"},
        {"http://[::1]:11434/v1", "models", "http://[::1]:11434/v1/models"},
        {"http://localhost/v1", "api/v1x", "http://localhost/v1/api/v1x"},      // not the same segment as the base's last one
        {"http://localhost/api/v1", "v1x/models", "http://localhost/api/v1/v1x/models"},
        {"http://localhost/v1", "a_b.c~d-e/f", "http://localhost/v1/a_b.c~d-e/f"},
    };
    for (const J& j : joins) {
        const auto result = joinApiPath(endpointOf(j.endpoint), j.relative);
        const std::string label = std::string("join [") + j.endpoint + "] + [" + j.relative + "]";
        check(result.success(), label + " succeeds");
        if (result.success()) check(result.value() == j.expected, label + " expected " + j.expected + " got " + result.value());
    }

    struct O { const char* endpoint; const char* origin; };
    const std::vector<O> origins = {
        {"http://localhost:11434/v1", "http://localhost:11434"},
        {"http://localhost/v1", "http://localhost"},
        {"https://localhost:8443/api/v1", "https://localhost:8443"},
        {"http://127.0.0.1:80", "http://127.0.0.1"},
        {"https://localhost:443/x", "https://localhost"},
        {"https://localhost:80", "https://localhost:80"},
        {"http://localhost:443", "http://localhost:443"},
        {"http://[::1]:11434/v1", "http://[::1]:11434"},
    };
    for (const O& o : origins) {
        check(originOf(endpointOf(o.endpoint)) == o.origin, std::string("origin of [") + o.endpoint + "] expected " + o.origin);
    }

    struct N { const char* endpoint; const char* relative; const char* expected; };
    const std::vector<N> natives = {
        {"http://localhost:11434/v1", "api/ps", "http://localhost:11434/api/ps"},
        {"http://localhost:11434/v1", "api/version", "http://localhost:11434/api/version"},
        {"http://localhost:11434", "api/tags", "http://localhost:11434/api/tags"},
        {"http://[::1]:11434/v1", "api/ps", "http://[::1]:11434/api/ps"},
        {"http://localhost/api", "api/ps", "http://localhost/api/ps"},   // origin-based: the base path is not part of it
        {"http://localhost/v1", "v1/models", "http://localhost/v1/models"},
    };
    for (const N& n : natives) {
        const auto result = joinOriginPath(endpointOf(n.endpoint), n.relative);
        const std::string label = std::string("origin join [") + n.endpoint + "] + [" + n.relative + "]";
        check(result.success(), label + " succeeds");
        if (result.success()) check(result.value() == n.expected, label + " expected " + n.expected + " got " + result.value());
    }
}

void testPathJoinRefusals()
{
    // Only an explicitly repeated "v1" is refused: the base path already ends in "/v1" and the relative path starts with "v1".
    const std::vector<std::pair<const char*, const char*>> doubled = {
        {"http://localhost/v1", "v1/models"},
        {"http://localhost/api/v1", "v1/models"},
        {"http://localhost:11434/v1/", "v1"},
        {"http://localhost/v1///", "v1/chat/completions"},
    };
    for (const auto& [endpoint, relative] : doubled) {
        const auto result = joinApiPath(endpointOf(endpoint), relative);
        check(!result.success() && result.error() && result.error()->code == "provider.path_invalid",
            std::string("repeated v1 refused: [") + endpoint + "] + [" + relative + "]");
    }

    // Equal segment names are NOT a repeated API prefix: no version guessing, no case folding, no repair of the relative path.
    struct Lawful { const char* endpoint; const char* relative; const char* expected; };
    const std::vector<Lawful> lawful = {
        {"http://localhost/prefix", "prefix/models", "http://localhost/prefix/prefix/models"},
        {"http://localhost/models", "models", "http://localhost/models/models"},
        {"http://localhost/chat", "chat/completions", "http://localhost/chat/chat/completions"},
        {"http://localhost/responses", "responses", "http://localhost/responses/responses"},
        {"http://localhost/v2", "v2/models", "http://localhost/v2/v2/models"},
        {"http://localhost/V1", "V1/models", "http://localhost/V1/V1/models"},
        {"http://localhost/api/v1", "api/models", "http://localhost/api/v1/api/models"},
        {"http://localhost/v1x", "v1x/models", "http://localhost/v1x/v1x/models"},
        {"http://localhost/v1", "models/v1", "http://localhost/v1/models/v1"},
        {"http://localhost/v1", "V1/models", "http://localhost/v1/V1/models"},
    };
    for (const Lawful& l : lawful) {
        const auto result = joinApiPath(endpointOf(l.endpoint), l.relative);
        const std::string label = std::string("equal segment is legal: [") + l.endpoint + "] + [" + l.relative + "]";
        check(result.success(), label + " succeeds");
        if (result.success()) check(result.value() == l.expected, label + " expected " + l.expected + " got " + result.value());
    }

    const std::vector<std::string> badRelatives = {
        "", "/", "/models", "models/", "models//x", "a//b", ".", "..", "../models", "a/../b", "a/./b", "a b", "a\tb", "a?b", "a#b",
        "a%2eb", "a\\b", "a:b", "a,b", "a@b", "a=b", "mod\xC3\xA9ls", std::string("a\0b", 3),
    };
    for (const std::string& relative : badRelatives) {
        const auto api = joinApiPath(endpointOf("http://localhost/v1"), relative);
        check(!api.success() && api.error() && api.error()->code == "provider.path_invalid",
            "joinApiPath refuses relative [" + shown(relative) + "]");
        const auto origin = joinOriginPath(endpointOf("http://localhost/v1"), relative);
        check(!origin.success() && origin.error() && origin.error()->code == "provider.path_invalid",
            "joinOriginPath refuses relative [" + shown(relative) + "]");
    }

    // Round trip: a joined URL is itself a valid address with the expected parts.
    const auto joined = joinApiPath(endpointOf("http://localhost:11434/v1"), "chat/completions");
    check(joined.success(), "round-trip join succeeds");
    if (joined.success()) {
        const EndpointSyntaxResult again = parseEndpointSyntax(joined.value());
        check(again.endpoint.has_value() && again.endpoint->basePath == "/v1/chat/completions" && again.endpoint->port == 11434,
            "round-trip join parses back with the same port and the extended path");
    }
}

// ---------------------------------------------------------------------------------------------------------------
// V3: policy by kind, requirement of a key, unknown kinds
// ---------------------------------------------------------------------------------------------------------------

void testPolicyAcceptedForConfigurableKinds()
{
    struct P { const char* input; const char* canonical; bool pathEmptyNote; };
    const std::vector<P> accepted = {
        {"http://localhost:11434/v1", "http://localhost:11434/v1", false},
        {"https://localhost:8443/v1", "https://localhost:8443/v1", false},
        {"http://[::1]:11434/v1", "http://[::1]:11434/v1", false},
        {"http://127.0.0.1", "http://127.0.0.1", true},
        {"HTTP://LOCALHOST/", "http://localhost", true},
        {"http://127.0.0.1:1234/v1/", "http://127.0.0.1:1234/v1", false},
    };
    for (const char* kind : {"local", "openai_compatible"}) {
        for (const P& p : accepted) {
            const auto result = parseProviderEndpoint(kind, p.input);
            const std::string label = std::string(kind) + " accepts [" + p.input + "]";
            check(result.success(), label);
            if (!result.success()) continue;
            check(result.value().endpoint.canonical() == p.canonical, label + " canonical " + p.canonical);
            check(result.value().endpoint.addressClass == AddressClass::Loopback, label + " is loopback");
            const bool hasNote = result.value().notes.size() == 1 && result.value().notes[0] == "path-empty";
            check(hasNote == p.pathEmptyNote && result.value().notes.size() == (p.pathEmptyNote ? 1u : 0u),
                label + (p.pathEmptyNote ? " carries the path-empty note" : " carries no note"));
        }
    }
}

void testPolicyRefusals()
{
    // Valid text that is not an address on this computer: policy refusal, for both kinds and both schemes.
    const std::vector<std::string> refused = {
        "http://10.0.0.5:11434/v1", "https://10.0.0.5/v1", "http://192.168.1.2", "http://172.16.5.5", "http://169.254.0.1",
        "http://[fe80::1]", "http://[fd12::1]/v1", "http://example.com/v1", "https://example.com/v1", "http://127.0.0.2",
        "http://[0:0:0:0:0:0:0:1]", "http://0.0.0.0", "http://localhost.localdomain", "http://LOCALHOST.example.com",
        "http://[2001:db8::1]", "http://[::ffff:127.0.0.1]", "http://8.8.8.8", "https://api.openai.com/v1",
    };
    for (const char* kind : {"local", "openai_compatible"}) {
        for (const std::string& input : refused) {
            const auto result = parseProviderEndpoint(kind, input);
            const std::string label = std::string(kind) + " refuses [" + input + "]";
            check(!result.success() && result.error() && result.error()->code == "provider.address_policy_refused", label);
        }
    }

    // Invalid text stays "invalid", not "policy", and the message names the problem token.
    for (const char* kind : {"local", "openai_compatible"}) {
        const auto result = parseProviderEndpoint(kind, "http://user@localhost");
        check(!result.success() && result.error() && result.error()->code == "provider.address_invalid", "userinfo is invalid, not a policy refusal");
        check(result.error() && result.error()->message.find("(userinfo)") != std::string::npos, "message names the problem token");
        const auto empty = parseProviderEndpoint(kind, "");
        check(!empty.success() && empty.error() && empty.error()->code == "provider.address_invalid"
                && empty.error()->message.find("(empty)") != std::string::npos,
            "empty text is invalid with the empty token");
    }
}

void testKinds()
{
    // Fixed-endpoint kinds are not routed through the configurable-address logic.
    for (const char* kind : {"openai", "anthropic"}) {
        const auto result = parseProviderEndpoint(kind, "http://localhost:11434/v1");
        check(!result.success() && result.error() && result.error()->code == "provider.endpoint_not_applicable",
            std::string(kind) + " is not applicable");
        const auto applies = usesConfigurableEndpoint(kind);
        check(applies.success() && applies.value() == false, std::string(kind) + " has no configurable endpoint");
    }
    for (const char* kind : {"local", "openai_compatible"}) {
        const auto applies = usesConfigurableEndpoint(kind);
        check(applies.success() && applies.value() == true, std::string(kind) + " has a configurable endpoint");
    }

    // Unknown kinds: a typed refusal everywhere, never "optional by default".
    const std::vector<std::string> unknown = {"", "OpenAI", "ollama", " local", "local ", "LOCAL", "openai-compatible", "lmstudio", "unknown"};
    for (const std::string& kind : unknown) {
        const auto parsed = parseProviderEndpoint(kind, "http://localhost:11434/v1");
        check(!parsed.success() && parsed.error() && parsed.error()->code == "provider.unknown_kind", "parse refuses unknown kind [" + kind + "]");
        const auto applies = usesConfigurableEndpoint(kind);
        check(!applies.success() && applies.error() && applies.error()->code == "provider.unknown_kind", "applicability refuses unknown kind [" + kind + "]");
        const auto requirement = credentialRequirement(kind);
        check(!requirement.success() && requirement.error() && requirement.error()->code == "provider.unknown_kind",
            "credential requirement refuses unknown kind [" + kind + "]");
    }
    // The kind check wins over a bad address: nothing about the text is examined for an unknown kind.
    const auto unknownWithBadText = parseProviderEndpoint("ollama", "not a url");
    check(!unknownWithBadText.success() && unknownWithBadText.error() && unknownWithBadText.error()->code == "provider.unknown_kind",
        "unknown kind is reported before the address text is examined");
}

void testCredentialRequirement()
{
    const auto requiredFor = [](const char* kind) {
        const auto result = credentialRequirement(kind);
        return result.success() && result.value() == CredentialRequirement::Required;
    };
    const auto optionalFor = [](const char* kind) {
        const auto result = credentialRequirement(kind);
        return result.success() && result.value() == CredentialRequirement::Optional;
    };
    check(requiredFor("openai"), "openai requires a key");
    check(requiredFor("anthropic"), "anthropic requires a key");
    check(optionalFor("openai_compatible"), "openai_compatible key is optional");
    check(optionalFor("local"), "local key is optional");

    // Consistency with the catalog: the requirement is defined for exactly the kinds the catalog knows.
    for (const char* kind : {"openai", "anthropic", "openai_compatible", "local", "", "ollama", "OpenAI"}) {
        check(credentialRequirement(kind).success() == isKnownProviderKind(kind),
            std::string("requirement defined iff the catalog knows the kind [") + kind + "]");
        check(usesConfigurableEndpoint(kind).success() == isKnownProviderKind(kind),
            std::string("applicability defined iff the catalog knows the kind [") + kind + "]");
    }
}

} // namespace

int main()
{
    testSyntaxAccepted();
    testSyntaxRejected();
    testLengthLimit();
    testProblemTokens();
    testPathJoin();
    testPathJoinRefusals();
    testPolicyAcceptedForConfigurableKinds();
    testPolicyRefusals();
    testKinds();
    testCredentialRequirement();

    std::cout << "ProviderEndpoint_tests: " << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
