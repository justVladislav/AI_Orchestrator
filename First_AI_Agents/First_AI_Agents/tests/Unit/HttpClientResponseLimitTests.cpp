// L1-2c / T3: response-body limit and the transport's own stop cause, through the PRODUCT HttpClient + libcurl and
// through the private receiver component directly.
//
// Every connection goes to a scripted listener owned by this process on 127.0.0.1 (own ports, synthetic data only: no
// 11434, no external DNS/TLS/API, no keys). The only credential-shaped value is the synthetic header
// "Authorization: Bearer L1-V20-NO-SECRET" sent to our own fixtures. Bodies are never printed.
//
// Windows only (Winsock fixture); the CMake target is registered on Windows only. Native libcurl codes observed for
// framing errors are printed ("observed native=...") so the report can quote them; the test asserts what must hold
// whatever the platform returns (not success, empty body, not "too large"), and the BodyIncomplete mapping only where
// libcurl actually returned CURLE_PARTIAL_FILE.
//
// Every scripted server of an ordinary scenario is an AuditedServer: when its scope ends it is stopped and JOINED, and only
// then is its final state judged (no worker failure, no internal deadline hit) and counted into the checks. Tests of the
// fixture itself (bounded I/O, stop, a late worker failure) use the plain server and assert their own expectations.
//
// Exit codes: 0 all passed, 1 a check failed (including a fixture audit), 3 an exception escaped a test, 5 the fixtures
// could not start.

#ifdef _WIN32

#include "HttpResponseLoopbackServer.hpp"

#include "ai/http/HttpClient.hpp"
#include "ai/http/HttpRetryPolicy.hpp"
#include "http/detail/CurlConnectPolicy.hpp"
#include "http/detail/CurlResponseReceiver.hpp"

#include <curl/curl.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <limits>
#include <optional>
#include <thread>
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
using ai::testing::ScriptedLoopbackServer;
using ai::testing::ScriptedReply;
using ai::testing::ScriptedServerOptions;

constexpr const char* kSyntheticSecret = "L1-V20-NO-SECRET";
constexpr std::size_t kMax = (std::numeric_limits<std::size_t>::max)();

int g_checks = 0;
int g_failures = 0;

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
    case TransportFailure::BodyIncomplete: return "BodyIncomplete";
    case TransportFailure::CallbackFailed: return "CallbackFailed";
    }
    return "?";
}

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

