// L1-4b: the discovery adapter composed with the PRODUCT HttpClient (libcurl) and the real catalog service, against this
// test's OWN loopback listeners on 127.0.0.1 / 127.0.0.2. No Ollama, no port 11434, no external DNS/TLS/API; the only
// credential-shaped value is a synthetic string sent to our own fixtures. The repository and the credential store are
// fakes (no SQLite, no OS keychain).
//
// Windows only (Winsock fixtures); the CMake target is registered on Windows only. Every wait is bounded: each request has
// the adapter's own 3 s connect / 10 s total timeouts, the fixture's reads, sends and holds are bounded, finish() stops and
// joins the worker before any worker flag is read, and a failed fixture fails the run. Expected values are written by hand.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped a scenario, 5 a fixture could not start.

#ifdef _WIN32

#include "ModelDiscoveryLoopbackServer.hpp"
#include "ModelDiscoveryTestSupport.hpp"

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"
#include "ai/backend/RealModelDiscovery.hpp"
#include "ai/http/HttpClient.hpp"
#include "http/detail/CurlConnectPolicy.hpp"

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

using namespace ai::application;
using namespace ai::testing;
namespace http = ai::http;
namespace detail = ai::http::detail;
using namespace std::chrono_literals;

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

constexpr const char* kKey = "L1-4B-LOOPBACK-SYNTHETIC-KEY";
const std::string kListBody = R"json({"object":"list","data":[{"id":"alpha","owned_by":"vendor"},{"id":"beta"}]})json";

std::string httpReply(int status, const std::string& reason, const std::string& body, const std::string& extraHeaders = "")
{
    return "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nContent-Type: application/json\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n" + extraHeaders + "\r\n" + body;
}

std::string requestLine(const std::string& head)
{
    return head.substr(0, head.find("\r\n"));
}

// The value of a header (case-insensitive name) in a captured head, nullopt when absent.
std::optional<std::string> headerOf(const std::string& head, std::string name)
{
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::size_t at = head.find("\r\n");
    while (at != std::string::npos) {
        const std::size_t start = at + 2;
        const std::size_t end = head.find("\r\n", start);
        if (end == std::string::npos || end == start) break;
        const std::string line = head.substr(start, end - start);
        const std::size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string lineName = line.substr(0, colon);
            for (char& c : lineName) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lineName == name) {
                std::size_t valueStart = colon + 1;
                while (valueStart < line.size() && line[valueStart] == ' ') ++valueStart;
                return line.substr(valueStart);
            }
        }
        at = end;
    }
    return std::nullopt;
}

// Windows environment names are case-insensitive. The scope clears every proxy variable libcurl may read, optionally sets
// http_proxy, and restores everything on exit.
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
        _putenv_s(name, value ? value->c_str() : "");
    }
    std::vector<std::optional<std::string>> saved_;
};

struct LoopRig {
    FakeProviderRepository providers;
    FakeModelRepository models;
    ProviderCatalogService catalog {providers, models};
    FakeCredentialStore store;
    http::HttpClient client;
    ai::backend::RealModelDiscovery discovery {catalog, store, client};

    LoopRig(std::string baseUrl, std::optional<std::string> reference = std::nullopt)
    {
        providers.rows["p1"] = makeProviderRow("p1", "openai_compatible", std::move(baseUrl), std::move(reference));
    }

    ai::common::Result<ModelDiscoveryReport> discover(std::stop_token stop = {})
    {
        const auto snapshot = captureProviderConfig(catalog, "p1");
        check(snapshot.success(), "the fixture snapshot can be captured");
        if (!snapshot.success()) return ai::common::Result<ModelDiscoveryReport>::failure(*snapshot.error());
        return discovery.discover(ModelDiscoveryRequest {snapshot.value(), stop});
    }
};

