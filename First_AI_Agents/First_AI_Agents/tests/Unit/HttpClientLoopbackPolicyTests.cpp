// L1-2b: composition tests for the PRODUCT HttpClient + libcurl + retry policy with the loopback connect guard.
//
// Every connection goes to a listener owned by this process on 127.0.0.1 / 127.0.0.2 / ::1, or to a reserved closed
// port. No external, LAN or DNS traffic: the "documentation" and private addresses appear only in the pure
// classifier table, which never connects. The only credential-shaped value is the fixed synthetic header
// "Authorization: Bearer L1-V20-NO-SECRET" sent to our own fixtures.
//
// Windows only (Winsock fixtures); the CMake target is registered on Windows only. A failed CHECK, an unexpected
// exception or a skipped precondition that the test needs gives a non-zero exit code. IPv6 is the one case allowed to
// be reported as SKIPPED when ::1 cannot be bound; it is listed in the summary and never counted as a pass.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped a test, 5 the fixtures could not start.

#ifdef _WIN32

#include "HttpPolicyLoopbackServer.hpp"

#include "ai/http/HttpClient.hpp"
#include "ai/http/HttpRetryPolicy.hpp"
#include "http/detail/CurlConnectPolicy.hpp"

#include <curl/curl.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
using ai::http::ConnectPolicy;
using ai::http::HttpClient;
using ai::http::HttpRequest;
using ai::http::HttpResponse;
using ai::http::TransportFailure;
namespace detail = ai::http::detail;
using ai::testing::ClosedLoopbackPort;
using ai::testing::PolicyLoopbackServer;

constexpr const char* kSyntheticSecret = "L1-V20-NO-SECRET";

int g_checks = 0;
int g_failures = 0;
bool g_skippedThisTest = false;

#define CHECK(cond)                                                                                  \
    do {                                                                                             \
        ++g_checks;                                                                                  \
        if (!(cond)) {                                                                               \
            ++g_failures;                                                                            \
            std::fprintf(stderr, "  CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
        }                                                                                            \
    } while (false)

#define CHECK_EQ(actual, expected)                                                                   \
    do {                                                                                             \
        ++g_checks;                                                                                  \
        const auto actualValue = (actual);                                                           \
        const auto expectedValue = (expected);                                                       \
        if (!(actualValue == expectedValue)) {                                                       \
            ++g_failures;                                                                            \
            std::fprintf(stderr, "  CHECK_EQ FAILED %s:%d: %s == %s (actual %lld, expected %lld)\n", \
                __FILE__, __LINE__, #actual, #expected,                                              \
                static_cast<long long>(actualValue), static_cast<long long>(expectedValue));         \
        }                                                                                            \
    } while (false)

const char* failureName(TransportFailure failure)
{
    switch (failure) {
    case TransportFailure::None: return "None";
    case TransportFailure::ConnectFailed: return "ConnectFailed";
    case TransportFailure::TimedOut: return "TimedOut";
    case TransportFailure::NameNotResolved: return "NameNotResolved";
    case TransportFailure::TlsFailed: return "TlsFailed";
    case TransportFailure::Cancelled: return "Cancelled";
    case TransportFailure::ResponseTooLarge: return "ResponseTooLarge";
    case TransportFailure::RefusedByPolicy: return "RefusedByPolicy";
    case TransportFailure::Other: return "Other";
    }
    return "?";
}

// CHECK_EQ for the failure enum with a readable name on failure.
#define CHECK_FAILURE(response, expected)                                                            \
    do {                                                                                             \
        ++g_checks;                                                                                  \
        if ((response).transportFailure != (expected)) {                                             \
            ++g_failures;                                                                            \
            std::fprintf(stderr, "  CHECK_FAILURE FAILED %s:%d: got %s, expected %s (error: %s)\n",  \
                __FILE__, __LINE__, failureName((response).transportFailure), failureName(expected), \
                (response).errorMessage.c_str());                                                    \
        }                                                                                            \
    } while (false)

// ---- environment control ------------------------------------------------------------------------------------------

// Windows environment names are case-insensitive, so one name covers both http_proxy and HTTP_PROXY. The scope clears
// every proxy-related variable libcurl may read, optionally sets http_proxy, and restores everything on exit.
class ScopedProxyEnvironment {
public:
    explicit ScopedProxyEnvironment(const std::string& httpProxy)
    {
        for (const char* name : kNames) {
            saved_.push_back(read(name));
            write(name, std::nullopt);
        }
        if (!httpProxy.empty()) write("http_proxy", httpProxy);
    }
    ~ScopedProxyEnvironment()
    {
        for (std::size_t i = 0; i < kNames.size(); ++i) write(kNames[i], saved_[i]);
    }
    ScopedProxyEnvironment(const ScopedProxyEnvironment&) = delete;
    ScopedProxyEnvironment& operator=(const ScopedProxyEnvironment&) = delete;

private:
    static inline const std::vector<const char*> kNames {"http_proxy", "https_proxy", "all_proxy", "no_proxy"};

    static std::optional<std::string> read(const char* name)
    {
        char* value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) return std::nullopt;
        std::string text(value);
        std::free(value);
        return text;
    }
    static void write(const char* name, const std::optional<std::string>& value)
    {
        _putenv_s(name, value ? value->c_str() : "");   // an empty value removes the variable on Windows
    }

    std::vector<std::optional<std::string>> saved_;
};