// Same scope as in HttpClientLoopbackPolicyTests: no proxy variable from outside may influence a run.
class ScopedProxyEnvironment {
public:
    ScopedProxyEnvironment()
    {
        for (const char* name : kNames) {
            saved_.push_back(read(name));
            _putenv_s(name, "");
        }
    }
    ~ScopedProxyEnvironment()
    {
        for (std::size_t i = 0; i < kNames.size(); ++i) _putenv_s(kNames[i], saved_[i] ? saved_[i]->c_str() : "");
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
    std::vector<std::optional<std::string>> saved_;
};

// ---- helpers ------------------------------------------------------------------------------------------------------

HttpRequest makeRequest(const std::string& url, std::optional<std::size_t> limit, bool allowRetry = true,
    ConnectPolicy policy = ConnectPolicy::LoopbackOnly)
{
    HttpRequest request;
    request.url = url;
    request.method = "GET";
    request.headers["Authorization"] = std::string("Bearer ") + kSyntheticSecret;
    request.connectTimeout = 5000ms;
    request.totalTimeout = 10000ms;
    request.connectPolicy = policy;
    request.maxResponseBytes = limit;
    request.allowRetry = allowRetry;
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

void checkServerStarted(const ScriptedLoopbackServer& server)
{
    CHECK(server.ready());   // a server that did not start is a precondition failure; the final health is audited below
}

struct FixtureAudit {
    int checks {0};
    int failures {0};
};

// The final judgement of a fixture AFTER it was stopped and joined (so the state is stable). An ordinary scenario must end
// without a worker failure and without having hit one of the fixture's own deadlines (that would mean the scenario did
// not run the way it was scripted). A peer that closed early (a product-side abort) is expected and not counted.
void auditStoppedServer(const ScriptedLoopbackServer& server, FixtureAudit& audit)
{
    audit.checks += 2;
    if (server.workerFailed()) {
        ++audit.failures;
        std::fprintf(stderr, "  FIXTURE AUDIT: worker failed: %s\n", server.failureText().c_str());
    }
    if (server.headDeadlineHits() + server.sendDeadlineHits() != 0) {
        ++audit.failures;
        std::fprintf(stderr, "  FIXTURE AUDIT: a fixture deadline was hit (head %d, send %d)\n",
            server.headDeadlineHits(), server.sendDeadlineHits());
    }
}

// Stops and joins in its destructor (so also when a test throws), then audits and adds the result to the run totals.
class AuditedServer : public ScriptedLoopbackServer {
public:
    using ScriptedLoopbackServer::ScriptedLoopbackServer;
    ~AuditedServer()
    {
        finish();
        FixtureAudit audit;
        auditStoppedServer(*this, audit);
        g_checks += audit.checks;
        g_failures += audit.failures;
    }
};

int exitCodeFor(int checkFailures, int exceptions)
{
    if (exceptions != 0) return 3;
    return checkFailures == 0 ? 0 : 1;
}

// Raw reply builders (the framing is spelled out by hand, never produced by the code under test).
std::string status200(const std::string& extraHeaders, const std::string& body, int status = 200)
{
    return "HTTP/1.1 " + std::to_string(status) + " Scripted\r\nContent-Length: " + std::to_string(body.size())
        + "\r\nConnection: close\r\n" + extraHeaders + "\r\n" + body;
}

std::string noLengthReply(const std::string& body)
{
    return "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" + body;
}

std::string chunkHex(std::size_t size)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%zx", size);
    return text;
}

std::string chunkedHead(const std::string& extraHeaders = {})
{
    return "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n" + extraHeaders + "\r\n";
}

std::string chunkedReply(const std::vector<std::string>& chunks, bool terminate)
{
    std::string reply = chunkedHead();
    for (const std::string& chunk : chunks) reply += chunkHex(chunk.size()) + "\r\n" + chunk + "\r\n";
    if (terminate) reply += "0\r\n\r\n";
    return reply;
}

// ---- pure: arithmetic ---------------------------------------------------------------------------------------------

void judgeTable()
{
    struct Row {
        std::size_t size, count;
        std::optional<std::size_t> limit;
        std::size_t current;
        detail::BodyChunkVerdict verdict;
        std::size_t chunk;   // checked only for Accept / LimitExceeded
    };
    using V = detail::BodyChunkVerdict;
    const std::vector<Row> rows = {
        {1, 0, std::nullopt, 0, V::Accept, 0},
        {1, 5, std::nullopt, 0, V::Accept, 5},
        {1, 5, 5, 0, V::Accept, 5},          // exactly the limit
        {1, 4, 5, 0, V::Accept, 4},          // N-1
        {1, 6, 5, 0, V::LimitExceeded, 6},   // N+1
        {1, 5, 5, 1, V::LimitExceeded, 5},   // 1 stored + 5 > 5
        {1, 4, 5, 1, V::Accept, 4},          // 1 stored + 4 == 5
        {1, 1, 0, 0, V::LimitExceeded, 1},   // limit 0 refuses the first byte
        {1, 0, 0, 0, V::Accept, 0},          // limit 0 and an empty portion
        {0, 100, 0, 0, V::Accept, 0},        // zero-size elements
        {100, 0, 0, 0, V::Accept, 0},
        {1, 1, 5, 10, V::LimitExceeded, 1},  // already over the limit (cannot happen, must still refuse)
        {1, 0, 5, 10, V::Accept, 0},
        {5, 1, 5, 0, V::Accept, 5},          // another factorisation of 5
        {kMax, 2, std::nullopt, 0, V::ArithmeticFailure, 12345},   // product overflow: chunk is left untouched
        {2, kMax / 2 + 1, std::nullopt, 0, V::ArithmeticFailure, 12345},
        {kMax / 2, 2, std::nullopt, 0, V::Accept, kMax - 1},
        {kMax, 1, std::nullopt, 0, V::Accept, kMax},
        {kMax, 1, std::nullopt, 1, V::ArithmeticFailure, kMax},   // the product is valid; the stored size would wrap
        {4, kMax / 4, std::nullopt, 3, V::Accept, kMax - 3},   // sum is exactly SIZE_MAX
        {4, kMax / 4, std::nullopt, 4, V::ArithmeticFailure, kMax - 3},
        {kMax, 1, 10, 0, V::LimitExceeded, kMax},
        {kMax, 1, 10, 5, V::LimitExceeded, kMax},
        {kMax, 2, 10, 0, V::ArithmeticFailure, 12345},   // the product itself overflows: no limit decision is possible
    };
    for (const Row& row : rows) {
        std::size_t chunk = 12345;
        const V verdict = detail::judgeBodyChunk(row.size, row.count, row.limit, row.current, chunk);
        if (verdict != row.verdict) std::fprintf(stderr, "  judge row failed: size=%zu count=%zu\n", row.size, row.count);
        CHECK(verdict == row.verdict);
        CHECK(chunk == row.chunk);
    }
}

// ---- pure: receiver ----------------------------------------------------------------------------------------------

void receiverBoundaries()
{
    // No limit: everything is accepted, in several portions.
    {
        detail::ResponseReceiver receiver(std::nullopt);
        CHECK_EQ(receiver.acceptBody("abc", 1, 3), static_cast<std::size_t>(3));
        CHECK_EQ(receiver.acceptBody("defg", 4, 1), static_cast<std::size_t>(4));
        CHECK_EQ(receiver.acceptBody("", 1, 0), static_cast<std::size_t>(0));
        CHECK(receiver.stop() == detail::ReceiveStop::None);
        CHECK(receiver.takeBody() == "abcdefg");
    }
    // Limit 0: an empty body (and empty portions) is fine, the first byte is refused and not added.
    {
        detail::ResponseReceiver receiver(0);
        CHECK_EQ(receiver.acceptBody("", 1, 0), static_cast<std::size_t>(0));
        CHECK(receiver.stop() == detail::ReceiveStop::None);
        CHECK(receiver.acceptBody("x", 1, 1) != 1);
        CHECK(receiver.stop() == detail::ReceiveStop::ResponseLimit);
        CHECK_EQ(receiver.bodySize(), static_cast<std::size_t>(0));
    }
    // N-1, N, N+1 as one portion with limit 4.
    {
        detail::ResponseReceiver below(4), exact(4), above(4);
        CHECK_EQ(below.acceptBody("abc", 1, 3), static_cast<std::size_t>(3));
        CHECK(below.stop() == detail::ReceiveStop::None);
        CHECK_EQ(exact.acceptBody("abcd", 1, 4), static_cast<std::size_t>(4));
        CHECK(exact.stop() == detail::ReceiveStop::None);
        CHECK_EQ(exact.bodySize(), static_cast<std::size_t>(4));
        CHECK(above.acceptBody("abcde", 1, 5) != 5);
        CHECK(above.stop() == detail::ReceiveStop::ResponseLimit);
        CHECK_EQ(above.bodySize(), static_cast<std::size_t>(0));   // nothing of the refused portion was added
    }
    // Several portions: the one that crosses the limit is refused whole, earlier ones stay until the error is built.
    {
        detail::ResponseReceiver receiver(5);
        CHECK_EQ(receiver.acceptBody("ab", 1, 2), static_cast<std::size_t>(2));
        CHECK_EQ(receiver.acceptBody("cd", 1, 2), static_cast<std::size_t>(2));
        CHECK(receiver.acceptBody("ef", 1, 2) != 2);          // 4 + 2 > 5
        CHECK(receiver.stop() == detail::ReceiveStop::ResponseLimit);
        CHECK_EQ(receiver.bodySize(), static_cast<std::size_t>(4));   // "ef" and not even its first byte
        CHECK(receiver.acceptBody("g", 1, 1) != 1);           // after the latch nothing is accepted, even if it would fit
        CHECK_EQ(receiver.bodySize(), static_cast<std::size_t>(4));
        CHECK(receiver.acceptBody("", 1, 0) != 0);            // an empty portion after the latch also aborts
    }
    // NUL and multibyte data count as bytes: "a\0b" is 3 bytes; "é€" in UTF-8 is 2 + 3 = 5 bytes.
    {
        const char nulData[] = {'a', '\0', 'b'};
        detail::ResponseReceiver receiver(3);
        CHECK_EQ(receiver.acceptBody(nulData, 1, 3), static_cast<std::size_t>(3));
        CHECK(receiver.takeBody() == std::string(nulData, 3));
        const char utf8[] = {'\xC3', '\xA9', '\xE2', '\x82', '\xAC'};
        detail::ResponseReceiver fits(5), tooSmall(4), otherShape(5);
        CHECK_EQ(fits.acceptBody(utf8, 1, 5), static_cast<std::size_t>(5));
        CHECK(fits.stop() == detail::ReceiveStop::None);
        CHECK(tooSmall.acceptBody(utf8, 1, 5) != 5);
        CHECK(tooSmall.stop() == detail::ReceiveStop::ResponseLimit);
        CHECK_EQ(otherShape.acceptBody(utf8, 5, 1), static_cast<std::size_t>(5));   // size*count in the other shape
    }
}

void receiverFirstCauseAndArithmetic()
{
    // Enormous counts: decided without ever touching the (null) data pointer.
    {
        detail::ResponseReceiver receiver(std::nullopt);
        CHECK(receiver.acceptBody(nullptr, kMax, 2) != 0);
        CHECK(receiver.stop() == detail::ReceiveStop::CallbackFailure);
        CHECK(receiver.stage() == detail::ReceiveStage::BodyArithmetic);
    }
    {
        detail::ResponseReceiver receiver(10);
        CHECK(receiver.acceptBody(nullptr, kMax, 1) != kMax);   // over the limit, null data never read
        CHECK(receiver.stop() == detail::ReceiveStop::ResponseLimit);
        CHECK(receiver.stage() == detail::ReceiveStage::None);
    }
    {
        detail::ResponseReceiver receiver(std::nullopt);
        CHECK(receiver.acceptBody(nullptr, 1, 1) != 1);         // a real portion with null data is a callback failure
        CHECK(receiver.stop() == detail::ReceiveStop::CallbackFailure);
        CHECK(receiver.stage() == detail::ReceiveStage::BodyCapture);
    }
    // The first cause is never overwritten.
    {
        detail::ResponseReceiver receiver(4);
        CHECK_EQ(receiver.acceptBody("abcd", 1, 4), static_cast<std::size_t>(4));
        CHECK(receiver.acceptBody("e", 1, 1) != 1);
        CHECK(receiver.stop() == detail::ReceiveStop::ResponseLimit);
        CHECK(receiver.acceptBody(nullptr, kMax, 2) != 0);        // would be an arithmetic failure
        CHECK(receiver.stop() == detail::ReceiveStop::ResponseLimit);
        CHECK(receiver.stage() == detail::ReceiveStage::None);
    }
    {
        detail::ResponseReceiver receiver(4);
        CHECK(receiver.acceptBody(nullptr, kMax, 2) != 0);
        CHECK(receiver.stop() == detail::ReceiveStop::CallbackFailure);
        CHECK(receiver.acceptBody("abcdef", 1, 6) != 6);          // would be a limit failure
        CHECK(receiver.stop() == detail::ReceiveStop::CallbackFailure);
        CHECK(receiver.stage() == detail::ReceiveStage::BodyArithmetic);
    }
    // An exception while capturing never escapes and latches a fixed stage (no text is kept).
    {
        detail::ScopedReceiveCaptureFailure injected(detail::ReceiveStage::BodyCapture, kSyntheticSecret);
        detail::ResponseReceiver receiver(std::nullopt);
        std::size_t result = 7;
        bool threw = false;
        try { result = receiver.acceptBody("abc", 1, 3); } catch (...) { threw = true; }
        CHECK(!threw);
        CHECK(result != 3);
        CHECK(receiver.stop() == detail::ReceiveStop::CallbackFailure);
        CHECK(receiver.stage() == detail::ReceiveStage::BodyCapture);
        CHECK_EQ(receiver.bodySize(), static_cast<std::size_t>(0));
    }
}

void receiverHeaders()
{
    detail::ResponseReceiver receiver(0);   // limit 0: headers must not be limited by the body limit
    const std::string status = "HTTP/1.1 200 OK\r\n";
    CHECK_EQ(receiver.acceptHeader(status.data(), 1, status.size()), status.size());
    const std::string typeLine = "Content-Type:  text/plain \r\n";
    CHECK_EQ(receiver.acceptHeader(typeLine.data(), 1, typeLine.size()), typeLine.size());
    const std::string blank = "\r\n";
    CHECK_EQ(receiver.acceptHeader(blank.data(), 1, blank.size()), blank.size());
    const std::string noColon = "garbage line\r\n";
    CHECK_EQ(receiver.acceptHeader(noColon.data(), 1, noColon.size()), noColon.size());
    const std::string big = "X-Big: " + std::string(5000, 'h') + "\r\n";
    CHECK_EQ(receiver.acceptHeader(big.data(), 1, big.size()), big.size());
    CHECK(receiver.stop() == detail::ReceiveStop::None);
    const auto headers = receiver.takeHeaders();
    CHECK_EQ(headers.size(), static_cast<std::size_t>(2));
    CHECK(headers.at("Content-Type") == "text/plain");
    CHECK_EQ(headers.at("X-Big").size(), static_cast<std::size_t>(5000));

    // Overflowing header size and an injected capture failure both become a latched CallbackFailure.
    {
        detail::ResponseReceiver overflow(std::nullopt);
        CHECK(overflow.acceptHeader(nullptr, kMax, 2) != 0);
        CHECK(overflow.stop() == detail::ReceiveStop::CallbackFailure);
        CHECK(overflow.stage() == detail::ReceiveStage::HeaderCapture);
    }
    {
        detail::ScopedReceiveCaptureFailure injected(detail::ReceiveStage::HeaderCapture, kSyntheticSecret);
        detail::ResponseReceiver failing(std::nullopt);
        const std::string line = "X-A: b\r\n";
        bool threw = false;
        std::size_t result = 0;
        try { result = failing.acceptHeader(line.data(), 1, line.size()); } catch (...) { threw = true; }
        CHECK(!threw);
        CHECK(result != line.size());
        CHECK(failing.stop() == detail::ReceiveStop::CallbackFailure);
        CHECK(failing.stage() == detail::ReceiveStage::HeaderCapture);
    }
}

void classifyAndRetryPure()
{
    CHECK(detail::classifyCurlCode(CURLE_PARTIAL_FILE) == TransportFailure::BodyIncomplete);
    CHECK(detail::classifyCurlCode(CURLE_WRITE_ERROR) == TransportFailure::Other);   // never "too large" by code alone
    CHECK(detail::classifyCurlCode(CURLE_RECV_ERROR) == TransportFailure::Other);
    CHECK(detail::classifyCurlCode(CURLE_OPERATION_TIMEDOUT) == TransportFailure::TimedOut);
    CHECK(detail::classifyCurlCode(CURLE_ABORTED_BY_CALLBACK) == TransportFailure::Cancelled);

    const auto scripted = [](TransportFailure failure, int status) {
        HttpResponse response {status, {}, {}, "failed"};
        response.transportFailure = failure;
        return response;
    };
    // Terminal causes are not retryable whatever the status says; the rest keep their old meaning.
    CHECK(!ai::http::isRetryableResponse(scripted(TransportFailure::ResponseTooLarge, 500)));
    CHECK(!ai::http::isRetryableResponse(scripted(TransportFailure::ResponseTooLarge, 0)));
    CHECK(!ai::http::isRetryableResponse(scripted(TransportFailure::CallbackFailed, 429)));
    CHECK(!ai::http::isRetryableResponse(scripted(TransportFailure::CallbackFailed, 0)));
    CHECK(ai::http::isRetryableResponse(scripted(TransportFailure::BodyIncomplete, 200)));
    CHECK(ai::http::isRetryableResponse(scripted(TransportFailure::Other, 0)));   // generic write error: old policy

    const auto attemptsFor = [&](TransportFailure failure, int status, bool allowRetry,
                                 const ai::http::RetryVeto& veto = {}) {
        int sends = 0;
        std::vector<std::chrono::milliseconds> sleeps;
        HttpRequest request;
        request.allowRetry = allowRetry;
        const HttpResponse response = ai::http::sendWithRetry(
            request, [&] { ++sends; return scripted(failure, status); },
            [&](std::chrono::milliseconds delay) { sleeps.push_back(delay); }, 3, 10ms, veto);
        CHECK_EQ(response.transportAttempts, sends);
        CHECK_EQ(sleeps.size(), static_cast<std::size_t>(sends - 1));
        return sends;
    };
    CHECK_EQ(attemptsFor(TransportFailure::ResponseTooLarge, 500, true), 1);
    CHECK_EQ(attemptsFor(TransportFailure::ResponseTooLarge, 200, true), 1);
    CHECK_EQ(attemptsFor(TransportFailure::CallbackFailed, 503, true), 1);
    CHECK_EQ(attemptsFor(TransportFailure::BodyIncomplete, 200, true), 3);
    CHECK_EQ(attemptsFor(TransportFailure::BodyIncomplete, 200, false), 1);
    CHECK_EQ(attemptsFor(TransportFailure::Other, 0, true), 3);
    CHECK_EQ(attemptsFor(TransportFailure::BodyIncomplete, 200, true, [](const HttpResponse&) { return true; }), 1);
}

// ---- real transport: limit boundaries ----------------------------------------------------------------------------

void expectCompleted(const HttpResponse& response, const std::string& expectedBody)
{
    CHECK_EQ(response.statusCode, 200);
    CHECK(response.body == expectedBody);
    CHECK(response.errorMessage.empty());
    CHECK_FAILURE(response, TransportFailure::None);
    CHECK(response.nativeCurlCode == std::optional<int> {0});
    CHECK(response.isSuccess());
}

void expectTooLarge(const HttpResponse& response, std::size_t limit)
{
    CHECK_FAILURE(response, TransportFailure::ResponseTooLarge);
    CHECK(response.nativeCurlCode == std::optional<int> {CURLE_WRITE_ERROR});   // the code libcurl really returned
    CHECK(response.body.empty());
    CHECK(!response.errorMessage.empty());
    CHECK(response.errorMessage.find(std::to_string(limit)) != std::string::npos);
    CHECK(response.errorMessage.find("PPPP") == std::string::npos);   // payload never in the error text
    CHECK(response.hasTransportError());
    CHECK(!response.isSuccess());
}

void boundariesContentLength()
{
    const std::string body(1000, 'a');
    {
        AuditedServer server({{status200("X-Test: kept\r\n", body)}});
        checkServerStarted(server);
        const Snapshot before;
        const HttpResponse response = sendLogical(makeRequest(server.url(), 1000));
        expectCompleted(response, body);
        CHECK(response.headers.count("X-Test") == 1 && response.headers.at("X-Test") == "kept");
        CHECK_EQ(response.transportAttempts, 1);
        CHECK_EQ(before.closedSince(), before.openedSince());
    }
    {
        AuditedServer server({{status200("", body)}});
        checkServerStarted(server);
        expectCompleted(sendLogical(makeRequest(server.url(), 1001)), body);
    }
    {
        AuditedServer server({{status200("", body)}});
        checkServerStarted(server);
        const HttpResponse response = sendLogical(makeRequest(server.url(), 999));   // one byte over
        expectTooLarge(response, 999);
    }
    // Empty body and limit 0; one byte and limit 0.
    {
        AuditedServer server({{status200("", "")}});
        checkServerStarted(server);
        expectCompleted(sendLogical(makeRequest(server.url(), 0)), "");
    }
    {
        AuditedServer server({{status200("", "x")}});
        checkServerStarted(server);
        expectTooLarge(sendLogical(makeRequest(server.url(), 0)), 0);
    }
}

void boundariesChunkedAndUnframed()
{
    const std::string first(600, 'a'), second(400, 'b');
    const std::string joined = first + second;
    {
        AuditedServer server({{chunkedReply({first, second}, true)}});
        checkServerStarted(server);
        expectCompleted(sendLogical(makeRequest(server.url(), 1000)), joined);   // framing bytes are not counted
    }
    {
        AuditedServer server({{chunkedReply({first, second}, true)}});
        checkServerStarted(server);
        expectTooLarge(sendLogical(makeRequest(server.url(), 999)), 999);
    }
    // No Content-Length and no chunking: the body ends when the server closes the connection.
    {
        AuditedServer server({{noLengthReply(joined)}});
        checkServerStarted(server);
        expectCompleted(sendLogical(makeRequest(server.url(), 1000)), joined);
    }
    {
        AuditedServer server({{noLengthReply(joined)}});
        checkServerStarted(server);
        expectTooLarge(sendLogical(makeRequest(server.url(), 999)), 999);
    }
}

void headersAreNotLimitedAndUnboundedKeepsBigBodies()
{
    // A header much longer than the body limit with an empty body: the limit applies to the body only.
    {
        const std::string bigHeader = "X-Big: " + std::string(4000, 'h') + "\r\n";
        AuditedServer server({{status200(bigHeader, "")}});
        checkServerStarted(server);
        const HttpResponse response = sendLogical(makeRequest(server.url(), 16));
        expectCompleted(response, "");
        CHECK_EQ(response.headers.at("X-Big").size(), static_cast<std::size_t>(4000));
    }
    // The default (no limit) still receives a body larger than 1 MiB, byte for byte.
    {
        const std::string large(1310720, 'z');   // 1.25 MiB
        AuditedServer server({{status200("", large)}});
        checkServerStarted(server);
        const HttpResponse response = sendLogical(makeRequest(server.url(), std::nullopt));
        CHECK_EQ(response.statusCode, 200);
        CHECK_EQ(response.body.size(), large.size());
        CHECK(response.body == large);
        CHECK(response.errorMessage.empty());
    }
    // A complete 4xx within the limit is still a completed transport with its body.
    {
        AuditedServer server({{status200("", "nope", 404)}});
        checkServerStarted(server);
        const HttpResponse response = sendLogical(makeRequest(server.url(), 100));
        CHECK_EQ(response.statusCode, 404);
        CHECK(response.body == "nope");
        CHECK(response.errorMessage.empty());
        CHECK_FAILURE(response, TransportFailure::None);
        CHECK(!response.isSuccess());   // not 2xx
        CHECK_EQ(response.transportAttempts, 1);
    }
}

void tooLargeDetailsAndNoRetry()
{
    const std::string body(100, 'P');
    for (const int status : {200, 500}) {
        AuditedServer server({{status200("X-Test: kept\r\n", body, status)}});
        checkServerStarted(server);
        const Snapshot before;
        // Default allowRetry=true: a 500 would normally be retried, an over-limit body never is.
        const HttpResponse response = sendLogical(makeRequest(server.url(), 50, true));
        expectTooLarge(response, 50);
        CHECK_EQ(response.statusCode, status);                  // what libcurl actually received is reported
        CHECK(response.headers.count("X-Test") == 1);
        CHECK_EQ(response.transportAttempts, 1);
        CHECK_EQ(server.requests(), 1);
        CHECK_EQ(before.performsSince(), 1);
        CHECK_EQ(before.closedSince(), before.openedSince());   // the aborted connection's socket was closed
        CHECK(response.errorMessage.find(kSyntheticSecret) == std::string::npos);
    }
}

// ---- real transport: broken framing, timeouts, cancellation -------------------------------------------------------

void declaredLengthLargerThanSent()
{
    const std::string head = "HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\nX-Test: kept\r\n\r\n";
    const std::string prefix = "{\"data\":[]}";   // a complete, valid JSON document that is simply shorter than declared
    {
        AuditedServer server({{head + prefix}});
        checkServerStarted(server);
        const HttpResponse response = sendLogical(makeRequest(server.url(), 1000, false));
        std::printf("  observed native=%d failure=%s (Content-Length 100, 11 bytes sent, bounded)\n",
            response.nativeCurlCode.value_or(-1), failureName(response.transportFailure));
        CHECK(!response.isSuccess());
        CHECK(response.hasTransportError());
        CHECK(response.body.empty());                 // a valid-looking prefix is still not published
        CHECK_EQ(response.statusCode, 200);
        CHECK(response.headers.count("X-Test") == 1);
        CHECK(response.nativeCurlCode.has_value() && *response.nativeCurlCode != 0);
        CHECK(response.transportFailure != TransportFailure::ResponseTooLarge);   // our cap was not exhausted
        CHECK(response.transportFailure != TransportFailure::None);
        if (response.nativeCurlCode == std::optional<int> {CURLE_PARTIAL_FILE})
            CHECK_FAILURE(response, TransportFailure::BodyIncomplete);
        CHECK_EQ(response.transportAttempts, 1);
    }
    // The unbounded mode keeps its historical failure projection: status 0, no headers, no body.
    {
        AuditedServer server({{head + prefix}});
        checkServerStarted(server);
        const HttpResponse response = sendLogical(makeRequest(server.url(), std::nullopt, false));
        CHECK(response.hasTransportError());
        CHECK_EQ(response.statusCode, 0);
        CHECK(response.headers.empty());
        CHECK(response.body.empty());
        CHECK(response.transportFailure != TransportFailure::None);
        CHECK(response.transportFailure != TransportFailure::ResponseTooLarge);
    }
}

void chunkedStreamCutOff()
{
    // One complete chunk, then the connection closes without the final "0" chunk.
    AuditedServer server({{chunkedReply({std::string("hello")}, false)}});
    checkServerStarted(server);
    const HttpResponse response = sendLogical(makeRequest(server.url(), 1000, false));
    std::printf("  observed native=%d failure=%s (chunked, final chunk never sent)\n",
        response.nativeCurlCode.value_or(-1), failureName(response.transportFailure));
    CHECK(!response.isSuccess());
    CHECK(response.hasTransportError());
    CHECK(response.body.empty());
    CHECK_EQ(response.statusCode, 200);
    CHECK(response.nativeCurlCode.has_value() && *response.nativeCurlCode != 0);
    CHECK(response.transportFailure != TransportFailure::ResponseTooLarge);
    CHECK(response.transportFailure != TransportFailure::None);
    if (response.nativeCurlCode == std::optional<int> {CURLE_PARTIAL_FILE})
        CHECK_FAILURE(response, TransportFailure::BodyIncomplete);
}

void timeoutAndCancellationKeepTheirCauses()
{
    const std::string head = "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\nConnection: close\r\nX-Test: kept\r\n\r\n";
    // The server sends the head and 10 body bytes, then holds the connection open without finishing.
    {
        AuditedServer server({{head + std::string(10, 'a'), 0, 5000, false}});
        checkServerStarted(server);
        HttpRequest request = makeRequest(server.url(), 1000, false);
        request.totalTimeout = 700ms;
        const HttpResponse response = sendLogical(request);
        CHECK_FAILURE(response, TransportFailure::TimedOut);
        CHECK(response.nativeCurlCode == std::optional<int> {CURLE_OPERATION_TIMEDOUT});
        CHECK(response.body.empty());
        CHECK_EQ(response.statusCode, 200);
        CHECK(!response.isSuccess());
    }
    {
        AuditedServer server({{head + std::string(10, 'a'), 0, 5000, true}});
        checkServerStarted(server);
        HttpRequest request = makeRequest(server.url(), 1000, false);
        request.cancellationRequested = [&server] { return server.partialSent(); };   // set by the fixture's stage
        const HttpResponse response = sendLogical(request);
        CHECK_FAILURE(response, TransportFailure::Cancelled);
        CHECK(response.nativeCurlCode == std::optional<int> {CURLE_ABORTED_BY_CALLBACK});
        CHECK(response.body.empty());
        CHECK(!response.isSuccess());
    }
}

// ---- real transport: callback failures, setup refusal, per-attempt state ------------------------------------------

void captureFailureIsContained()
{
    for (const detail::ReceiveStage stage : {detail::ReceiveStage::BodyCapture, detail::ReceiveStage::HeaderCapture}) {
        AuditedServer server({{status200("X-Test: kept\r\n", "hello")}});
        checkServerStarted(server);
        detail::ScopedReceiveCaptureFailure injected(stage, kSyntheticSecret);
        const Snapshot before;
        bool threw = false;
        HttpResponse response;
        try {
            response = sendLogical(makeRequest(server.url(), 100, true));   // default allowRetry: still no retry
        } catch (...) {
            threw = true;
        }
        CHECK(!threw);
        CHECK_FAILURE(response, TransportFailure::CallbackFailed);
        CHECK(response.nativeCurlCode.has_value() && *response.nativeCurlCode != 0);   // the code libcurl returned
        if (stage == detail::ReceiveStage::BodyCapture)
            CHECK(response.nativeCurlCode == std::optional<int> {CURLE_WRITE_ERROR});
        CHECK(response.body.empty());
        CHECK(!response.errorMessage.empty());
        CHECK(response.errorMessage.find(kSyntheticSecret) == std::string::npos);   // exception text never published
        CHECK(!response.isSuccess());
        CHECK_EQ(response.transportAttempts, 1);
        CHECK_EQ(before.performsSince(), 1);
        CHECK_EQ(before.closedSince(), before.openedSince());
        CHECK(server.requests() <= 1);
    }
}

void receiveSetupFailureRefusesBeforePerform()
{
    AuditedServer server({{status200("", "hello")}});
    checkServerStarted(server);
    const detail::ReceiveSetupStep steps[] = {
        detail::ReceiveSetupStep::BodyFunction, detail::ReceiveSetupStep::BodyData,
        detail::ReceiveSetupStep::HeaderFunction, detail::ReceiveSetupStep::HeaderData,
    };
    static_assert(sizeof(steps) / sizeof(steps[0]) == static_cast<std::size_t>(detail::kReceiveSetupStepCount));
    for (const detail::ReceiveSetupStep step : steps) {
        for (const std::optional<std::size_t> limit : {std::optional<std::size_t> {10}, std::optional<std::size_t> {}}) {
            detail::ScopedReceiveSetupFailure failure(step);
            const Snapshot before;
            const HttpResponse response = sendLogical(makeRequest(server.url(), limit, true));
            if (response.transportFailure != TransportFailure::RefusedByPolicy)
                std::fprintf(stderr, "  step: %s\n", detail::receiveSetupStepName(step));
            CHECK_FAILURE(response, TransportFailure::RefusedByPolicy);
            CHECK(!response.nativeCurlCode.has_value());
            CHECK_EQ(response.transportAttempts, 1);
            CHECK_EQ(before.performsSince(), 0);
            CHECK_EQ(before.openedSince(), 0);
            CHECK(response.body.empty());
            CHECK(response.errorMessage.find(detail::receiveSetupStepName(step)) != std::string::npos);
        }
    }
    CHECK_EQ(server.accepts(), 0);   // no fallback to an uncontrolled receive: the server never saw a connection
    CHECK_EQ(server.requests(), 0);
    // Control: without the injection the same server answers.
    expectCompleted(sendLogical(makeRequest(server.url(), 10)), "hello");
}

void perAttemptStateIsReset()
{
    const std::string firstHead =
        "HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\nX-First: 1\r\n\r\n";
    const std::string second(80, 'b');
    // Attempt 1 delivers 60 body bytes of the declared 100 and closes; attempt 2 delivers 80 complete bytes. Each is
    // below the cap of 100 on its own, together (140) they are above it: shared state would trip the limit.
    AuditedServer server({{firstHead + std::string(60, 'a')}, {status200("X-Second: 2\r\n", second)}});
    checkServerStarted(server);
    const HttpResponse response = sendLogical(makeRequest(server.url(), 100, true));   // default retry: 1 s real backoff
    expectCompleted(response, second);
    CHECK_EQ(response.transportAttempts, 2);
    CHECK_EQ(server.requests(), 2);
    CHECK(response.headers.count("X-Second") == 1);
    CHECK(response.headers.count("X-First") == 0);   // headers of the first attempt did not leak into the result
}

// ---- the fixture's own bounds (R1/R2 of the review) ---------------------------------------------------------------------

SOCKET rawConnect(unsigned short port, int receiveBuffer)
{
    const SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    if (receiveBuffer > 0) {
        ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&receiveBuffer), sizeof(receiveBuffer));
    }
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (::connect(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

class RawClient {
public:
    RawClient(unsigned short port, int receiveBuffer) : socket_(rawConnect(port, receiveBuffer)) {}
    ~RawClient() { if (socket_ != INVALID_SOCKET) ::closesocket(socket_); }
    RawClient(const RawClient&) = delete;
    RawClient& operator=(const RawClient&) = delete;
    [[nodiscard]] bool connected() const noexcept { return socket_ != INVALID_SOCKET; }
    bool sendText(const std::string& text) const
    {
        return ::send(socket_, text.data(), static_cast<int>(text.size()), 0) == static_cast<int>(text.size());
    }

private:
    SOCKET socket_;
};

bool pollUntil(const std::function<bool()>& condition, int maxMs)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return condition();
}

long long elapsedSince(std::chrono::steady_clock::time_point started)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
}