// The audit of a fixture. It JOINS the worker first (finish() is idempotent) and only then reads anything, so a failure that
// happened late - after the HTTP exchange itself had completed - is seen. It checks that the fixture started in non-blocking
// mode and that its recorded faults are exactly the EXPECTED ones (none, except in a control that provokes one on purpose and
// subtracts exactly that kind). Any other fault, an exhausted head/send deadline included, fails the run.
std::string describe(const FaultCounts& faults)
{
    return "head-deadline=" + std::to_string(faults.headDeadline) + " send-deadline=" + std::to_string(faults.sendDeadline) +
           " socket=" + std::to_string(faults.socketError) + " exception=" + std::to_string(faults.workerException) +
           " start=" + std::to_string(faults.startFailure);
}

bool fixtureOk(CaptureServer& server, const std::string& what, FaultCounts expected = {})
{
    server.finish();
    const bool started = server.ready();
    check(started, what + ": the fixture started");
    check(server.listenerNonBlocking(), what + ": the listener was non-blocking before the worker started");
    const FaultCounts actual = server.faults();
    const bool faultsAsExpected = actual == expected;
    check(faultsAsExpected, what + ": the fixture faults are exactly the expected ones; expected {" + describe(expected) + "}, got {" +
                                describe(actual) + "} (" + server.failureText() + ")");
    check(server.workerFailed() == (expected.total() != 0), what + ": workerFailed() agrees with the fault record");
    return started && faultsAsExpected;
}

// A listener that must never be contacted. The same fixture, so it has the same joinable life cycle and the same audit.
std::unique_ptr<CaptureServer> makeTrap(const std::string& address)
{
    return std::make_unique<CaptureServer>(std::vector<CaptureReply> {{httpReply(200, "OK", "TRAP-BODY"), 0}}, address);
}

// After the join (fixtureOk joins): the fixture is healthy AND it saw nothing at all.
void expectTrapUntouched(CaptureServer& trap, const std::string& what)
{
    fixtureOk(trap, what + " trap");
    check(trap.accepts() == 0 && trap.requests() == 0 && trap.bytesReceived() == 0 && !trap.sawAuthorization(),
          what + ": the trap saw no connection, no byte and no Authorization");
}

// ---- scenarios -------------------------------------------------------------------------------------------------------

void successAnonymous()
{
    CaptureServer server({{httpReply(200, "OK", kListBody), 0}});
    if (!server.ready()) { check(false, "anonymous: the fixture started"); return; }
    LoopRig rig(server.base());
    const auto result = rig.discover();
    server.finish();
    fixtureOk(server, "anonymous");

    check(result.success(), "anonymous: a report");
    check(server.requests() == 1 && server.accepts() == 1, "anonymous: exactly one request on one connection");
    const std::vector<std::string> heads = server.heads();
    if (heads.size() == 1) {
        check(requestLine(heads[0]) == "GET /v1/models HTTP/1.1", "anonymous: the request line, got " + requestLine(heads[0]));
        check(!headerOf(heads[0], "Authorization").has_value(), "anonymous: no Authorization header at all");
        check(!headerOf(heads[0], "Content-Length").has_value(), "anonymous: no body is announced");
    }
    if (result.success()) {
        const ModelDiscoveryReport& report = result.value();
        check(report.reachability == Reachability::Reachable && report.verdict == ProtocolVerdict::ModelListOk, "anonymous: reachable, model-list-ok");
        check(report.httpStatus == 200 && report.requestsSubmitted == 1 && report.transportAttempts == 1, "anonymous: counters");
        check(report.connectAttempts == 1 && report.blockedConnectAttempts == 0, "anonymous: one socket, none refused");
        check(report.nativeCurlCode == std::optional<int>(0), "anonymous: libcurl result 0");
        check(report.bodyBytes == std::optional<std::size_t>(kListBody.size()), "anonymous: the payload size");
        check(report.list.listPublished && report.list.models.size() == 2 && report.list.models[0].apiModelId == "alpha" &&
                  report.list.models[1].apiModelId == "beta" && report.list.completeness.kind == CompletenessKind::Complete,
              "anonymous: the published Complete list");
        check(report.checkedUrl == std::optional<std::string>(server.url()), "anonymous: checkedUrl");
        check(modelPresenceInReport(report, "alpha") == ModelPresence::Listed && modelPresenceInReport(report, "zeta") == ModelPresence::NotListed,
              "anonymous: presence");
    }
}