// ---- helpers ------------------------------------------------------------------------------------------------------

HttpRequest makeRequest(const std::string& url, ConnectPolicy policy)
{
    HttpRequest request;
    request.url = url;
    request.method = "GET";
    request.headers["Authorization"] = std::string("Bearer ") + kSyntheticSecret;
    request.connectTimeout = 5000ms;
    request.totalTimeout = 10000ms;
    request.connectPolicy = policy;
    return request;
}

HttpResponse sendLogical(const HttpRequest& request)
{
    HttpClient client;
    return client.send(request);
}

struct Snapshot {
    long performs {detail::performCallCount()};
    long opened {detail::socketsOpenedByGuard()};
    long closed {detail::socketsClosedByGuard()};
    [[nodiscard]] long performsSince() const { return detail::performCallCount() - performs; }
    [[nodiscard]] long openedSince() const { return detail::socketsOpenedByGuard() - opened; }
    [[nodiscard]] long closedSince() const { return detail::socketsClosedByGuard() - closed; }
};

void checkNoSecret(const HttpResponse& response)
{
    CHECK(response.errorMessage.find(kSyntheticSecret) == std::string::npos);
    CHECK(response.body.find(kSyntheticSecret) == std::string::npos);
}

void checkServerHealthy(const PolicyLoopbackServer& server)
{
    CHECK(server.ready());
    CHECK(!server.workerFailed());
    if (server.workerFailed()) std::fprintf(stderr, "  server failure: %s\n", server.failureText().c_str());
}

// ---- pure tests ---------------------------------------------------------------------------------------------------

std::vector<unsigned char> bytesOf(const void* data, std::size_t size)
{
    const auto* first = static_cast<const unsigned char*>(data);
    return std::vector<unsigned char>(first, first + size);
}

std::vector<unsigned char> v4(const char* text, unsigned short port = 11434)
{
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    CHECK(inet_pton(AF_INET, text, &address.sin_addr) == 1);
    return bytesOf(&address, sizeof(address));
}

std::vector<unsigned char> v6(const char* text, unsigned short port = 11434)
{
    sockaddr_in6 address {};
    address.sin6_family = AF_INET6;
    address.sin6_port = htons(port);
    CHECK(inet_pton(AF_INET6, text, &address.sin6_addr) == 1);
    return bytesOf(&address, sizeof(address));
}

std::vector<unsigned char> withFamily(std::vector<unsigned char> bytes, unsigned short family)
{
    std::memcpy(bytes.data(), &family, sizeof(family));   // sa_family is the first member on Windows
    return bytes;
}

void classifierSockaddr()
{
    struct Row {
        const char* name;
        std::vector<unsigned char> bytes;
        bool allowed;
    };
    const std::vector<Row> rows = {
        {"ipv4 127.0.0.1", v4("127.0.0.1"), true},
        {"ipv4 127.0.0.1 other port", v4("127.0.0.1", 80), true},
        {"ipv6 ::1", v6("::1"), true},
        {"ipv4 127.0.0.2", v4("127.0.0.2"), false},
        {"ipv4 127.0.0.0", v4("127.0.0.0"), false},
        {"ipv4 127.1.2.3", v4("127.1.2.3"), false},
        {"ipv4 127.255.255.255", v4("127.255.255.255"), false},
        {"ipv4 0.0.0.0", v4("0.0.0.0"), false},
        {"ipv4 10.0.0.1", v4("10.0.0.1"), false},
        {"ipv4 172.16.0.1", v4("172.16.0.1"), false},
        {"ipv4 192.168.1.1", v4("192.168.1.1"), false},
        {"ipv4 169.254.1.1 link-local", v4("169.254.1.1"), false},
        {"ipv4 192.0.2.1 TEST-NET-1 (pure table only)", v4("192.0.2.1"), false},
        {"ipv4 198.51.100.1 TEST-NET-2 (pure table only)", v4("198.51.100.1"), false},
        {"ipv4 203.0.113.1 TEST-NET-3 (pure table only)", v4("203.0.113.1"), false},
        {"ipv4 255.255.255.255", v4("255.255.255.255"), false},
        {"ipv6 ::", v6("::"), false},
        {"ipv6 ::ffff:127.0.0.1 mapped", v6("::ffff:127.0.0.1"), false},
        {"ipv6 ::ffff:7f00:1 mapped (hex form)", v6("::ffff:7f00:1"), false},
        {"ipv6 ::127.0.0.1 compatible", v6("::127.0.0.1"), false},
        {"ipv6 ::2", v6("::2"), false},
        {"ipv6 fe80::1 link-local", v6("fe80::1"), false},
        {"ipv6 fd00::1 unique-local", v6("fd00::1"), false},
        {"ipv6 2001:db8::1 documentation", v6("2001:db8::1"), false},
        {"family AF_UNSPEC with ipv4 body", withFamily(v4("127.0.0.1"), AF_UNSPEC), false},
        {"family AF_UNIX with ipv4 body", withFamily(v4("127.0.0.1"), AF_UNIX), false},
        {"family 0xFFFF with ipv4 body", withFamily(v4("127.0.0.1"), 0xFFFF), false},
        {"ipv4 family with ipv6-sized struct", withFamily(v6("::1"), AF_INET), false},
        {"ipv6 family with ipv4-sized struct", withFamily(v4("127.0.0.1"), AF_INET6), false},
    };
    for (const Row& row : rows) {
        const bool actual = detail::isAllowedLoopbackSockaddr(row.bytes.data(), row.bytes.size());
        if (actual != row.allowed) std::fprintf(stderr, "  classifier row failed: %s\n", row.name);
        CHECK(actual == row.allowed);
    }

    // Corrupted lengths and pointers.
    const std::vector<unsigned char> good4 = v4("127.0.0.1");
    const std::vector<unsigned char> good6 = v6("::1");
    CHECK(!detail::isAllowedLoopbackSockaddr(nullptr, good4.size()));
    CHECK(!detail::isAllowedLoopbackSockaddr(good4.data(), 0));
    CHECK(!detail::isAllowedLoopbackSockaddr(good4.data(), 1));
    CHECK(!detail::isAllowedLoopbackSockaddr(good4.data(), 2));
    CHECK(!detail::isAllowedLoopbackSockaddr(good4.data(), good4.size() - 1));
    CHECK(!detail::isAllowedLoopbackSockaddr(good6.data(), good6.size() - 1));
    std::vector<unsigned char> padded4 = good4;
    padded4.push_back(0);
    std::vector<unsigned char> padded6 = good6;
    padded6.resize(padded6.size() + 4, 0);
    CHECK(!detail::isAllowedLoopbackSockaddr(padded4.data(), padded4.size()));
    CHECK(!detail::isAllowedLoopbackSockaddr(padded6.data(), padded6.size()));
}