constexpr long long kStopBoundMs = 3000;   // a generous bound: the fixture notices a stop within one 50 ms slice

void fixtureSendDeadlineWithNonReadingClient()
{
    // A connected client that never reads, and a reply far larger than the socket buffers.
    constexpr std::size_t kReplySize = 32u * 1024 * 1024;
    ScriptedServerOptions options;
    options.sendBudgetMs = 600;
    ScriptedLoopbackServer server(
        {{"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" + std::string(kReplySize, 'x')}}, options);
    CHECK(server.ready());
    RawClient client(server.port(), 4096);
    CHECK(client.connected());
    CHECK(client.sendText("GET /v1/models HTTP/1.1\r\nHost: x\r\n\r\n"));

    // Synchronise on the stage actually reached, not on an assumption about buffer sizes.
    CHECK(pollUntil([&] { return server.sendDeadlineHits() >= 1; }, 5000));
    CHECK(server.sendStalls() > 0);                       // the send really found the buffer full
    CHECK(server.bytesSent() > 0);
    CHECK(server.bytesSent() < static_cast<long long>(kReplySize));
    CHECK_EQ(server.requests(), 1);
    CHECK_EQ(server.sendDeadlineHits(), 1);
    const auto started = std::chrono::steady_clock::now();
    server.finish();
    CHECK(elapsedSince(started) < kStopBoundMs);
    CHECK(!server.workerFailed());                        // reaching our own deadline is not a worker failure
}