void successWithKey()
{
    CaptureServer server({{httpReply(200, "OK", kListBody), 0}});
    if (!server.ready()) { check(false, "key: the fixture started"); return; }
    LoopRig rig(server.base(), std::string("ref-1"));
    rig.store.secrets["ref-1"] = kKey;
    const auto result = rig.discover();
    server.finish();
    fixtureOk(server, "key");

    const std::vector<std::string> heads = server.heads();
    check(server.requests() == 1 && heads.size() == 1, "key: one request");
    if (heads.size() == 1) {
        check(requestLine(heads[0]) == "GET /v1/models HTTP/1.1", "key: the request line");
        check(headerOf(heads[0], "Authorization") == std::optional<std::string>(std::string("Bearer ") + kKey), "key: the synthetic Bearer header");
    }
    check(result.success() && result.value().verdict == ProtocolVerdict::ModelListOk, "key: model-list-ok");
    if (result.success()) {
        const ModelDiscoveryReport& report = result.value();
        const std::string shown = report.providerId + report.safeMessage + report.checkedUrl.value_or("") + report.redirectOrigin.value_or("");
        check(shown.find(kKey) == std::string::npos && shown.find("ref-1") == std::string::npos, "key: neither the key nor the reference is in the report");
    }
}

void notFoundNoFallback()
{
    CaptureServer server({{httpReply(404, "Not Found", R"json({"error":"no such route"})json"), 0}});
    if (!server.ready()) { check(false, "404: the fixture started"); return; }
    LoopRig rig(server.base());
    const auto result = rig.discover();
    server.finish();
    fixtureOk(server, "404");
    check(server.requests() == 1 && server.accepts() == 1, "404: one request only, no second path, no retry");
    const std::vector<std::string> heads = server.heads();
    check(heads.size() == 1 && requestLine(heads[0]) == "GET /v1/models HTTP/1.1", "404: the only request is the models path");
    check(result.success() && result.value().reachability == Reachability::Reachable && result.value().verdict == ProtocolVerdict::RouteNotFound &&
              result.value().httpStatus == 404 && !result.value().list.listPublished,
          "404: route-not-found, no list");
    check(result.success() && result.value().requestsSubmitted == 1 && result.value().transportAttempts == 1, "404: counters");
}

void serverErrorNoRetry()
{
    CaptureServer server({{httpReply(500, "Internal Server Error", R"json({"error":"boom"})json"), 0}});
    if (!server.ready()) { check(false, "500: the fixture started"); return; }
    LoopRig rig(server.base());
    const auto result = rig.discover();
    server.finish();
    fixtureOk(server, "500");
    check(server.requests() == 1 && server.accepts() == 1, "500: a 5xx is not retried");
    check(result.success() && result.value().verdict == ProtocolVerdict::ServerError && result.value().httpStatus == 500 &&
              result.value().transportAttempts == 1 && !result.value().list.listPublished,
          "500: server-error after one attempt");
}

void redirectNotFollowed()
{
    const auto trap = makeTrap("127.0.0.1");
    if (!trap->ready()) { check(false, "redirect: the trap started"); return; }
    const std::string location = "http://127.0.0.1:" + std::to_string(trap->port()) + "/steal/path?token=SENTINEL-QUERY";
    CaptureServer origin({{httpReply(302, "Found", "moved", "Location: " + location + "\r\n"), 0}});
    if (!origin.ready()) { check(false, "redirect: the origin started"); return; }
    LoopRig rig(origin.base(), std::string("ref-1"));
    rig.store.secrets["ref-1"] = kKey;
    const auto result = rig.discover();
    fixtureOk(origin, "redirect origin");
    expectTrapUntouched(*trap, "redirect");
    check(origin.requests() == 1, "redirect: the origin was asked once");
    check(result.success() && result.value().reachability == Reachability::RedirectNotFollowed && result.value().httpStatus == 302 &&
              !result.value().list.listPublished,
          "redirect: redirect-not-followed, no list");
    if (result.success()) {
        // A Location with a query is not clean: nothing is shown at all.
        check(!result.value().redirectOrigin.has_value(), "redirect: a Location with a query shows no origin");
        const std::string shown = result.value().safeMessage + result.value().redirectOrigin.value_or("");
        check(shown.find("SENTINEL-QUERY") == std::string::npos && shown.find("steal") == std::string::npos, "redirect: no part of the raw Location is shown");
    }
}