void classifierCurlCodes()
{
    struct Row {
        int code;
        TransportFailure expected;
    };
    const std::vector<Row> rows = {
        {CURLE_OK, TransportFailure::None},
        {CURLE_COULDNT_RESOLVE_HOST, TransportFailure::NameNotResolved},
        {CURLE_COULDNT_RESOLVE_PROXY, TransportFailure::NameNotResolved},
        {CURLE_COULDNT_CONNECT, TransportFailure::ConnectFailed},
        {CURLE_OPERATION_TIMEDOUT, TransportFailure::TimedOut},
        {CURLE_ABORTED_BY_CALLBACK, TransportFailure::Cancelled},
        {CURLE_SSL_CONNECT_ERROR, TransportFailure::TlsFailed},
        {CURLE_PEER_FAILED_VERIFICATION, TransportFailure::TlsFailed},
        {CURLE_SSL_CERTPROBLEM, TransportFailure::TlsFailed},
        {CURLE_SSL_CACERT_BADFILE, TransportFailure::TlsFailed},
        {CURLE_SSL_INVALIDCERTSTATUS, TransportFailure::TlsFailed},
        {CURLE_GOT_NOTHING, TransportFailure::Other},
        {CURLE_RECV_ERROR, TransportFailure::Other},
        {CURLE_SEND_ERROR, TransportFailure::Other},
        {CURLE_WRITE_ERROR, TransportFailure::Other},
        {CURLE_UNSUPPORTED_PROTOCOL, TransportFailure::Other},
        {9999, TransportFailure::Other},
    };
    for (const Row& row : rows) {
        if (detail::classifyCurlCode(row.code) != row.expected) std::fprintf(stderr, "  curl code %d\n", row.code);
        CHECK(detail::classifyCurlCode(row.code) == row.expected);
    }
}

void defaultsAndLayout()
{
    const HttpRequest request;
    CHECK(request.connectPolicy == ConnectPolicy::Unrestricted);
    CHECK(request.useEnvironmentProxy);
    CHECK(request.allowRetry);

    // The old positional form still means what it meant; every new field is at its neutral default.
    const HttpResponse response {200, "body", {}, {}};
    CHECK_EQ(response.statusCode, 200);
    CHECK(response.transportFailure == TransportFailure::None);
    CHECK(!response.nativeCurlCode.has_value());
    CHECK_EQ(response.transportAttempts, 0);
    CHECK_EQ(response.connectAttempts, 0);
    CHECK_EQ(response.blockedConnectAttempts, 0);
    CHECK(response.isSuccess());
    const HttpResponse failedOld {0, {}, {}, "transport timeout"};
    CHECK(failedOld.hasTransportError());
    CHECK(failedOld.transportFailure == TransportFailure::None);   // an old-style error stays retryable
    CHECK(ai::http::isRetryableResponse(failedOld));
}

HttpResponse scripted(int status, std::string error = {})
{
    return HttpResponse {status, {}, {}, std::move(error)};
}