void fixtureStopInterruptsABlockedSend()
{
    // The same stalled send, but with a budget far longer than the test: only the stop flag can end it.
    constexpr std::size_t kReplySize = 32u * 1024 * 1024;
    ScriptedServerOptions options;
    options.sendBudgetMs = 60000;
    ScriptedLoopbackServer server(
        {{"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" + std::string(kReplySize, 'x')}}, options);
    CHECK(server.ready());
    RawClient client(server.port(), 4096);
    CHECK(client.connected());
    CHECK(client.sendText("GET /v1/models HTTP/1.1\r\nHost: x\r\n\r\n"));
    CHECK(pollUntil([&] { return server.sendStalls() > 0; }, 5000));   // stage reached: the worker is blocked in send
    const auto started = std::chrono::steady_clock::now();
    server.finish();
    CHECK(elapsedSince(started) < kStopBoundMs);
    CHECK(server.shutdownInterrupts() >= 1);
    CHECK_EQ(server.sendDeadlineHits(), 0);               // it was the stop, not the deadline
    CHECK(!server.workerFailed());
}

void fixtureHeadDeadlineIsTotalNotPerByte()
{
    // One byte every 100 ms keeps every individual recv "alive"; only a TOTAL deadline can end the read.
    ScriptedServerOptions options;
    options.headReadBudgetMs = 500;
    ScriptedLoopbackServer server({{"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"}}, options);
    CHECK(server.ready());
    RawClient client(server.port(), 0);
    CHECK(client.connected());
    CHECK(client.sendText("GET /v1/models HTTP/1.1\r\nX-Slow: "));
    const auto started = std::chrono::steady_clock::now();
    int iterations = 0;
    while (iterations < 60 && server.headDeadlineHits() == 0) {
        if (!client.sendText("a")) break;
        std::this_thread::sleep_for(100ms);
        ++iterations;
    }
    CHECK(pollUntil([&] { return server.headDeadlineHits() >= 1; }, 2000));
    CHECK_EQ(server.headDeadlineHits(), 1);
    CHECK(iterations < 60);                               // the loop ended because the server gave up, not by running out
    CHECK(elapsedSince(started) < kStopBoundMs);          // 60 trickled bytes would have taken 6 s
    CHECK(server.headBytesReceived() > 0);
    CHECK_EQ(server.requests(), 0);                       // no complete head: no reply consumed
    server.finish();
    CHECK(!server.workerFailed());
}