void redirectWithCleanLocation()
{
    const auto trap = makeTrap("127.0.0.1");
    if (!trap->ready()) { check(false, "clean redirect: the trap started"); return; }
    const std::string target = "http://127.0.0.1:" + std::to_string(trap->port());
    CaptureServer origin({{httpReply(307, "Temporary Redirect", "", "Location: " + target + "/other\r\n"), 0}});
    if (!origin.ready()) { check(false, "clean redirect: the origin started"); return; }
    LoopRig rig(origin.base());
    const auto result = rig.discover();
    fixtureOk(origin, "clean redirect origin");
    expectTrapUntouched(*trap, "clean redirect");
    check(result.success() && result.value().reachability == Reachability::RedirectNotFollowed && result.value().redirectOrigin == std::optional<std::string>(target),
          "clean redirect: only the origin of the target, never its path");
}

void oversizeBody()
{
    // A valid JSON document of 1 MiB + 64 bytes: a valid prefix and a valid whole, refused only because of its size.
    std::string body = kListBody;
    body.append(1048576 + 64 - body.size(), ' ');
    CaptureServer server({{httpReply(200, "OK", body), 0}});
    if (!server.ready()) { check(false, "oversize: the fixture started"); return; }
    LoopRig rig(server.base());
    const auto result = rig.discover();
    server.finish();
    fixtureOk(server, "oversize");
    check(server.requests() == 1, "oversize: one request");
    check(result.success(), "oversize: a report");
    if (result.success()) {
        const ModelDiscoveryReport& report = result.value();
        check(report.reachability == Reachability::ResponseTooLarge, std::string("oversize: response-too-large, got ") + reachabilityToken(report.reachability));
        check(!report.list.listPublished && report.list.models.empty(), "oversize: no list from a valid JSON prefix");
        check(!report.bodyBytes.has_value(), "oversize: no payload size (the partial body is erased)");
        check(report.httpStatus == 200, "oversize: the received status is kept");
        check(report.transportAttempts == 1 && report.requestsSubmitted == 1, "oversize: one attempt");
        check(modelPresenceInReport(report, "alpha") == ModelPresence::Unknown, "oversize: presence Unknown");
    }
}

void truncatedBody()
{
    // Content-Length promises 5000 bytes; a valid JSON prefix follows, then the connection closes.
    const std::string prefix = R"json({"object":"list","data":[{"id":"alpha"}])json";
    const std::string reply = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 5000\r\nConnection: close\r\n\r\n" + prefix;
    CaptureServer server({{reply, 0}});
    if (!server.ready()) { check(false, "truncated: the fixture started"); return; }
    LoopRig rig(server.base());
    const auto result = rig.discover();
    server.finish();
    fixtureOk(server, "truncated");
    check(server.requests() == 1, "truncated: one request (no retry of a cut body)");
    check(result.success(), "truncated: a report");
    if (result.success()) {
        const ModelDiscoveryReport& report = result.value();
        check(report.verdict == ProtocolVerdict::BodyIncomplete && report.reachability == Reachability::Reachable,
              std::string("truncated: body-incomplete, got ") + reachabilityToken(report.reachability) + "/" + protocolVerdictToken(report.verdict));
        check(!report.list.listPublished && report.list.models.empty(), "truncated: no list from a valid JSON prefix");
        check(!report.bodyBytes.has_value(), "truncated: no payload size");
        check(report.httpStatus == 200, "truncated: the received status is kept");
        check(report.transportAttempts == 1 && report.requestsSubmitted == 1, "truncated: one attempt");
        check(modelPresenceInReport(report, "alpha") == ModelPresence::Unknown, "truncated: presence Unknown");
    }
}