void retryPolicyPure()
{
    const auto noSleepRecorder = [](std::vector<std::chrono::milliseconds>& sleeps) {
        return [&sleeps](std::chrono::milliseconds delay) { sleeps.push_back(delay); };
    };

    // Default: three attempts with the old 1x/2x backoff, whatever the retryable cause.
    for (const int status : {429, 500, 503}) {
        std::vector<std::chrono::milliseconds> sleeps;
        int sends = 0;
        const HttpRequest request;
        const HttpResponse response = ai::http::sendWithRetry(
            request, [&] { ++sends; return scripted(status); }, noSleepRecorder(sleeps), 3, 10ms);
        CHECK_EQ(sends, 3);
        CHECK_EQ(response.transportAttempts, 3);
        CHECK_EQ(sleeps.size(), static_cast<std::size_t>(2));
        CHECK(response.statusCode == status);
    }
    {
        std::vector<std::chrono::milliseconds> sleeps;
        int sends = 0;
        const HttpRequest request;
        const HttpResponse response = ai::http::sendWithRetry(
            request, [&] { ++sends; return scripted(0, "transport timeout"); }, noSleepRecorder(sleeps), 3, 10ms);
        CHECK_EQ(sends, 3);
        CHECK_EQ(response.transportAttempts, 3);
    }

    // allowRetry=false: exactly one attempt and no backoff, after a transport error and after 429/5xx.
    for (const int status : {0, 429, 500, 503}) {
        std::vector<std::chrono::milliseconds> sleeps;
        int sends = 0;
        HttpRequest request;
        request.allowRetry = false;
        const HttpResponse response = ai::http::sendWithRetry(
            request, [&] { ++sends; return status == 0 ? scripted(0, "transport timeout") : scripted(status); },
            noSleepRecorder(sleeps), 3, 10ms);
        CHECK_EQ(sends, 1);
        CHECK_EQ(response.transportAttempts, 1);
        CHECK(sleeps.empty());
    }

    // A refusal by the connect policy is never repeated, even with the default allowRetry=true.
    {
        std::vector<std::chrono::milliseconds> sleeps;
        int sends = 0;
        const HttpRequest request;
        const HttpResponse response = ai::http::sendWithRetry(
            request,
            [&] {
                ++sends;
                HttpResponse refused = scripted(0, "refused");
                refused.transportFailure = TransportFailure::RefusedByPolicy;
                return refused;
            },
            noSleepRecorder(sleeps), 3, 10ms);
        CHECK_EQ(sends, 1);
        CHECK_EQ(response.transportAttempts, 1);
        CHECK(sleeps.empty());
        CHECK(!ai::http::isRetryableResponse(response));
    }

    // The existing veto keeps its meaning: a vetoed response ends the loop with no wait and no further send.
    {
        std::vector<std::chrono::milliseconds> sleeps;
        int sends = 0;
        const HttpRequest request;
        const HttpResponse response = ai::http::sendWithRetry(
            request, [&] { ++sends; return scripted(429); }, noSleepRecorder(sleeps), 3, 10ms,
            [](const HttpResponse&) { return true; });
        CHECK_EQ(sends, 1);
        CHECK_EQ(response.transportAttempts, 1);
        CHECK(sleeps.empty());
    }

    // Counters are summed over the whole logical send, not taken from the last attempt only.
    {
        std::vector<std::chrono::milliseconds> sleeps;
        int sends = 0;
        const HttpRequest request;
        const HttpResponse response = ai::http::sendWithRetry(
            request,
            [&] {
                ++sends;
                HttpResponse attempt = scripted(sends < 3 ? 503 : 200);
                attempt.connectAttempts = 2;
                attempt.blockedConnectAttempts = sends;   // 1 + 2 + 3
                return attempt;
            },
            noSleepRecorder(sleeps), 3, 10ms);
        CHECK_EQ(response.statusCode, 200);
        CHECK_EQ(response.transportAttempts, 3);
        CHECK_EQ(response.connectAttempts, 6);
        CHECK_EQ(response.blockedConnectAttempts, 6);
    }

    // Cancellation still stops the loop exactly as before.
    {
        std::vector<std::chrono::milliseconds> sleeps;
        int sends = 0;
        HttpRequest request;
        request.cancellationRequested = [] { return true; };
        const HttpResponse response = ai::http::sendWithRetry(
            request, [&] { ++sends; return scripted(503); }, noSleepRecorder(sleeps), 3, 10ms);
        CHECK_EQ(sends, 1);
        CHECK_EQ(response.transportAttempts, 1);
    }
}

// ---- product composition tests (real HttpClient + libcurl + own loopback fixtures) -------------------------------