void fixtureStopInterruptsAnIncompleteHead()
{
    ScriptedServerOptions options;
    options.headReadBudgetMs = 60000;
    ScriptedLoopbackServer server({{"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"}}, options);
    CHECK(server.ready());
    RawClient client(server.port(), 0);
    CHECK(client.connected());
    CHECK(client.sendText("GET /v1/models HTTP/1.1\r\nHo"));          // the head never completes
    CHECK(pollUntil([&] { return server.headBytesReceived() > 0; }, 5000));   // stage reached: waiting for the rest
    const auto started = std::chrono::steady_clock::now();
    server.finish();
    CHECK(elapsedSince(started) < kStopBoundMs);
    CHECK(server.shutdownInterrupts() >= 1);
    CHECK_EQ(server.headDeadlineHits(), 0);
    CHECK_EQ(server.requests(), 0);
    CHECK(!server.workerFailed());
}

void fixtureLateWorkerFailureIsSeenAfterJoin()
{
    // The worker sends a COMPLETE reply, then fails. The client sees a perfect response; only the post-join judgement
    // can notice the failure (a check before the request cannot).
    ScriptedServerOptions options;
    options.injectWorkerExceptionAfterReply = true;
    ScriptedLoopbackServer server({{status200("", "x")}}, options);
    CHECK(server.ready());
    CHECK(!server.workerFailed());                        // what the old start-of-test check saw
    const HttpResponse response = sendLogical(makeRequest(server.url(), 100));
    expectCompleted(response, "x");
    server.finish();
    CHECK(server.workerFailed());                         // visible and stable after the join
    CHECK(server.failureText().find("injected worker exception after reply") != std::string::npos);
    server.finish();                                      // idempotent
    CHECK(server.workerFailed());

    // The judgement mechanism itself: it records a failure and that failure produces a non-zero exit code.
    FixtureAudit audit;
    auditStoppedServer(server, audit);
    CHECK(audit.failures >= 1);
    CHECK_EQ(exitCodeFor(audit.failures, 0), 1);
    CHECK_EQ(exitCodeFor(0, 0), 0);
    CHECK_EQ(exitCodeFor(0, 1), 3);
    // The wiring of the real scope: an AuditedServer whose worker failed adds exactly one failure to the run totals.
    // That failure is expected, so it is taken out of the totals again - but ONLY that observation: nothing inside the
    // scope may run a CHECK (it would be erased with it), so the scope only records plain values, and every assertion
    // (ready, the response, the audit delta) runs AFTER the counter was restored, where its failure stays registered.
    {
        const int failuresBefore = g_failures;
        bool started = false;
        HttpResponse controlResponse;
        {
            AuditedServer audited({{status200("", "x")}}, options);
            started = audited.ready();
            if (started) controlResponse = sendLogical(makeRequest(audited.url(), 100));
        }   // destructor: stop, join, audit (the only thing that can change g_failures inside this scope)
        const int auditDelta = g_failures - failuresBefore;
        g_failures = failuresBefore;   // removes only the isolated, expected audit observation
        CHECK(started);
        expectCompleted(controlResponse, "x");
        CHECK_EQ(auditDelta, 1);       // 0 here means the destructor stopped transferring the audit result
    }

    FixtureAudit clean;
    ScriptedLoopbackServer healthy({{status200("", "ok")}});
    CHECK(healthy.ready());
    healthy.finish();
    auditStoppedServer(healthy, clean);
    CHECK_EQ(clean.failures, 0);
}