void localhostThroughTheResolveSeam()
{
    // localhost resolved (through the existing private seam) to a forbidden address: the trap sees nothing at all.
    {
        const auto trap = makeTrap("127.0.0.2");
        if (!trap->ready()) { check(false, "localhost trap: the trap started"); return; }
        LoopRig rig("http://localhost:" + std::to_string(trap->port()) + "/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = kKey;
        detail::ScopedResolveOverride resolve("localhost", trap->port(), "127.0.0.2");
        const auto result = rig.discover();
        expectTrapUntouched(*trap, "localhost trap");
        check(result.success(), "localhost trap: a report");
        if (result.success()) {
            const ModelDiscoveryReport& report = result.value();
            check(report.reachability == Reachability::RefusedByPolicy, std::string("localhost trap: refused-by-policy, got ") + reachabilityToken(report.reachability));
            check(report.connectAttempts == 0 && report.blockedConnectAttempts >= 1, "localhost trap: no socket, the address was refused");
            check(report.requestsSubmitted == 1 && report.transportAttempts == 1 && report.httpStatus == 0, "localhost trap: one attempt, no status");
            check(report.checkedUrl == std::optional<std::string>("http://localhost:" + std::to_string(trap->port()) + "/v1/models"), "localhost trap: checkedUrl");
            const std::string shown = report.safeMessage + report.checkedUrl.value_or("");
            check(shown.find(kKey) == std::string::npos, "localhost trap: no key in the report");
        }
    }
    // The control: localhost resolved to 127.0.0.1 reaches the real server through the same path.
    {
        CaptureServer server({{httpReply(200, "OK", kListBody), 0}});
        if (!server.ready()) { check(false, "localhost control: the fixture started"); return; }
        LoopRig rig("http://localhost:" + std::to_string(server.port()) + "/v1");
        detail::ScopedResolveOverride resolve("localhost", server.port(), "127.0.0.1");
        const auto result = rig.discover();
        fixtureOk(server, "localhost control");
        check(result.success() && result.value().verdict == ProtocolVerdict::ModelListOk && server.requests() == 1,
              "localhost control: the same path works for an allowed address");
        const std::vector<std::string> heads = server.heads();
        check(heads.size() == 1 && headerOf(heads[0], "Host") == std::optional<std::string>("localhost:" + std::to_string(server.port())),
              "localhost control: the Host header keeps the name");
    }
}

void environmentProxyIsIgnored()
{
    const auto trap = makeTrap("127.0.0.1");
    if (!trap->ready()) { check(false, "proxy: the trap started"); return; }
    CaptureServer origin({{httpReply(200, "OK", kListBody), 0}});
    if (!origin.ready()) { check(false, "proxy: the origin started"); return; }
    ScopedProxyEnvironment env("http://127.0.0.1:" + std::to_string(trap->port()));
    LoopRig rig(origin.base());
    const auto result = rig.discover();
    fixtureOk(origin, "proxy origin");
    expectTrapUntouched(*trap, "proxy");
    check(origin.requests() == 1, "proxy: the origin was reached directly");
    check(result.success() && result.value().verdict == ProtocolVerdict::ModelListOk, "proxy: model-list-ok");
}

void connectionRefused()
{
    ClosedLoopbackPort closed;
    if (!closed.ready()) { check(false, "refused: the closed port was reserved"); return; }
    LoopRig rig("http://127.0.0.1:" + std::to_string(closed.port()) + "/v1");
    const auto result = rig.discover();
    check(result.success(), "refused: a report");
    if (result.success()) {
        const ModelDiscoveryReport& report = result.value();
        check(report.reachability == Reachability::ConnectFailed, std::string("refused: connect-failed, got ") + reachabilityToken(report.reachability));
        check(report.httpStatus == 0 && !report.list.listPublished && report.requestsSubmitted == 1 && report.transportAttempts == 1,
              "refused: no status, no list, one attempt");
        check(!report.bodyBytes.has_value(), "refused: no payload size");
    }
}

void cancellationInTransport()
{
    // The server accepts and reads the head but never answers (held open, bounded). A helper thread asks the adapter to
    // stop as soon as the head arrived; the transport must abort well before its own 10 s timeout.
    CaptureServer server({{"", 6000}});
    if (!server.ready()) { check(false, "cancel: the fixture started"); return; }
    LoopRig rig(server.base());
    std::stop_source source;
    bool headArrived = false;
    std::thread canceller([&] {
        headArrived = server.waitForRequests(1, 5000ms);
        source.request_stop();
    });
    const auto begin = std::chrono::steady_clock::now();
    const auto result = rig.discover(source.get_token());
    const auto took = std::chrono::steady_clock::now() - begin;
    canceller.join();
    server.finish();
    fixtureOk(server, "cancel");
    check(headArrived, "cancel: the request reached the server");
    check(took < 8s, "cancel: the abort came long before the 10 s timeout");
    check(result.success(), "cancel: a report");
    if (result.success()) {
        check(result.value().reachability == Reachability::Cancelled, std::string("cancel: cancelled, got ") + reachabilityToken(result.value().reachability));
        check(result.value().requestsSubmitted == 1 && !result.value().list.listPublished, "cancel: one submitted request, no list");
    }
}

void notJsonAnswer()
{
    CaptureServer server({{httpReply(200, "OK", "<html>proxy login page</html>"), 0}});
    if (!server.ready()) { check(false, "not json: the fixture started"); return; }
    LoopRig rig(server.base());
    const auto result = rig.discover();
    server.finish();
    fixtureOk(server, "not json");
    check(result.success() && result.value().reachability == Reachability::Reachable && result.value().verdict == ProtocolVerdict::NotJson &&
              !result.value().list.listPublished && result.value().httpStatus == 200,
          "not json: reachable, not-json, no list");
}

// ---- fixture self-checks (R2 of the follow-up, design section 53) -------------------------------------------------------
// A tiny raw client of our own, used by the self-checks below: it sends bytes that it chooses (for instance a request head
// that never ends) and waits, bounded, for the SERVER to close the connection. It is never used for the product requests.
class RawClient {
public:
    explicit RawClient(unsigned short port)
    {
        socket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (socket_ == INVALID_SOCKET) return;
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        if (::connect(socket_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
            ::closesocket(socket_);
            socket_ = INVALID_SOCKET;
        }
    }
    ~RawClient() { close(); }
    RawClient(const RawClient&) = delete;
    RawClient& operator=(const RawClient&) = delete;

    [[nodiscard]] bool connected() const noexcept { return socket_ != INVALID_SOCKET; }
    bool sendText(const std::string& text)
    {
        return socket_ != INVALID_SOCKET && ::send(socket_, text.data(), static_cast<int>(text.size()), 0) == static_cast<int>(text.size());
    }
    void close() noexcept
    {
        if (socket_ != INVALID_SOCKET) {
            ::closesocket(socket_);
            socket_ = INVALID_SOCKET;
        }
    }
    // Waits at most `limit` for the peer to close (or reset) the connection; the time it took is stored in `took`.
    [[nodiscard]] bool waitPeerClosed(std::chrono::milliseconds limit, std::chrono::milliseconds& took)
    {
        const auto begin = std::chrono::steady_clock::now();
        for (;;) {
            took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin);
            if (took >= limit || socket_ == INVALID_SOCKET) return false;
            fd_set set;
            FD_ZERO(&set);
            FD_SET(socket_, &set);
            timeval slice {0, 50 * 1000};
            const int ready = ::select(0, &set, nullptr, nullptr, &slice);
            if (ready == SOCKET_ERROR) return true;   // a reset
            if (ready == 0) continue;
            char scratch[256];
            const int count = ::recv(socket_, scratch, sizeof(scratch), 0);
            if (count <= 0) {
                took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin);
                return true;
            }
        }
    }

private:
    SOCKET socket_ {INVALID_SOCKET};
};