void positiveIpv4()
{
    PolicyLoopbackServer server("127.0.0.1", 200, "L1-2B-OK-V4");
    checkServerHealthy(server);
    const Snapshot before;
    const HttpResponse response = sendLogical(makeRequest(server.url(), ConnectPolicy::LoopbackOnly));
    CHECK_EQ(response.statusCode, 200);
    CHECK(response.body == "L1-2B-OK-V4");
    CHECK_FAILURE(response, TransportFailure::None);
    CHECK(response.errorMessage.empty());
    CHECK(response.nativeCurlCode == std::optional<int> {0});
    CHECK_EQ(response.connectAttempts, 1);
    CHECK_EQ(response.blockedConnectAttempts, 0);
    CHECK_EQ(response.transportAttempts, 1);
    CHECK_EQ(server.requests(), 1);
    CHECK(server.sawAuthorization());   // an allowed address does receive the request, key included
    CHECK_EQ(before.performsSince(), 1);
    CHECK_EQ(before.openedSince(), 1);
    CHECK_EQ(before.closedSince(), before.openedSince());
    CHECK(!server.workerFailed());
}

void positiveIpv6()
{
    PolicyLoopbackServer server("::1", 200, "L1-2B-OK-V6");
    if (!server.ready()) {
        g_skippedThisTest = true;
        std::fprintf(stderr, "  SKIPPED: ::1 cannot be bound on this machine\n");
        return;
    }
    const Snapshot before;
    const HttpResponse response = sendLogical(makeRequest(server.url(), ConnectPolicy::LoopbackOnly));
    CHECK_EQ(response.statusCode, 200);
    CHECK(response.body == "L1-2B-OK-V6");
    CHECK_FAILURE(response, TransportFailure::None);
    CHECK_EQ(response.connectAttempts, 1);
    CHECK_EQ(response.blockedConnectAttempts, 0);
    CHECK_EQ(server.requests(), 1);
    CHECK_EQ(before.closedSince(), before.openedSince());
    CHECK(!server.workerFailed());
}

void forbiddenResolvedAddressIsRefused()
{
    PolicyLoopbackServer trap("127.0.0.2", 200, "L1-2B-TRAP");
    CHECK(trap.ready());          // a missing trap would silently weaken this test: fail instead
    if (!trap.ready()) return;
    const std::string url = trap.localhostUrl();   // the string filters see "localhost"
    detail::ScopedResolveOverride resolve("localhost", trap.port(), "127.0.0.2");

    {
        const Snapshot before;
        const HttpResponse response = sendLogical(makeRequest(url, ConnectPolicy::LoopbackOnly));
        CHECK_FAILURE(response, TransportFailure::RefusedByPolicy);
        CHECK(response.hasTransportError());
        CHECK(!response.isSuccess());
        CHECK_EQ(response.statusCode, 0);
        CHECK(response.nativeCurlCode == std::optional<int> {CURLE_COULDNT_CONNECT});   // libcurl did return this
        CHECK_EQ(response.connectAttempts, 0);
        CHECK(response.blockedConnectAttempts >= 1);
        CHECK_EQ(response.transportAttempts, 1);   // default allowRetry=true, yet a policy refusal is not repeated
        CHECK_EQ(before.performsSince(), 1);       // the scenario really reached libcurl and its callback
        CHECK_EQ(before.openedSince(), 0);         // no client socket was ever created
        CHECK_EQ(before.closedSince(), 0);
        CHECK_EQ(trap.accepts(), 0);
        CHECK_EQ(trap.bytesReceived(), 0);
        CHECK(!trap.sawAuthorization());
        checkNoSecret(response);
    }

    // Control in the same isolated environment: without the policy the same request does reach the trap, key
    // included. This is what makes the empty trap above mean something.
    {
        const HttpResponse response = sendLogical(makeRequest(url, ConnectPolicy::Unrestricted));
        CHECK_EQ(response.statusCode, 200);
        CHECK(response.body == "L1-2B-TRAP");
        CHECK_EQ(response.blockedConnectAttempts, 0);
        CHECK_EQ(trap.requests(), 1);
        CHECK(trap.sawAuthorization());
    }
    CHECK(!trap.workerFailed());
}

void ipv4MappedResolvedAddressIsRefused()
{
    PolicyLoopbackServer target("127.0.0.1", 200, "L1-2B-TARGET");
    checkServerHealthy(target);
    detail::ScopedResolveOverride resolve("localhost", target.port(), "[::ffff:127.0.0.1]");
    const Snapshot before;
    const HttpResponse response = sendLogical(makeRequest(target.localhostUrl(), ConnectPolicy::LoopbackOnly));
    CHECK_FAILURE(response, TransportFailure::RefusedByPolicy);
    CHECK_EQ(response.connectAttempts, 0);
    CHECK(response.blockedConnectAttempts >= 1);
    CHECK_EQ(before.openedSince(), 0);
    CHECK_EQ(target.accepts(), 0);
    CHECK_EQ(target.bytesReceived(), 0);
}

void closedPortIsConnectFailure()
{
    ClosedLoopbackPort closed;
    CHECK(closed.ready());
    if (!closed.ready()) return;
    HttpRequest request = makeRequest("http://127.0.0.1:" + std::to_string(closed.port()) + "/v1/models",
        ConnectPolicy::LoopbackOnly);
    request.allowRetry = false;
    const Snapshot before;
    const HttpResponse response = sendLogical(request);
    CHECK_FAILURE(response, TransportFailure::ConnectFailed);   // an allowed address that refused is NOT a policy refusal
    CHECK(response.nativeCurlCode == std::optional<int> {CURLE_COULDNT_CONNECT});
    CHECK_EQ(response.transportAttempts, 1);
    CHECK_EQ(response.connectAttempts, 1);
    CHECK_EQ(response.blockedConnectAttempts, 0);
    CHECK_EQ(before.performsSince(), 1);
    CHECK_EQ(before.closedSince(), before.openedSince());   // the socket opened for the refused connect was closed
    CHECK(response.errorMessage.find("connect policy") == std::string::npos);
    checkNoSecret(response);
}