void fixtureThreadStartFailureClosesTheListener()
{
    ScriptedServerOptions options;
    options.simulateThreadStartFailure = true;
    ScriptedLoopbackServer server({{status200("", "x")}}, options);
    CHECK(!server.ready());
    CHECK(server.workerFailed());
    CHECK(server.failureText().find("could not be started") != std::string::npos);
    CHECK(server.port() != 0);
    // The listener was closed at once: the very port it held can be taken exclusively by someone else.
    const SOCKET probe = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(probe != INVALID_SOCKET);
    if (probe != INVALID_SOCKET) {
        const BOOL exclusive = TRUE;
        ::setsockopt(probe, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_port = htons(server.port());
        inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        CHECK(::bind(probe, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        ::closesocket(probe);
    }
    server.finish();   // safe without a worker
}

struct TestCase {
    const char* name;
    std::function<void()> run;
};

} // namespace

int main()
{
    ai::testing::ScriptedWinsockSession winsock;
    if (!winsock.ok()) {
        std::fprintf(stderr, "fixtures: WSAStartup failed\n");
        return 5;
    }
    ScopedProxyEnvironment cleanEnvironment;

    const std::vector<TestCase> tests = {
        {"pure: judgeBodyChunk table (boundaries, SIZE_MAX)", judgeTable},
        {"pure: receiver N-1/N/N+1, portions, NUL, multibyte", receiverBoundaries},
        {"pure: receiver first cause, arithmetic, capture exception", receiverFirstCauseAndArithmetic},
        {"pure: receiver headers (not limited, failures contained)", receiverHeaders},
        {"pure: classification and retry decisions", classifyAndRetryPure},
        {"real: Content-Length bodies at N-1/N/N+1, empty, limit 0", boundariesContentLength},
        {"real: chunked and unframed bodies at the boundary", boundariesChunkedAndUnframed},
        {"real: headers not limited; unbounded >1 MiB; complete 404", headersAreNotLimitedAndUnboundedKeepsBigBodies},
        {"real: too-large details, status kept, never retried (200 and 500)", tooLargeDetailsAndNoRetry},
        {"real: declared length larger than sent (bounded and unbounded)", declaredLengthLargerThanSent},
        {"real: chunked stream cut off", chunkedStreamCutOff},
        {"real: timeout and cancellation keep their causes", timeoutAndCancellationKeepTheirCauses},
        {"real: capture exception contained (body and header)", captureFailureIsContained},
        {"real: receive setup failure refuses before perform", receiveSetupFailureRefusesBeforePerform},
        {"real: per-attempt receive state reset across a retry", perAttemptStateIsReset},
        {"fixture: send has a total deadline (non-reading client)", fixtureSendDeadlineWithNonReadingClient},
        {"fixture: stop interrupts a blocked send", fixtureStopInterruptsABlockedSend},
        {"fixture: head read has a total deadline (trickling client)", fixtureHeadDeadlineIsTotalNotPerByte},
        {"fixture: stop interrupts an incomplete head", fixtureStopInterruptsAnIncompleteHead},
        {"fixture: a late worker failure is seen after join", fixtureLateWorkerFailureIsSeenAfterJoin},
        {"fixture: thread start failure closes the listener", fixtureThreadStartFailureClosesTheListener},
    };

    int exceptions = 0;
    for (const TestCase& test : tests) {
        const int failuresBefore = g_failures;
        const int checksBefore = g_checks;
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
        std::printf("[%s] %s (%d checks, %lld ms)\n", g_failures != failuresBefore ? "FAIL" : "PASS", test.name,
            g_checks - checksBefore, static_cast<long long>(ms));
        std::fflush(stdout);
    }

    std::printf("HttpClientResponseLimit_tests: %d checks, %d failed, %d exceptions\n", g_checks, g_failures, exceptions);
    return exitCodeFor(g_failures, exceptions);
}

#else // !_WIN32

#error "HttpClientResponseLimit_tests is registered for Windows only"

#endif