// Self-checks of the fixture's own audit (R2 of the follow-up). Each control provokes ONE thing with a client of our own and
// then audits after the join: the faults it provokes are subtracted from the expectation, nothing else is, and every check
// of the control stays in place.
bool connectedAndSent(RawClient& client, const std::string& text, const std::string& what)
{
    check(client.connected(), what + ": the raw client connected");
    const bool sent = client.sendText(text);
    check(sent, what + ": the raw client sent its bytes");
    return client.connected() && sent;
}

const std::string kPartialHead = "GET /v1/models HTTP/1.1\r\nHost: 127.0.0.1\r\n";   // never ends: no blank line
const std::string kFullHead = "GET /v1/models HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";

void headDeadlineIsAFixtureFault()
{
    // The head budget is short for this control only (the default is 4 s). The server must give up by itself.
    CaptureServer server({{httpReply(200, "OK", kListBody), 0}}, "127.0.0.1", CaptureOptions {250, 8000, false});
    if (!server.ready()) { check(false, "head deadline: the fixture started"); return; }
    RawClient client(server.port());
    if (!connectedAndSent(client, kPartialHead, "head deadline")) return;
    std::chrono::milliseconds took {0};
    const bool closedByServer = client.waitPeerClosed(5000ms, took);
    check(closedByServer, "head deadline: the server closed the connection by itself, after " + std::to_string(took.count()) + " ms");
    check(took >= 200ms && took < 4000ms, "head deadline: it happened at the short budget, not at the default one (" + std::to_string(took.count()) + " ms)");
    fixtureOk(server, "head deadline", FaultCounts {.headDeadline = 1});
    check(server.workerFailed(), "head deadline: the exhausted deadline is a fixture failure");
    check(server.failureText().find("head") != std::string::npos && server.failureText().find("GET") == std::string::npos,
          "head deadline: a safe reason that names the stage and carries no request bytes: " + server.failureText());
    check(server.requests() == 0 && server.clientGone() == 0 && server.stopInterrupts() == 0,
          "head deadline: no request, and it is told apart from a client close and from a stop");
}