void mixedCandidates()
{
    // 127.0.0.2 is refused by the guard, 127.0.0.1 is allowed: the request succeeds and both are counted.
    {
        PolicyLoopbackServer target("127.0.0.1", 200, "L1-2B-MIXED-OK");
        checkServerHealthy(target);
        detail::ScopedResolveOverride resolve("localhost", target.port(), "127.0.0.2,127.0.0.1");
        const HttpResponse response = sendLogical(makeRequest(target.localhostUrl(), ConnectPolicy::LoopbackOnly));
        CHECK_EQ(response.statusCode, 200);
        CHECK(response.body == "L1-2B-MIXED-OK");
        CHECK_FAILURE(response, TransportFailure::None);
        CHECK_EQ(response.blockedConnectAttempts, 1);
        CHECK_EQ(response.connectAttempts, 1);
        CHECK_EQ(target.requests(), 1);
    }
    // Same candidates but the allowed one refuses the connection: blocked>0 must NOT turn the whole failure into a
    // policy refusal, because an allowed candidate really was tried.
    {
        ClosedLoopbackPort closed;
        CHECK(closed.ready());
        if (!closed.ready()) return;
        detail::ScopedResolveOverride resolve("localhost", closed.port(), "127.0.0.2,127.0.0.1");
        HttpRequest request = makeRequest(
            "http://localhost:" + std::to_string(closed.port()) + "/v1/models", ConnectPolicy::LoopbackOnly);
        request.allowRetry = false;
        const HttpResponse response = sendLogical(request);
        CHECK_FAILURE(response, TransportFailure::ConnectFailed);
        CHECK_EQ(response.blockedConnectAttempts, 1);
        CHECK_EQ(response.connectAttempts, 1);
        CHECK(response.nativeCurlCode == std::optional<int> {CURLE_COULDNT_CONNECT});
    }
}

void nativeSocketFailureIsNotPolicy()
{
    PolicyLoopbackServer target("127.0.0.1", 200, "L1-2B-NEVER");
    checkServerHealthy(target);
    detail::ScopedSocketCreateFailure injected;
    HttpRequest request = makeRequest(target.url(), ConnectPolicy::LoopbackOnly);
    request.allowRetry = false;
    const Snapshot before;
    const HttpResponse response = sendLogical(request);
    CHECK_FAILURE(response, TransportFailure::ConnectFailed);   // the address was allowed; only socket creation failed
    CHECK_EQ(response.connectAttempts, 1);
    CHECK_EQ(response.blockedConnectAttempts, 0);
    CHECK(response.nativeCurlCode == std::optional<int> {CURLE_COULDNT_CONNECT});
    CHECK_EQ(target.accepts(), 0);
    CHECK_EQ(before.openedSince(), 0);
    CHECK_EQ(before.closedSince(), 0);
}