void sendDeadlineIsAFixtureFault()
{
    // A reply far larger than any socket buffer, a client that never reads, and a short send budget: the send must really
    // reach a stall (the buffer is full) and then give up at its own deadline.
    const std::string huge = httpReply(200, "OK", std::string(48u * 1024u * 1024u, 'x'));
    CaptureServer server({{huge, 0}}, "127.0.0.1", CaptureOptions {4000, 300, false});
    if (!server.ready()) { check(false, "send deadline: the fixture started"); return; }
    RawClient client(server.port());
    if (!connectedAndSent(client, kFullHead, "send deadline")) return;
    const bool reached = CaptureServer::waitUntil([&] { return server.faults().sendDeadline >= 1; }, 6000ms);
    check(reached, "send deadline: the send deadline was reached (bounded wait)");
    client.close();
    fixtureOk(server, "send deadline", FaultCounts {.sendDeadline = 1});
    check(server.sendStalls() >= 1, "send deadline: the send really stalled on a full buffer (" + std::to_string(server.sendStalls()) + " stalls)");
    check(server.requests() == 1 && server.workerFailed(), "send deadline: the head was complete, the reply was not, and it is a fixture failure");
    check(server.failureText().find("sent") != std::string::npos, "send deadline: a safe reason that names the stage: " + server.failureText());
    check(server.stopInterrupts() == 0, "send deadline: told apart from a stop");
}

void stopIsNotAFault()
{
    CaptureServer server({{httpReply(200, "OK", kListBody), 0}});
    if (!server.ready()) { check(false, "stop: the fixture started"); return; }
    RawClient client(server.port());
    if (!connectedAndSent(client, kPartialHead, "stop")) return;
    check(CaptureServer::waitUntil([&] { return server.accepts() >= 1; }, 3000ms), "stop: the worker accepted the connection");
    fixtureOk(server, "stop", FaultCounts {});   // finish() stops a worker that is still waiting for the head
    check(server.stopInterrupts() >= 1, "stop: the interrupted wait is recorded as a stop");
    check(!server.workerFailed() && server.clientGone() == 0, "stop: a normal stop is not a fault and not a client close");
}