void setupFailureFailsClosed()
{
    PolicyLoopbackServer trap("127.0.0.2", 200, "L1-2B-TRAP");
    PolicyLoopbackServer proxyTrap("127.0.0.1", 200, "L1-2B-PROXY");
    CHECK(trap.ready());
    CHECK(proxyTrap.ready());
    if (!trap.ready() || !proxyTrap.ready()) return;

    // An environment proxy and a pinned resolution to the forbidden address are both live: if a failed setup step were
    // ignored, the request would reach the trap (guard steps) or the proxy trap (proxy steps).
    ScopedProxyEnvironment env("http://127.0.0.1:" + std::to_string(proxyTrap.port()));
    detail::ScopedResolveOverride resolve("localhost", trap.port(), "127.0.0.2");
    const std::string url = trap.localhostUrl();

    const detail::SetupStep steps[] = {
        detail::SetupStep::OpenSocketFunction, detail::SetupStep::OpenSocketData,
        detail::SetupStep::CloseSocketFunction, detail::SetupStep::CloseSocketData,
        detail::SetupStep::Proxy, detail::SetupStep::NoProxy,
    };
    static_assert(sizeof(steps) / sizeof(steps[0]) == static_cast<std::size_t>(detail::kSetupStepCount));

    const auto checkRefusedBeforeNetwork = [&](const HttpResponse& response, const Snapshot& before, detail::SetupStep step) {
        if (response.transportFailure != TransportFailure::RefusedByPolicy)
            std::fprintf(stderr, "  step: %s\n", detail::setupStepName(step));
        CHECK_FAILURE(response, TransportFailure::RefusedByPolicy);
        CHECK(!response.nativeCurlCode.has_value());           // libcurl was never asked: no invented code
        CHECK_EQ(response.transportAttempts, 1);               // one sendOnce, even with the default allowRetry
        CHECK_EQ(response.connectAttempts, 0);
        CHECK_EQ(response.blockedConnectAttempts, 0);
        CHECK_EQ(before.performsSince(), 0);                   // curl_easy_perform was never called
        CHECK_EQ(before.openedSince(), 0);
        CHECK(response.errorMessage.find(detail::setupStepName(step)) != std::string::npos);
        checkNoSecret(response);
        CHECK_EQ(trap.accepts(), 0);
        CHECK_EQ(proxyTrap.accepts(), 0);
    };

    for (const detail::SetupStep step : steps) {
        const bool proxyStep = step == detail::SetupStep::Proxy || step == detail::SetupStep::NoProxy;
        // LoopbackOnly needs all six steps.
        {
            detail::ScopedSetupFailure failure(step);
            const Snapshot before;
            const HttpResponse response = sendLogical(makeRequest(url, ConnectPolicy::LoopbackOnly));
            checkRefusedBeforeNetwork(response, before, step);
        }
        // Unrestricted + explicit useEnvironmentProxy=false needs only the proxy steps; the guard steps are not used.
        if (proxyStep) {
            detail::ScopedSetupFailure failure(step);
            HttpRequest request = makeRequest(url, ConnectPolicy::Unrestricted);
            request.useEnvironmentProxy = false;
            const Snapshot before;
            const HttpResponse response = sendLogical(request);
            checkRefusedBeforeNetwork(response, before, step);
        }
    }

    // A failing step that the request does not need changes nothing: the default Unrestricted request does not touch
    // the proxy switch, so it is sent (through the live environment proxy), proving the injection is step-specific.
    {
        detail::ScopedSetupFailure failure(detail::SetupStep::Proxy);
        const HttpResponse response = sendLogical(makeRequest(url, ConnectPolicy::Unrestricted));
        CHECK_EQ(response.statusCode, 200);
        CHECK(response.body == "L1-2B-PROXY");
        CHECK_EQ(proxyTrap.requests(), 1);
    }
    CHECK(!trap.workerFailed());
    CHECK(!proxyTrap.workerFailed());
}

void proxyComposition()
{
    PolicyLoopbackServer target("127.0.0.1", 200, "L1-2B-TARGET");
    PolicyLoopbackServer proxyTrap("127.0.0.1", 200, "L1-2B-PROXY");
    checkServerHealthy(target);
    checkServerHealthy(proxyTrap);
    if (!target.ready() || !proxyTrap.ready()) return;
    ScopedProxyEnvironment env("http://127.0.0.1:" + std::to_string(proxyTrap.port()));
    const std::string url = target.url();

    // Positive control: with the historical defaults the environment proxy IS used. Without this an empty proxy
    // counter below would prove nothing.
    {
        const HttpResponse response = sendLogical(makeRequest(url, ConnectPolicy::Unrestricted));
        CHECK_EQ(response.statusCode, 200);
        CHECK(response.body == "L1-2B-PROXY");
        CHECK_EQ(proxyTrap.requests(), 1);
        CHECK_EQ(target.requests(), 0);
        CHECK(proxyTrap.firstRequestLine().rfind("GET http://127.0.0.1:", 0) == 0);   // absolute-form: a proxy request
    }

    struct Case {
        const char* name;
        ConnectPolicy policy;
        bool useEnvironmentProxy;
    };
    const Case cases[] = {
        {"Unrestricted + useEnvironmentProxy=false", ConnectPolicy::Unrestricted, false},
        {"LoopbackOnly + default useEnvironmentProxy (forced off)", ConnectPolicy::LoopbackOnly, true},
        {"LoopbackOnly + useEnvironmentProxy=false", ConnectPolicy::LoopbackOnly, false},
    };
    int expectedTargetRequests = 0;
    for (const Case& testCase : cases) {
        HttpRequest request = makeRequest(url, testCase.policy);
        request.useEnvironmentProxy = testCase.useEnvironmentProxy;
        const HttpResponse response = sendLogical(request);
        ++expectedTargetRequests;
        if (response.body != "L1-2B-TARGET") std::fprintf(stderr, "  case: %s\n", testCase.name);
        CHECK_EQ(response.statusCode, 200);
        CHECK(response.body == "L1-2B-TARGET");
        CHECK_EQ(proxyTrap.requests(), 1);                     // unchanged since the control
        CHECK_EQ(target.requests(), expectedTargetRequests);
        CHECK_FAILURE(response, TransportFailure::None);
    }
    CHECK(target.firstRequestLine().rfind("GET /v1/models", 0) == 0);   // origin-form: sent straight to the target
}

void retryControlRealTransport()
{
    // Default: the historical three attempts (1 s + 2 s real backoff: the only real pause in this target).
    {
        PolicyLoopbackServer server("127.0.0.1", 500, "L1-2B-ERR");
        checkServerHealthy(server);
        const Snapshot before;
        const HttpResponse response = sendLogical(makeRequest(server.url(), ConnectPolicy::LoopbackOnly));
        CHECK_EQ(response.statusCode, 500);
        CHECK_EQ(response.transportAttempts, 3);
        CHECK_EQ(server.requests(), 3);
        CHECK_EQ(before.performsSince(), 3);
        CHECK_EQ(response.connectAttempts, 3);
        CHECK_EQ(before.closedSince(), before.openedSince());
    }
    for (const int status : {500, 429}) {
        PolicyLoopbackServer server("127.0.0.1", status, "L1-2B-ERR");
        checkServerHealthy(server);
        HttpRequest request = makeRequest(server.url(), ConnectPolicy::LoopbackOnly);
        request.allowRetry = false;
        const HttpResponse response = sendLogical(request);
        CHECK_EQ(response.statusCode, status);
        CHECK_EQ(response.transportAttempts, 1);
        CHECK_EQ(server.requests(), 1);
    }
    // The existing veto still stops retries on the real transport.
    {
        PolicyLoopbackServer server("127.0.0.1", 429, "L1-2B-ERR");
        checkServerHealthy(server);
        HttpClient client;
        const HttpResponse response = client.send(
            makeRequest(server.url(), ConnectPolicy::Unrestricted), [](const HttpResponse&) { return true; });
        CHECK_EQ(response.statusCode, 429);
        CHECK_EQ(response.transportAttempts, 1);
        CHECK_EQ(server.requests(), 1);
    }
}

void preLibraryRefusalUnchanged()
{
    // The pre-existing HTTPS rule refuses before libcurl exists; it keeps its text, gets the generic cause and no
    // native code. (A single attempt is requested only to avoid the historical backoff in the test.)
    HttpRequest request = makeRequest("http://example.invalid/v1/models", ConnectPolicy::Unrestricted);
    request.allowRetry = false;
    const Snapshot before;
    const HttpResponse response = sendLogical(request);
    CHECK(response.errorMessage == "HTTP endpoint must use HTTPS unless the host is localhost.");
    CHECK_FAILURE(response, TransportFailure::Other);
    CHECK(!response.nativeCurlCode.has_value());
    CHECK_EQ(response.transportAttempts, 1);
    CHECK_EQ(before.performsSince(), 0);
}

struct TestCase {
    const char* name;
    std::function<void()> run;
};

} // namespace

int main()
{
    ai::testing::WinsockSession winsock;
    if (!winsock.ok()) {
        std::fprintf(stderr, "fixtures: WSAStartup failed\n");
        return 5;
    }
    // Nothing outside this process may influence the run: every proxy variable is cleared for the whole run and
    // restored at exit; individual tests set only their own loopback proxy trap.
    ScopedProxyEnvironment cleanEnvironment("");

    const std::vector<TestCase> tests = {
        {"classifier: binary sockaddr table (V19)", classifierSockaddr},
        {"classifier: libcurl code -> TransportFailure", classifierCurlCodes},
        {"defaults and positional layout", defaultsAndLayout},
        {"retry policy (pure, fake sleep)", retryPolicyPure},
        {"positive: IPv4 through product client", positiveIpv4},
        {"positive: IPv6 through product client", positiveIpv6},
        {"forbidden resolved address refused before socket (+ unrestricted control)", forbiddenResolvedAddressIsRefused},
        {"IPv4-mapped resolved address refused", ipv4MappedResolvedAddressIsRefused},
        {"closed allowed port is ConnectFailed, one attempt", closedPortIsConnectFailure},
        {"mixed candidates: blocked + allowed", mixedCandidates},
        {"native socket failure is not a policy refusal", nativeSocketFailureIsNotPolicy},
        {"setup failure fails closed (all steps)", setupFailureFailsClosed},
        {"proxy composition with positive control", proxyComposition},
        {"retry control on the real transport", retryControlRealTransport},
        {"pre-library refusal keeps its behaviour", preLibraryRefusalUnchanged},
    };

    int exceptions = 0;
    int skipped = 0;
    for (const TestCase& test : tests) {
        const int failuresBefore = g_failures;
        const int checksBefore = g_checks;
        g_skippedThisTest = false;
        const auto started = std::chrono::steady_clock::now();
        try {
            test.run();
        } catch (const std::exception& error) {
            ++exceptions;
            std::fprintf(stderr, "  EXCEPTION: %s\n", error.what());
        } catch (...) {
            ++exceptions;
            std::fprintf(stderr, "  EXCEPTION: unknown\n");
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count();
        const char* verdict = g_failures != failuresBefore ? "FAIL" : (g_skippedThisTest ? "SKIPPED" : "PASS");
        if (g_skippedThisTest) ++skipped;
        std::printf("[%s] %s (%d checks, %lld ms)\n", verdict, test.name, g_checks - checksBefore,
            static_cast<long long>(ms));
        std::fflush(stdout);
    }

    std::printf("HttpClientLoopbackPolicy_tests: %d checks, %d failed, %d exceptions, %d skipped\n",
        g_checks, g_failures, exceptions, skipped);
    if (exceptions != 0) return 3;
    return g_failures == 0 ? 0 : 1;
}

#else // !_WIN32

#error "HttpClientLoopbackPolicy_tests is registered for Windows only"

#endif