void clientCloseIsNotAFault()
{
    CaptureServer server({{httpReply(200, "OK", kListBody), 0}});
    if (!server.ready()) { check(false, "client close: the fixture started"); return; }
    RawClient client(server.port());
    if (!connectedAndSent(client, kPartialHead, "client close")) return;
    check(CaptureServer::waitUntil([&] { return server.accepts() >= 1; }, 3000ms), "client close: the worker accepted the connection");
    client.close();
    check(CaptureServer::waitUntil([&] { return server.clientGone() >= 1; }, 3000ms), "client close: the worker noticed the close");
    fixtureOk(server, "client close", FaultCounts {});
    check(server.clientGone() == 1 && server.stopInterrupts() == 0 && !server.workerFailed(), "client close: counted as a client close, not a fault, not a stop");
}

void holdOpenIsNotAFault()
{
    CaptureServer server({{httpReply(200, "OK", kListBody), 300}});
    if (!server.ready()) { check(false, "hold open: the fixture started"); return; }
    RawClient client(server.port());
    if (!connectedAndSent(client, kFullHead, "hold open")) return;
    std::chrono::milliseconds took {0};
    check(client.waitPeerClosed(4000ms, took), "hold open: the held connection was closed by the server when the hold time ended");
    fixtureOk(server, "hold open", FaultCounts {});
    check(server.requests() == 1 && !server.workerFailed(), "hold open: a scripted hold is part of the scenario, not a fault");
}

void lateFaultAfterACompleteExchangeIsAudited()
{
    // The exchange itself is complete and correct; the worker fails AFTER it. Only an audit after the join can see that.
    CaptureServer server({{httpReply(200, "OK", kListBody), 0}}, "127.0.0.1", CaptureOptions {4000, 8000, true});
    if (!server.ready()) { check(false, "late fault: the fixture started"); return; }
    LoopRig rig(server.base());
    const auto result = rig.discover();
    check(result.success() && result.value().verdict == ProtocolVerdict::ModelListOk, "late fault: the HTTP exchange itself was complete and correct");
    fixtureOk(server, "late fault", FaultCounts {.workerException = 1});
    check(server.workerFailed(), "late fault: the audit after the join sees the failure of the worker");
    check(server.failureText().find("injected") == std::string::npos, "late fault: the reason is a fixed phrase, not the exception text: " + server.failureText());
}

void listenerNeverBlocksAccept()
{
    CaptureServer server({{httpReply(200, "OK", kListBody), 0}});
    if (!server.ready()) { check(false, "accept: the fixture started"); return; }
    check(server.listenerNonBlocking(), "accept: the listener is in non-blocking mode");
    check(server.waitForRequests(1, 200ms) == false, "accept: nobody connects, the worker just keeps looping");
    const auto begin = std::chrono::steady_clock::now();
    fixtureOk(server, "accept");
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin);
    check(took < 1000ms, "accept: an idle worker is stopped and joined within about one slice (" + std::to_string(took.count()) + " ms)");
    check(server.accepts() == 0, "accept: nothing was accepted");
}

} // namespace

int main()
{
    WinsockSession winsock;
    if (!winsock.ok()) {
        std::cerr << "Winsock could not start\n";
        return 5;
    }
    try {
        successAnonymous();
        successWithKey();
        notFoundNoFallback();
        serverErrorNoRetry();
        redirectNotFollowed();
        redirectWithCleanLocation();
        oversizeBody();
        truncatedBody();
        localhostThroughTheResolveSeam();
        environmentProxyIsIgnored();
        connectionRefused();
        cancellationInTransport();
        notJsonAnswer();
        headDeadlineIsAFixtureFault();
        sendDeadlineIsAFixtureFault();
        stopIsNotAFault();
        clientCloseIsNotAFault();
        holdOpenIsNotAFault();
        lateFaultAfterACompleteExchangeIsAudited();
        listenerNeverBlocksAccept();
    } catch (const std::exception& error) {
        std::cerr << "An exception escaped a scenario: " << error.what() << '\n';
        return 3;
    } catch (...) {
        std::cerr << "An unknown exception escaped a scenario\n";
        return 3;
    }
    std::cout << "[model-discovery-loopback] checks=" << checks << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}

#else

int main()
{
    return 0;
}

#endif // _WIN32
