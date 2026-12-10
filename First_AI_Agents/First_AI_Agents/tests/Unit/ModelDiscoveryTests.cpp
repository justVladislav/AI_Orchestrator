// L1-4b: the model-list discovery adapter with fakes. Rule C (snapshot capture), rule A (admission), the single request
// and the pure classification of a transport result into the typed report (design sections 3.4 and 3.5).
//
// No network: the repository, the credential store and IHttpClient are independent fakes (ModelDiscoveryTestSupport.hpp);
// every secret is synthetic. Every expected value is written out by hand (no production helper computes an expectation; the
// bodies are literals or tiny writers). Single thread: the fakes' hooks run INSIDE the adapter's calls, which is what makes
// "the configuration changes at exactly this point" deterministic - this is not a multi-thread test.
// Same harness as the other Application/Backend unit targets: its own check() with a failure counter and a real non-zero
// exit code (assert() is not used). The checks never abort, so one run reports every failure.
//
// Exit codes: 0 all passed, 1 a check failed.

#include "ModelDiscoveryTestSupport.hpp"

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/providers/OpenAiModelListParser.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"
#include "ai/backend/RealModelDiscovery.hpp"
#include "detail/ModelDiscoveryResponse.hpp"

#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

using namespace ai::application;
using namespace ai::testing;
namespace http = ai::http;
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

constexpr const char* kSecret = "L1-4B-SYNTHETIC-SECRET-Q9";
constexpr const char* kProvider = "p1";

const std::string kListBody = R"json({"object":"list","data":[{"id":"alpha","owned_by":"vendor"},{"id":"beta"}]})json";

http::HttpResponse okReply(std::string body)
{
    http::HttpResponse reply;
    reply.statusCode = 200;
    reply.body = std::move(body);
    reply.transportAttempts = 1;
    reply.connectAttempts = 1;
    reply.nativeCurlCode = 0;
    return reply;
}

// Every string a report can show, in one text (for "this sentinel is nowhere" checks).
std::string dump(const ModelDiscoveryReport& report)
{
    std::string text = report.providerId + "|" + reachabilityToken(report.reachability) + "|" +
                       protocolVerdictToken(report.verdict) + "|" + report.safeMessage + "|" +
                       completenessKindToken(report.list.completeness.kind) + "|" +
                       completenessReasonToken(report.list.completeness.reason) + "|" +
                       modelListParseStatusToken(report.list.status);
    if (report.transportCause) text += std::string("|") + transportCauseToken(*report.transportCause);
    if (report.checkedUrl) text += "|" + *report.checkedUrl;
    if (report.redirectOrigin) text += "|" + *report.redirectOrigin;
    for (const DiscoveredModel& model : report.list.models) {
        text += "|" + model.apiModelId;
        if (model.ownedBy) text += "|" + *model.ownedBy;
    }
    return text;
}

// ---- the rig -------------------------------------------------------------------------------------------------------

struct Rig {
    FakeProviderRepository providers;
    FakeModelRepository models;
    ProviderCatalogService catalog {providers, models};
    FakeCredentialStore store;
    FakeHttpClient http;
    FakeClock clock;
    ai::backend::RealModelDiscovery discovery {catalog, store, http, clock.function()};

    Rig(std::string kind = "local", std::string baseUrl = "http://127.0.0.1:18080/v1",
        std::optional<std::string> reference = std::nullopt)
    {
        providers.rows[kProvider] = makeProviderRow(kProvider, std::move(kind), std::move(baseUrl), std::move(reference));
        http.reply = okReply(kListBody);
    }

    ProviderConfigSnapshot snapshot()
    {
        const auto captured = captureProviderConfig(catalog, kProvider);
        check(captured.success(), "the fixture snapshot can be captured");
        return captured.success() ? captured.value() : ProviderConfigSnapshot {};
    }

    ai::common::Result<ModelDiscoveryReport> discover(const ProviderConfigSnapshot& config, std::stop_token stop = {})
    {
        return discovery.discover(ModelDiscoveryRequest {config, stop});
    }
};

void expectError(const ai::common::Result<ModelDiscoveryReport>& result, const std::string& code, const std::string& what)
{
    check(!result.success(), what + ": it is an error");
    if (result.success()) return;
    check(result.error() && result.error()->code == code,
          what + ": code expected " + code + ", got " + (result.error() ? result.error()->code : "none"));
}

void expectNothingHappened(const Rig& rig, const std::string& what)
{
    check(rig.http.requests.empty(), what + ": no request was sent");
}

// ---- rule C ----------------------------------------------------------------------------------------------------------

void testCapture()
{
    Rig rig("openai_compatible", "  HTTP://LOCALHOST:80/V1/  ", std::string("ref-1"));
    rig.store.secrets["ref-1"] = kSecret;
    const auto captured = captureProviderConfig(rig.catalog, kProvider);
    check(captured.success(), "capture: a stable idle pair gives a snapshot");
    if (captured.success()) {
        const ProviderConfigSnapshot& snapshot = captured.value();
        check(snapshot.providerId == "p1", "capture: the id");
        check(snapshot.kind == "openai_compatible", "capture: the kind");
        check(snapshot.baseUrlBytes == "  HTTP://LOCALHOST:80/V1/  ", "capture: the exact stored address bytes, not rewritten");
        check(snapshot.credentialReference == std::optional<std::string>("ref-1"), "capture: the reference");
        check(snapshot.epoch == rig.catalog.configGate().read(kProvider).epoch, "capture: the epoch of the gate");
    }
    check(rig.store.loadCalls == 0, "capture: no secret was read");
    check(rig.http.requests.empty(), "capture: nothing was sent");

    // The epoch moves with every mutation scope (two steps each: open and close).
    const std::uint64_t before = rig.catalog.configGate().read(kProvider).epoch;
    check(rig.catalog.setProviderEnabled(kProvider, false).success(), "capture: a real catalog mutation");
    const auto after = captureProviderConfig(rig.catalog, kProvider);
    check(after.success() && after.value().epoch == before + 2, "capture: the epoch after one mutation is +2");

    // Busy: nothing is read at all.
    {
        Rig busy;
        std::optional<MutationScope> scope;
        scope.emplace(busy.catalog.configGate(), kProvider);
        const int findsBefore = busy.providers.findCalls;
        const auto result = captureProviderConfig(busy.catalog, kProvider);
        check(!result.success() && result.error()->code == "provider.config_busy", "capture: a busy gate is provider.config_busy");
        check(busy.providers.findCalls == findsBefore, "capture: a busy gate reads nothing");
    }
    // A mutation between the two gate reads of the capture (opened and closed inside the repository read).
    {
        Rig moving;
        moving.providers.onFind = [&] { MutationScope scope(moving.catalog.configGate(), kProvider); };
        const auto result = captureProviderConfig(moving.catalog, kProvider);
        check(!result.success() && result.error()->code == "provider.config_changed",
              "capture: a mutation between the reads is provider.config_changed");
    }
    // A mutation that is still OPEN at the second read.
    {
        Rig open;
        std::optional<MutationScope> scope;
        open.providers.onFind = [&] { scope.emplace(open.catalog.configGate(), kProvider); };
        const auto result = captureProviderConfig(open.catalog, kProvider);
        check(!result.success() && result.error()->code == "provider.config_changed",
              "capture: a mutation opened during the read is provider.config_changed");
    }
    // Not found, and a repository error that is not disguised.
    {
        Rig missing;
        missing.providers.rows.clear();
        const auto result = captureProviderConfig(missing.catalog, kProvider);
        check(!result.success() && result.error()->code == "provider.not_found", "capture: a missing provider is provider.not_found");
        Rig broken;
        broken.providers.failFind = fakeError("storage.read_failed", "disk on fire");
        const auto repoFailure = captureProviderConfig(broken.catalog, kProvider);
        check(!repoFailure.success() && repoFailure.error()->code == "storage.read_failed",
              "capture: a repository error is returned as it is");
    }
}

// ---- the request ---------------------------------------------------------------------------------------------------

void testAnonymousRequest()
{
    Rig rig;
    const auto result = rig.discover(rig.snapshot());
    check(result.success(), "anonymous: a report");
    if (!result.success()) return;
    const ModelDiscoveryReport& report = result.value();

    check(rig.http.requests.size() == 1, "anonymous: exactly one send");
    if (rig.http.requests.size() == 1) {
        const http::HttpRequest& request = rig.http.requests[0];
        check(request.url == "http://127.0.0.1:18080/v1/models", "anonymous: the canonical models URL, got " + request.url);
        check(request.method == "GET", "anonymous: GET");
        check(request.body.empty(), "anonymous: no body");
        check(request.headers.empty(), "anonymous: no headers at all, in particular no Authorization");
        check(request.connectPolicy == http::ConnectPolicy::LoopbackOnly, "anonymous: loopback only");
        check(!request.useEnvironmentProxy, "anonymous: no environment proxy");
        check(!request.allowRetry, "anonymous: no retry");
        check(request.maxResponseBytes == std::optional<std::size_t>(1048576), "anonymous: the 1 MiB body limit");
        check(request.connectTimeout == std::optional<std::chrono::milliseconds>(3000ms), "anonymous: connect timeout 3 s");
        check(request.totalTimeout == std::optional<std::chrono::milliseconds>(10000ms), "anonymous: total timeout 10 s");
        check(!request.disableTotalTimeout, "anonymous: the total timeout stays installed");
        check(static_cast<bool>(request.cancellationRequested), "anonymous: a cancellation callback is installed");
    }
    check(rig.store.loadCalls == 0, "anonymous: no reference means no store access");

    check(report.providerId == "p1" && report.epoch == rig.snapshot().epoch, "anonymous: the snapshot identity is kept");
    check(report.reachability == Reachability::Reachable && report.verdict == ProtocolVerdict::ModelListOk,
          "anonymous: reachable, model-list-ok");
    check(report.httpStatus == 200, "anonymous: the HTTP status");
    check(report.requestsSubmitted == 1 && report.transportAttempts == 1 && report.connectAttempts == 1 &&
              report.blockedConnectAttempts == 0,
          "anonymous: counters as the transport reported them");
    check(report.nativeCurlCode == std::optional<int>(0), "anonymous: the native code is copied");
    check(report.bodyBytes == std::optional<std::size_t>(kListBody.size()), "anonymous: the payload size");
    check(report.checkedUrl == std::optional<std::string>("http://127.0.0.1:18080/v1/models"), "anonymous: checkedUrl");
    check(report.list.listPublished && report.list.models.size() == 2 && report.list.models[0].apiModelId == "alpha" &&
              report.list.models[0].ownedBy == std::optional<std::string>("vendor") && report.list.models[1].apiModelId == "beta",
          "anonymous: the published list");
    check(report.list.completeness.kind == CompletenessKind::Complete, "anonymous: the parser's completeness");
    check(modelPresenceInReport(report, "alpha") == ModelPresence::Listed, "anonymous: Listed");
    check(modelPresenceInReport(report, "gamma") == ModelPresence::NotListed, "anonymous: NotListed on a Complete list");
    check(report.safeMessage == "The server returned a list of models.", "anonymous: the fixed sentence");
    check(report.elapsed == 0ms, "anonymous: elapsed with a frozen clock");
}

void testBearerRequest()
{
    Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
    rig.store.secrets["ref-1"] = kSecret;
    const auto result = rig.discover(rig.snapshot());
    check(result.success(), "bearer: a report");
    check(rig.store.loadCalls == 1 && rig.store.loadedReferences == std::vector<std::string> {"ref-1"},
          "bearer: the key is loaded once, by the reference of the snapshot");
    check(rig.http.requests.size() == 1, "bearer: one send");
    if (rig.http.requests.size() == 1) {
        const http::HttpRequest& request = rig.http.requests[0];
        check(request.headers.size() == 1, "bearer: exactly one header");
        check(request.headers.count("Authorization") == 1 && request.headers.at("Authorization") == std::string("Bearer ") + kSecret,
              "bearer: the Authorization header");
    }
    if (result.success()) {
        check(dump(result.value()).find(kSecret) == std::string::npos, "bearer: the secret is nowhere in the report");
        check(dump(result.value()).find("ref-1") == std::string::npos, "bearer: the reference is nowhere in the report");
    }

    // The value is sent exactly as stored: no trimming.
    Rig spaced("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
    spaced.store.secrets["ref-1"] = " key with spaces ";
    check(spaced.discover(spaced.snapshot()).success(), "bearer: spaces in the value");
    check(spaced.http.requests.size() == 1 && spaced.http.requests[0].headers.at("Authorization") == "Bearer  key with spaces ",
          "bearer: the value is not trimmed");
}

void testUrlForms()
{
    struct Row {
        const char* name;
        const char* kind;
        const char* address;
        const char* expectedUrl;
    };
    const std::vector<Row> rows = {
        {"legacy non-canonical", "openai_compatible", "  HTTP://LOCALHOST:80/V1/  ", "http://localhost/V1/models"},
        {"no path", "local", "http://127.0.0.1:18080", "http://127.0.0.1:18080/models"},
        {"trailing slash", "local", "http://127.0.0.1:18080/", "http://127.0.0.1:18080/models"},
        {"v1 path", "local", "http://127.0.0.1:18080/v1", "http://127.0.0.1:18080/v1/models"},
        {"nested path", "openai_compatible", "http://[::1]:18080/api/v1", "http://[::1]:18080/api/v1/models"},
        {"https loopback", "openai_compatible", "https://127.0.0.1:18443/v1", "https://127.0.0.1:18443/v1/models"},
    };
    for (const Row& row : rows) {
        Rig rig(row.kind, row.address);
        const auto result = rig.discover(rig.snapshot());
        check(result.success(), std::string("url form ") + row.name + ": a report");
        check(rig.http.requests.size() == 1 && rig.http.requests[0].url == row.expectedUrl,
              std::string("url form ") + row.name + ": expected " + row.expectedUrl + ", got " +
                  (rig.http.requests.empty() ? "no request" : rig.http.requests[0].url));
        if (result.success()) {
            check(result.value().checkedUrl == std::optional<std::string>(row.expectedUrl), std::string("url form ") + row.name + ": checkedUrl");
        }
    }
}

// ---- rule A ----------------------------------------------------------------------------------------------------------

void testKindsAndAddresses()
{
    for (const char* kind : {"openai", "anthropic", "unknown_kind", ""}) {
        Rig rig(kind, "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = kSecret;
        expectError(rig.discover(rig.snapshot()), "provider.unsupported_kind", std::string("kind '") + kind + "'");
        check(rig.store.loadCalls == 0, std::string("kind '") + kind + "': no key was loaded");
        expectNothingHappened(rig, std::string("kind '") + kind + "'");
    }

    struct Row {
        const char* name;
        const char* address;
        Reachability expected;
    };
    const std::vector<Row> rows = {
        {"empty", "", Reachability::InvalidAddress},
        {"whitespace only", "   ", Reachability::InvalidAddress},
        {"not a url", "not a url", Reachability::InvalidAddress},
        {"no scheme", "127.0.0.1:18080", Reachability::InvalidAddress},
        {"query", "http://127.0.0.1:18080/v1?x=1", Reachability::InvalidAddress},
        {"userinfo", "http://user:pw@127.0.0.1:18080/v1", Reachability::InvalidAddress},
        {"non-UTF-8 bytes", "http://127.0.0.1:18080/v1\xFF\xFE", Reachability::InvalidAddress},
        {"external name", "https://example.invalid/v1", Reachability::RefusedByPolicy},
        {"private network", "http://10.0.0.5:8080/v1", Reachability::RefusedByPolicy},
        {"other loopback", "http://127.0.0.2:18080/v1", Reachability::RefusedByPolicy},
        {"unspecified", "http://0.0.0.0:18080/v1", Reachability::RefusedByPolicy},
    };
    for (const Row& row : rows) {
        Rig rig("local", row.address, std::string("ref-1"));
        rig.store.secrets["ref-1"] = kSecret;
        const auto result = rig.discover(rig.snapshot());
        const std::string what = std::string("address ") + row.name;
        check(result.success(), what + ": a report, not an error");
        if (result.success()) {
            const ModelDiscoveryReport& report = result.value();
            check(report.reachability == row.expected,
                  what + ": expected " + reachabilityToken(row.expected) + ", got " + reachabilityToken(report.reachability));
            check(report.verdict == ProtocolVerdict::NotChecked, what + ": nothing was judged");
            check(report.requestsSubmitted == 0 && report.transportAttempts == 0, what + ": no request counters");
            check(!report.checkedUrl.has_value(), what + ": no checked URL");
            check(!report.list.listPublished && report.list.models.empty(), what + ": no list");
            check(report.list.completeness.kind == CompletenessKind::Unknown &&
                      report.list.completeness.reason == CompletenessReason::NoList,
                  what + ": Unknown/no-list");
            check(modelPresenceInReport(report, "alpha") == ModelPresence::Unknown, what + ": presence Unknown");
            check(!report.safeMessage.empty(), what + ": a fixed sentence");
        }
        check(rig.store.loadCalls == 0, what + ": the key is not loaded for a forbidden address");
        expectNothingHappened(rig, what);
    }
}

void testGateAdmission()
{
    // A stale snapshot: the epoch moved after the capture.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = kSecret;
        const ProviderConfigSnapshot old = rig.snapshot();
        check(rig.catalog.setProviderEnabled(kProvider, false).success(), "stale: a catalog mutation after the capture");
        expectError(rig.discover(old), "provider.config_changed", "stale snapshot");
        check(rig.store.loadCalls == 0, "stale snapshot: no key was loaded");
        expectNothingHappened(rig, "stale snapshot");
    }
    // A busy gate.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = kSecret;
        const ProviderConfigSnapshot snapshot = rig.snapshot();
        std::optional<MutationScope> scope;
        scope.emplace(rig.catalog.configGate(), kProvider);
        expectError(rig.discover(snapshot), "provider.config_busy", "busy gate");
        check(rig.store.loadCalls == 0, "busy gate: no key was loaded");
        expectNothingHappened(rig, "busy gate");
        scope.reset();
        expectError(rig.discover(snapshot), "provider.config_changed", "after the scope closed the snapshot is stale");
        expectNothingHappened(rig, "after the scope closed");
    }
    // The snapshot is not a channel for another address, kind or reference.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = kSecret;
        const ProviderConfigSnapshot good = rig.snapshot();

        ProviderConfigSnapshot otherAddress = good;
        otherAddress.baseUrlBytes = "http://127.0.0.1:9/v1";
        expectError(rig.discover(otherAddress), "provider.config_changed", "snapshot with another address");
        ProviderConfigSnapshot otherKind = good;
        otherKind.kind = "openai_compatible";
        expectError(rig.discover(otherKind), "provider.config_changed", "snapshot with another kind");
        ProviderConfigSnapshot otherReference = good;
        otherReference.credentialReference = "ref-2";
        expectError(rig.discover(otherReference), "provider.config_changed", "snapshot with another reference");
        ProviderConfigSnapshot noReference = good;
        noReference.credentialReference.reset();
        expectError(rig.discover(noReference), "provider.config_changed", "snapshot without the stored reference");
        ProviderConfigSnapshot sameBytesDifferentCase = good;
        sameBytesDifferentCase.baseUrlBytes = "HTTP://127.0.0.1:18080/v1";
        expectError(rig.discover(sameBytesDifferentCase), "provider.config_changed", "address bytes are compared exactly");
        check(rig.store.loadCalls == 0, "mismatching snapshots: no key was loaded");
        expectNothingHappened(rig, "mismatching snapshots");
    }
    // The provider disappeared after the capture, and a repository error.
    {
        Rig rig;
        const ProviderConfigSnapshot snapshot = rig.snapshot();
        rig.providers.rows.clear();
        expectError(rig.discover(snapshot), "provider.not_found", "removed provider");
        expectNothingHappened(rig, "removed provider");
        Rig broken;
        const ProviderConfigSnapshot brokenSnapshot = broken.snapshot();
        broken.providers.failFind = fakeError("storage.read_failed", "disk on fire");
        expectError(broken.discover(brokenSnapshot), "storage.read_failed", "repository error");
        expectNothingHappened(broken, "repository error");
    }
    // A mutation between the catalog re-check and the gate pair.
    {
        Rig rig;
        const ProviderConfigSnapshot snapshot = rig.snapshot();
        rig.providers.onFind = [&] { MutationScope scope(rig.catalog.configGate(), kProvider); };
        expectError(rig.discover(snapshot), "provider.config_changed", "mutation during the catalog re-check");
        expectNothingHappened(rig, "mutation during the catalog re-check");
    }
}

void testKeyHandling()
{
    // The store fails: no anonymous fallback, and none of its text reaches the error.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.failLoad = fakeError("store.internal", std::string("STORE-INTERNAL-TEXT ") + kSecret);
        const auto result = rig.discover(rig.snapshot());
        expectError(result, "credential.unavailable", "store failure");
        check(result.error() && result.error()->message.find("STORE-INTERNAL-TEXT") == std::string::npos &&
                  result.error()->message.find(kSecret) == std::string::npos,
              "store failure: no store text in the message");
        expectNothingHappened(rig, "store failure");
    }
    // A missing and an empty value.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        expectError(rig.discover(rig.snapshot()), "credential.missing", "no stored value");
        expectNothingHappened(rig, "no stored value");
        rig.store.secrets["ref-1"] = "";
        expectError(rig.discover(rig.snapshot()), "credential.missing", "empty stored value");
        expectNothingHappened(rig, "empty stored value");
    }
    // Header injection: CR, LF, NUL are refused before any send; the value is never in the error.
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"CR", std::string("abc") + "\r" + "def"},
        {"LF", std::string("abc") + "\n" + "def"},
        {"CRLF header injection", std::string("abc\r\nX-Evil: 1")},
        {"NUL", std::string("abc\0def", 7)},
        {"leading LF", std::string("\nabc")},
        {"trailing CR", std::string("abc\r")},
    };
    for (const auto& [name, value] : bad) {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = value;
        const auto result = rig.discover(rig.snapshot());
        expectError(result, "credential.invalid", "secret with " + name);
        check(result.error() && result.error()->message.find("abc") == std::string::npos, "secret with " + name + ": the value is not in the message");
        expectNothingHappened(rig, "secret with " + name);
    }
    // Other bytes are not judged here (no trim, no other filter).
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = std::string("tab\there");
        check(rig.discover(rig.snapshot()).success() && rig.http.requests.size() == 1, "a TAB inside the value is sent as it is");
    }
}

void testChangeDuringKeyLoad()
{
    // The mutation is still open when the key comes back (the secret already changed, the writer is still running).
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = "old-secret";
        const ProviderConfigSnapshot snapshot = rig.snapshot();
        std::optional<MutationScope> scope;
        rig.store.onLoad = [&] {
            scope.emplace(rig.catalog.configGate(), kProvider);   // the writer opens its scope first (rule M) ...
            rig.store.secrets["ref-1"] = "new-secret";            // ... and only then changes the secret
        };
        expectError(rig.discover(snapshot), "provider.config_busy", "an open scope at the end of the key load");
        expectNothingHappened(rig, "an open scope at the end of the key load");
        check(rig.store.loadCalls == 1, "an open scope: the key was read once");
    }
    // The mutation opened and closed inside the load: the epoch moved.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = "old-secret";
        const ProviderConfigSnapshot snapshot = rig.snapshot();
        rig.store.onLoad = [&] {
            MutationScope scope(rig.catalog.configGate(), kProvider);
            rig.store.secrets["ref-1"] = "new-secret";
        };
        expectError(rig.discover(snapshot), "provider.config_changed", "a closed scope inside the key load");
        expectNothingHappened(rig, "a closed scope inside the key load");
    }
    // The mutation closes right after the key was loaded but before the admission check: the epoch still moved.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = "old-secret";
        const ProviderConfigSnapshot snapshot = rig.snapshot();
        rig.store.onLoad = [&] { check(rig.catalog.setProviderEnabled(kProvider, false).success(), "mutation inside load"); };
        expectError(rig.discover(snapshot), "provider.config_changed", "a service mutation inside the key load");
        expectNothingHappened(rig, "a service mutation inside the key load");
    }
    // A mutation AFTER the admission does not recall the send, and is not reported as a cancellation.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = kSecret;
        const ProviderConfigSnapshot snapshot = rig.snapshot();
        std::optional<MutationScope> scope;
        rig.http.onSend = [&](const http::HttpRequest&) { scope.emplace(rig.catalog.configGate(), kProvider); };
        const auto result = rig.discover(snapshot);
        check(result.success(), "mutation after admission: a report");
        check(rig.http.requests.size() == 1, "mutation after admission: the admitted request was sent");
        if (result.success()) {
            check(result.value().reachability == Reachability::Reachable && result.value().verdict == ProtocolVerdict::ModelListOk,
                  "mutation after admission: the answer is reported as received");
            check(result.value().epoch == snapshot.epoch && result.value().providerId == "p1",
                  "mutation after admission: the report keeps the snapshot identity");
            check(result.value().epoch != rig.catalog.configGate().read(kProvider).epoch,
                  "mutation after admission: the identity is the OLD epoch, so a later rule can drop the result");
        }
    }
}

void testCancellation()
{
    // Before the key is loaded.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = kSecret;
        std::stop_source source;
        source.request_stop();
        const auto result = rig.discover(rig.snapshot(), source.get_token());
        check(result.success() && result.value().reachability == Reachability::Cancelled && result.value().verdict == ProtocolVerdict::NotChecked,
              "cancel before load: a Cancelled report");
        check(rig.store.loadCalls == 0, "cancel before load: the key was not loaded");
        expectNothingHappened(rig, "cancel before load");
        if (result.success()) {
            check(result.value().requestsSubmitted == 0 && !result.value().list.listPublished, "cancel before load: no counters, no list");
            check(result.value().safeMessage == "The check was cancelled.", "cancel before load: the fixed sentence");
        }
    }
    // During the key load.
    {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = kSecret;
        std::stop_source source;
        rig.store.onLoad = [&] { source.request_stop(); };
        const auto result = rig.discover(rig.snapshot(), source.get_token());
        check(result.success() && result.value().reachability == Reachability::Cancelled, "cancel during load: a Cancelled report");
        check(rig.store.loadCalls == 1, "cancel during load: the key was loaded once");
        expectNothingHappened(rig, "cancel during load");
    }
    // In the transport: the callback of the request follows the token.
    {
        Rig rig;
        std::stop_source source;
        bool beforeStop = true;
        bool afterStop = false;
        rig.http.onSend = [&](const http::HttpRequest& request) {
            beforeStop = request.cancellationRequested ? request.cancellationRequested() : true;
            source.request_stop();
            afterStop = request.cancellationRequested ? request.cancellationRequested() : false;
        };
        rig.http.reply = http::HttpResponse {};
        rig.http.reply.errorMessage = "cancelled by the caller";
        rig.http.reply.transportFailure = http::TransportFailure::Cancelled;
        rig.http.reply.transportAttempts = 1;
        const auto result = rig.discover(rig.snapshot(), source.get_token());
        check(!beforeStop && afterStop, "cancel in transport: the request's callback follows the same stop token");
        check(rig.http.requests.size() == 1, "cancel in transport: the request was submitted");
        check(result.success() && result.value().reachability == Reachability::Cancelled && result.value().requestsSubmitted == 1 &&
                  result.value().transportAttempts == 1 && !result.value().list.listPublished,
              "cancel in transport: a Cancelled report with the counters");
    }
    // A default-constructed token cannot be stopped and must not break anything.
    {
        Rig rig;
        check(rig.discover(rig.snapshot(), std::stop_token {}).success() && rig.http.requests.size() == 1, "a token that cannot stop");
    }
}

void testTimeBudget()
{
    struct Row {
        const char* name;
        std::chrono::milliseconds spentInLoad;
        bool sent;
        std::chrono::milliseconds connect;
        std::chrono::milliseconds total;
    };
    const std::vector<Row> rows = {
        {"nothing spent", 0ms, true, 3000ms, 10000ms},
        {"1 s spent", 1000ms, true, 3000ms, 9000ms},
        {"7 s spent", 7000ms, true, 3000ms, 3000ms},
        {"8 s spent", 8000ms, true, 2000ms, 2000ms},
        {"9.9 s spent", 9900ms, true, 100ms, 100ms},
        {"9.999 s spent", 9999ms, true, 1ms, 1ms},
        {"exactly 10 s spent", 10000ms, false, 0ms, 0ms},
        {"more than 10 s spent", 25000ms, false, 0ms, 0ms},
    };
    for (const Row& row : rows) {
        Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        rig.store.secrets["ref-1"] = kSecret;
        rig.store.onLoad = [&] { rig.clock.advance(row.spentInLoad); };
        const auto result = rig.discover(rig.snapshot());
        const std::string what = std::string("budget ") + row.name;
        check(result.success(), what + ": a report");
        if (row.sent) {
            check(rig.http.requests.size() == 1, what + ": the request is sent");
            if (rig.http.requests.size() == 1) {
                check(rig.http.requests[0].connectTimeout == std::optional<std::chrono::milliseconds>(row.connect),
                      what + ": connect timeout " + std::to_string(row.connect.count()) + " ms");
                check(rig.http.requests[0].totalTimeout == std::optional<std::chrono::milliseconds>(row.total),
                      what + ": total timeout " + std::to_string(row.total.count()) + " ms");
            }
            if (result.success()) check(result.value().elapsed == row.spentInLoad, what + ": elapsed");
        } else {
            expectNothingHappened(rig, what);
            check(result.success() && result.value().reachability == Reachability::TimedOut &&
                      result.value().verdict == ProtocolVerdict::NotChecked && result.value().requestsSubmitted == 0,
                  what + ": TimedOut without a request");
        }
    }
    // Elapsed covers the send as well.
    {
        Rig rig;
        rig.http.onSend = [&](const http::HttpRequest&) { rig.clock.advance(250ms); };
        const auto result = rig.discover(rig.snapshot());
        check(result.success() && result.value().elapsed == 250ms, "elapsed includes the time spent in the send");
    }
    // No key to load: the whole budget is available.
    {
        Rig rig;
        rig.clock.advance(5ms);
        check(rig.discover(rig.snapshot()).success() && rig.http.requests[0].totalTimeout == std::optional<std::chrono::milliseconds>(10000ms),
              "no key: the budget starts when discover() is entered, not when the clock was created");
    }
}

// ---- pure classification --------------------------------------------------------------------------------------------

using ai::backend::detail::classifyModelListResponse;
using ai::backend::detail::ResponseClassification;
using ai::backend::detail::sanitisedRedirectOrigin;

http::HttpResponse statusReply(int status, std::string body = {})
{
    http::HttpResponse reply;
    reply.statusCode = status;
    reply.body = std::move(body);
    reply.transportAttempts = 1;
    reply.connectAttempts = 1;
    reply.nativeCurlCode = 0;
    return reply;
}

void expectClass(const std::string& what, const http::HttpResponse& reply, Reachability reachability, ProtocolVerdict verdict, int status)
{
    const ResponseClassification c = classifyModelListResponse(reply);
    check(c.reachability == reachability, what + ": reachability expected " + reachabilityToken(reachability) + ", got " + reachabilityToken(c.reachability));
    check(c.verdict == verdict, what + ": verdict expected " + protocolVerdictToken(verdict) + ", got " + protocolVerdictToken(c.verdict));
    check(c.httpStatus == status, what + ": HTTP status expected " + std::to_string(status) + ", got " + std::to_string(c.httpStatus));
    if (verdict != ProtocolVerdict::ModelListOk) {
        check(!c.list.listPublished && c.list.models.empty() && c.list.completeness.kind == CompletenessKind::Unknown &&
                  c.list.completeness.reason == CompletenessReason::NoList,
              what + ": no list is published (Unknown/no-list)");
    }
}

void testStatusClassification()
{
    expectClass("200 with a list", statusReply(200, kListBody), Reachability::Reachable, ProtocolVerdict::ModelListOk, 200);
    expectClass("200 not JSON", statusReply(200, "<html>hi</html>"), Reachability::Reachable, ProtocolVerdict::NotJson, 200);
    expectClass("200 wrong shape", statusReply(200, R"json({"object":"model","data":[]})json"), Reachability::Reachable, ProtocolVerdict::UnexpectedShape, 200);
    expectClass("200 empty body", statusReply(200, ""), Reachability::Reachable, ProtocolVerdict::NotJson, 200);
    expectClass("200 local parser limit", statusReply(200, R"json({"object":"list","data":[],"x":1e999})json"), Reachability::Reachable,
                ProtocolVerdict::ParseLimitReached, 200);
    expectClass("200 body over the 1 MiB limit (own check)", statusReply(200, std::string(1048577, ' ')), Reachability::ResponseTooLarge,
                ProtocolVerdict::NotChecked, 200);

    for (const int status : {100, 199, 201, 202, 204, 206, 299, 400, 402, 405, 408, 418, 429, 499}) {
        expectClass("status " + std::to_string(status), statusReply(status, kListBody), Reachability::Reachable, ProtocolVerdict::UnexpectedStatus, status);
    }
    expectClass("401", statusReply(401, kListBody), Reachability::Reachable, ProtocolVerdict::Unauthorized, 401);
    expectClass("403", statusReply(403, kListBody), Reachability::Reachable, ProtocolVerdict::Forbidden, 403);
    expectClass("404", statusReply(404, kListBody), Reachability::Reachable, ProtocolVerdict::RouteNotFound, 404);
    for (const int status : {500, 501, 502, 503, 504, 599}) {
        expectClass("status " + std::to_string(status), statusReply(status, kListBody), Reachability::Reachable, ProtocolVerdict::ServerError, status);
    }
    for (const int status : {300, 301, 302, 303, 307, 308, 399}) {
        expectClass("status " + std::to_string(status), statusReply(status, kListBody), Reachability::RedirectNotFollowed, ProtocolVerdict::NotChecked, status);
    }
    // The error body is never parsed: a valid list under 401/404/500 is not published.
    check(!classifyModelListResponse(statusReply(404, kListBody)).list.listPublished, "a valid list in a 404 body is not published");
    check(!classifyModelListResponse(statusReply(500, kListBody)).list.listPublished, "a valid list in a 500 body is not published");
    check(!classifyModelListResponse(statusReply(302, kListBody)).list.listPublished, "a valid list in a 302 body is not published");

    // Body size of a completely received payload is known for every status.
    check(classifyModelListResponse(statusReply(404, "12345")).bodyBytes == std::optional<std::size_t>(5), "bodyBytes of a 404");
    check(classifyModelListResponse(statusReply(200, kListBody)).bodyBytes == std::optional<std::size_t>(kListBody.size()), "bodyBytes of a 200");
    const ResponseClassification counters = [] {
        http::HttpResponse reply = statusReply(200, kListBody);
        reply.transportAttempts = 1;
        reply.connectAttempts = 2;
        reply.blockedConnectAttempts = 3;
        reply.nativeCurlCode = 0;
        return classifyModelListResponse(reply);
    }();
    check(counters.transportAttempts == 1 && counters.connectAttempts == 2 && counters.blockedConnectAttempts == 3 &&
              counters.nativeCurlCode == std::optional<int>(0),
          "counters are copied as they are");
}

void testListCompletenessPassThrough()
{
    const std::string complete = kListBody;
    const std::string incomplete = R"json({"object":"list","data":[{"id":"a"},5]})json";
    const std::string unknown = R"json({"object":"list","data":[{"id":"a"}],"has_more":null})json";
    const ResponseClassification c1 = classifyModelListResponse(statusReply(200, complete));
    const ResponseClassification c2 = classifyModelListResponse(statusReply(200, incomplete));
    const ResponseClassification c3 = classifyModelListResponse(statusReply(200, unknown));
    check(c1.list.completeness.kind == CompletenessKind::Complete, "pass-through: Complete");
    check(c2.list.completeness.kind == CompletenessKind::Incomplete && c2.list.completeness.reason == CompletenessReason::MalformedElements,
          "pass-through: Incomplete(malformed-elements)");
    check(c3.list.completeness.kind == CompletenessKind::Unknown && c3.list.completeness.reason == CompletenessReason::AmbiguousPagination,
          "pass-through: Unknown(ambiguous-pagination)");
    check(OpenAiModelListParser::modelPresence(c1.list, "zzz") == ModelPresence::NotListed, "pass-through: NotListed on Complete");
    check(OpenAiModelListParser::modelPresence(c2.list, "zzz") == ModelPresence::Unknown, "pass-through: Unknown on Incomplete");
    check(OpenAiModelListParser::modelPresence(c2.list, "a") == ModelPresence::Listed, "pass-through: Listed on Incomplete");
    check(OpenAiModelListParser::modelPresence(c3.list, "zzz") == ModelPresence::Unknown, "pass-through: Unknown on Unknown");
}

void testTransportClassification()
{
    struct Row {
        const char* name;
        http::TransportFailure failure;
        Reachability reachability;
        ProtocolVerdict verdict;
    };
    const std::vector<Row> rows = {
        {"ConnectFailed", http::TransportFailure::ConnectFailed, Reachability::ConnectFailed, ProtocolVerdict::NotChecked},
        {"TimedOut", http::TransportFailure::TimedOut, Reachability::TimedOut, ProtocolVerdict::NotChecked},
        {"NameNotResolved", http::TransportFailure::NameNotResolved, Reachability::NameNotResolved, ProtocolVerdict::NotChecked},
        {"TlsFailed", http::TransportFailure::TlsFailed, Reachability::TlsFailed, ProtocolVerdict::NotChecked},
        {"Cancelled", http::TransportFailure::Cancelled, Reachability::Cancelled, ProtocolVerdict::NotChecked},
        {"ResponseTooLarge", http::TransportFailure::ResponseTooLarge, Reachability::ResponseTooLarge, ProtocolVerdict::NotChecked},
        {"RefusedByPolicy", http::TransportFailure::RefusedByPolicy, Reachability::RefusedByPolicy, ProtocolVerdict::NotChecked},
        {"Other", http::TransportFailure::Other, Reachability::TransportFailed, ProtocolVerdict::NotChecked},
        {"BodyIncomplete", http::TransportFailure::BodyIncomplete, Reachability::Reachable, ProtocolVerdict::BodyIncomplete},
        {"CallbackFailed", http::TransportFailure::CallbackFailed, Reachability::TransportFailed, ProtocolVerdict::NotChecked},
    };
    for (const Row& row : rows) {
        // Without any status.
        http::HttpResponse bare;
        bare.errorMessage = "transport said something SENTINEL-ERR-7";
        bare.transportFailure = row.failure;
        bare.transportAttempts = 1;
        expectClass(std::string(row.name) + " without a status", bare, row.reachability, row.verdict, 0);
        check(!classifyModelListResponse(bare).bodyBytes.has_value(), std::string(row.name) + ": no payload size after a transport error");

        // The dangerous case: HTTP 200, a complete valid list in the body, and a transport error. The body is never used.
        http::HttpResponse with200 = statusReply(200, kListBody);
        with200.errorMessage = "Operation timed out after the status line";
        with200.transportFailure = row.failure;
        expectClass(std::string(row.name) + " after HTTP 200 with a valid body", with200, row.reachability, row.verdict, 200);
        check(!classifyModelListResponse(with200).bodyBytes.has_value(), std::string(row.name) + " after 200: no payload size");

        // The same with an HTTP 500 status.
        http::HttpResponse with500 = statusReply(500, "oops");
        with500.errorMessage = "cut";
        with500.transportFailure = row.failure;
        expectClass(std::string(row.name) + " after HTTP 500", with500, row.reachability, row.verdict, 500);

        // A typed failure with an EMPTY error text is still a failure: the body is not used.
        http::HttpResponse typedOnly = statusReply(200, kListBody);
        typedOnly.transportFailure = row.failure;
        expectClass(std::string(row.name) + " typed failure with no text", typedOnly, row.reachability, row.verdict, 200);
    }

    // Inconsistent results: an error text without a typed cause, and neither a status nor an error.
    http::HttpResponse untyped = statusReply(200, kListBody);
    untyped.errorMessage = "untyped error";
    expectClass("error text without a typed cause after 200", untyped, Reachability::TransportFailed, ProtocolVerdict::NotChecked, 200);
    expectClass("neither a status nor an error", http::HttpResponse {}, Reachability::TransportFailed, ProtocolVerdict::NotChecked, 0);

    // Native codes and counters: copied, never turned into a verdict. Native code 23 is not "too large".
    http::HttpResponse native23;
    native23.errorMessage = "write error";
    native23.transportFailure = http::TransportFailure::Other;
    native23.nativeCurlCode = 23;
    native23.transportAttempts = 1;
    const ResponseClassification c23 = classifyModelListResponse(native23);
    check(c23.reachability == Reachability::TransportFailed && c23.nativeCurlCode == std::optional<int>(23),
          "native code 23 without the typed cause is TransportFailed, the code is kept");
    http::HttpResponse setupRefusal;
    setupRefusal.errorMessage = "refused before libcurl";
    setupRefusal.transportFailure = http::TransportFailure::RefusedByPolicy;
    setupRefusal.transportAttempts = 1;
    const ResponseClassification cs = classifyModelListResponse(setupRefusal);
    check(cs.transportAttempts == 1 && !cs.nativeCurlCode.has_value(), "a setup refusal: one attempt, no native code");
}

void testRedirectOrigin()
{
    struct Row {
        const char* name;
        const char* location;
        std::optional<std::string> expected;
    };
    const std::vector<Row> rows = {
        {"absolute with path", "http://127.0.0.1:9999/x/y", std::string("http://127.0.0.1:9999")},
        {"upper case and default port", "HTTP://EXAMPLE.invalid:80/a", std::string("http://example.invalid")},
        {"https default port", "https://h.invalid:443/", std::string("https://h.invalid")},
        {"no path", "http://localhost:18080", std::string("http://localhost:18080")},
        {"ipv6", "http://[::1]:18080/p", std::string("http://[::1]:18080")},
        {"relative path", "/v1/other", std::nullopt},
        {"scheme-relative", "//host/x", std::nullopt},
        {"relative name", "other", std::nullopt},
        {"other scheme", "ftp://x.invalid/", std::nullopt},
        {"userinfo", "http://user:pw@h.invalid/", std::nullopt},
        {"query", "http://h.invalid/?token=abc", std::nullopt},
        {"fragment", "http://h.invalid/#frag", std::nullopt},
        {"percent", "http://h.invalid/%41", std::nullopt},
        {"backslash", "http://h.invalid\\x", std::nullopt},
        {"empty", "", std::nullopt},
        {"garbage", "not a location", std::nullopt},
    };
    for (const Row& row : rows) {
        http::HttpResponse reply = statusReply(302);
        reply.headers["Location"] = row.location;
        const ResponseClassification c = classifyModelListResponse(reply);
        check(c.reachability == Reachability::RedirectNotFollowed, std::string("redirect ") + row.name + ": RedirectNotFollowed");
        check(c.redirectOrigin == row.expected,
              std::string("redirect ") + row.name + ": origin expected " + (row.expected ? *row.expected : "none") + ", got " +
                  (c.redirectOrigin ? *c.redirectOrigin : "none"));
    }
    for (const char* name : {"location", "LOCATION", "LoCaTiOn"}) {
        http::HttpResponse reply = statusReply(301);
        reply.headers[name] = "http://127.0.0.1:9/x";
        check(sanitisedRedirectOrigin(reply) == std::optional<std::string>("http://127.0.0.1:9"), std::string("header name case: ") + name);
    }
    check(!sanitisedRedirectOrigin(statusReply(302)).has_value(), "no Location header: no origin");
    // Only a 3xx shows an origin.
    http::HttpResponse notRedirect = statusReply(404);
    notRedirect.headers["Location"] = "http://127.0.0.1:9/x";
    check(!classifyModelListResponse(notRedirect).redirectOrigin.has_value(), "a Location on a 404 is not shown");
}

void testNoSentinelsAnywhere()
{
    // A hostile transport result and a hostile body: none of it may reach a report's strings.
    Rig rig("local", "http://127.0.0.1:18080/v1", std::string("ref-SENTINEL-REF"));
    rig.store.secrets["ref-SENTINEL-REF"] = kSecret;
    rig.http.reply = statusReply(302, "SENTINEL-BODY-" + std::string(kSecret));
    rig.http.reply.errorMessage.clear();
    rig.http.reply.headers["Location"] = "http://user:" + std::string(kSecret) + "@evil.invalid/SENTINEL-PATH?SENTINEL-QUERY";
    rig.http.reply.headers["Authorization"] = std::string("Bearer ") + kSecret;
    const auto redirect = rig.discover(rig.snapshot());
    check(redirect.success(), "sentinels: a report for a redirect");
    if (redirect.success()) {
        const std::string text = dump(redirect.value());
        for (const char* sentinel : {kSecret, "SENTINEL-BODY", "SENTINEL-PATH", "SENTINEL-QUERY", "SENTINEL-REF", "evil.invalid", "Authorization"}) {
            check(text.find(sentinel) == std::string::npos, std::string("sentinels: '") + sentinel + "' is not in the redirect report");
        }
        check(!redirect.value().redirectOrigin.has_value(), "sentinels: a Location with userinfo shows no origin");
    }

    Rig failing("local", "http://127.0.0.1:18080/v1", std::string("ref-SENTINEL-REF"));
    failing.store.secrets["ref-SENTINEL-REF"] = kSecret;
    failing.http.reply = http::HttpResponse {};
    failing.http.reply.errorMessage = "Failed to connect SENTINEL-ERR-7 using " + std::string(kSecret);
    failing.http.reply.transportFailure = http::TransportFailure::ConnectFailed;
    failing.http.reply.body = "SENTINEL-BODY";
    const auto failed = failing.discover(failing.snapshot());
    check(failed.success(), "sentinels: a report for a transport failure");
    if (failed.success()) {
        const std::string text = dump(failed.value());
        for (const char* sentinel : {kSecret, "SENTINEL-ERR-7", "SENTINEL-BODY", "SENTINEL-REF"}) {
            check(text.find(sentinel) == std::string::npos, std::string("sentinels: '") + sentinel + "' is not in the failure report");
        }
        check(failed.value().reachability == Reachability::ConnectFailed, "sentinels: ConnectFailed");
    }

    // Error results never carry the secret or the reference either.
    Rig badKey("local", "http://127.0.0.1:18080/v1", std::string("ref-SENTINEL-REF"));
    badKey.store.secrets["ref-SENTINEL-REF"] = std::string(kSecret) + "\r\nX: y";
    const auto invalid = badKey.discover(badKey.snapshot());
    check(!invalid.success() && invalid.error()->message.find(kSecret) == std::string::npos &&
              invalid.error()->message.find("SENTINEL-REF") == std::string::npos,
          "sentinels: an error message carries neither the secret nor the reference");
}

// ---- R1 of the follow-up: the transport's typed cause is a separate fact of the report ---------------------------------

void testTransportCause()
{
    struct Row {
        const char* name;
        http::TransportFailure failure;
        TransportCause expected;
        const char* token;
    };
    const std::vector<Row> rows = {
        {"None", http::TransportFailure::None, TransportCause::None, "none"},
        {"ConnectFailed", http::TransportFailure::ConnectFailed, TransportCause::ConnectFailed, "connect-failed"},
        {"TimedOut", http::TransportFailure::TimedOut, TransportCause::TimedOut, "timed-out"},
        {"NameNotResolved", http::TransportFailure::NameNotResolved, TransportCause::NameNotResolved, "name-not-resolved"},
        {"TlsFailed", http::TransportFailure::TlsFailed, TransportCause::TlsFailed, "tls-failed"},
        {"Cancelled", http::TransportFailure::Cancelled, TransportCause::Cancelled, "cancelled"},
        {"ResponseTooLarge", http::TransportFailure::ResponseTooLarge, TransportCause::ResponseTooLarge, "response-too-large"},
        {"RefusedByPolicy", http::TransportFailure::RefusedByPolicy, TransportCause::RefusedByPolicy, "refused-by-policy"},
        {"Other", http::TransportFailure::Other, TransportCause::Other, "other"},
        {"BodyIncomplete", http::TransportFailure::BodyIncomplete, TransportCause::BodyIncomplete, "body-incomplete"},
        {"CallbackFailed", http::TransportFailure::CallbackFailed, TransportCause::CallbackFailed, "callback-failed"},
    };
    for (const Row& row : rows) {
        check(std::string(transportCauseToken(row.expected)) == row.token, std::string("cause token ") + row.token);

        // The pure classifier, with and without a status (the error text is present: the body is never used).
        for (const int status : {0, 200, 500}) {
            http::HttpResponse reply = statusReply(status, kListBody);
            reply.errorMessage = "transport text SENTINEL-ERR-7";
            reply.transportFailure = row.failure;
            reply.nativeCurlCode = 23;
            const ResponseClassification c = classifyModelListResponse(reply);
            check(c.transportCause == row.expected, std::string("classifier: cause for ") + row.name + " with status " + std::to_string(status));
        }

        // Through the adapter into the FINAL report: a transport error after HTTP 200 and a complete valid body.
        Rig rig;
        rig.http.reply = statusReply(200, kListBody);
        rig.http.reply.errorMessage = "transport text SENTINEL-ERR-7";
        rig.http.reply.transportFailure = row.failure;
        rig.http.reply.nativeCurlCode = 23;
        const auto result = rig.discover(rig.snapshot());
        const std::string what = std::string("report cause ") + row.name;
        check(result.success() && rig.http.requests.size() == 1, what + ": a report after one send");
        if (!result.success()) continue;
        const ModelDiscoveryReport& report = result.value();
        check(report.transportCause.has_value() && *report.transportCause == row.expected, what + ": the cause is the transport's own");
        check(!report.list.listPublished && report.list.models.empty(), what + ": no list after a transport error");
        check(!report.bodyBytes.has_value(), what + ": no payload size after a transport error");
        check(report.httpStatus == 200 && report.nativeCurlCode == std::optional<int>(23), what + ": status and native code are kept as they were");
        check(dump(report).find("SENTINEL-ERR-7") == std::string::npos, what + ": no raw error text");
        check(dump(report).find(std::string("|") + row.token + "|") != std::string::npos, what + ": the token is part of the shown strings");
    }

    // CallbackFailed, Other and an untyped error text: one outcome, three different causes, whatever the native code and status.
    {
        auto reportFor = [&](http::TransportFailure failure) {
            Rig rig;
            rig.http.reply = statusReply(200, kListBody);
            rig.http.reply.errorMessage = "the very same text";
            rig.http.reply.transportFailure = failure;
            rig.http.reply.nativeCurlCode = 23;
            rig.http.reply.transportAttempts = 1;
            auto result = rig.discover(rig.snapshot());
            check(result.success(), "three causes: a report");
            return result.success() ? result.value() : ModelDiscoveryReport {};
        };
        const ModelDiscoveryReport callback = reportFor(http::TransportFailure::CallbackFailed);
        const ModelDiscoveryReport other = reportFor(http::TransportFailure::Other);
        const ModelDiscoveryReport untyped = reportFor(http::TransportFailure::None);
        for (const ModelDiscoveryReport* r : {&callback, &other, &untyped}) {
            check(r->reachability == Reachability::TransportFailed && r->verdict == ProtocolVerdict::NotChecked && r->httpStatus == 200 &&
                      r->nativeCurlCode == std::optional<int>(23) && r->transportAttempts == 1 && !r->list.listPublished && !r->bodyBytes,
                  "three causes: the same outcome, status, native code and counters");
        }
        check(callback.transportCause == std::optional<TransportCause>(TransportCause::CallbackFailed), "three causes: CallbackFailed");
        check(other.transportCause == std::optional<TransportCause>(TransportCause::Other), "three causes: Other");
        check(untyped.transportCause == std::optional<TransportCause>(TransportCause::None), "three causes: an untyped error text stays None");
        check(callback.transportCause != other.transportCause && other.transportCause != untyped.transportCause &&
                  callback.transportCause != untyped.transportCause,
              "three causes: pairwise different");
        check(dump(callback) != dump(other) && dump(other) != dump(untyped), "three causes: the shown strings differ as well");
    }

    // Empty before the transport was called.
    {
        Rig invalid("local", "not a url");
        const auto result = invalid.discover(invalid.snapshot());
        check(result.success() && !result.value().transportCause.has_value() && invalid.http.requests.empty(), "no cause for a refused address (no send)");

        Rig cancelled;
        std::stop_source source;
        source.request_stop();
        const auto stopped = cancelled.discover(cancelled.snapshot(), source.get_token());
        check(stopped.success() && stopped.value().reachability == Reachability::Cancelled && !stopped.value().transportCause.has_value() &&
                  cancelled.http.requests.empty(),
              "no cause for a cancellation before the send");

        Rig late("local", "http://127.0.0.1:18080/v1", std::string("ref-1"));
        late.store.secrets["ref-1"] = kSecret;
        late.store.onLoad = [&] { late.clock.advance(11s); };
        const auto timedOut = late.discover(late.snapshot());
        check(timedOut.success() && timedOut.value().reachability == Reachability::TimedOut && !timedOut.value().transportCause.has_value() &&
                  late.http.requests.empty(),
              "no cause for an exhausted budget before the send (that TimedOut is not the transport's)");
    }

    // None for every received HTTP response.
    for (const int status : {200, 302, 401, 404, 500, 204}) {
        Rig rig;
        rig.http.reply = statusReply(status, kListBody);
        const auto result = rig.discover(rig.snapshot());
        check(result.success() && result.value().transportCause == std::optional<TransportCause>(TransportCause::None),
              "None after an HTTP response with status " + std::to_string(status));
    }

    const ModelDiscoveryReport blank;
    check(!blank.transportCause.has_value(), "default report: no cause");
}

void testTokens()
{
    const std::vector<std::pair<Reachability, const char*>> reach = {
        {Reachability::Unknown, "unknown"}, {Reachability::Reachable, "reachable"}, {Reachability::ConnectFailed, "connect-failed"},
        {Reachability::TimedOut, "timed-out"}, {Reachability::NameNotResolved, "name-not-resolved"},
        {Reachability::TlsFailed, "tls-failed"}, {Reachability::RedirectNotFollowed, "redirect-not-followed"},
        {Reachability::Cancelled, "cancelled"}, {Reachability::ResponseTooLarge, "response-too-large"},
        {Reachability::RefusedByPolicy, "refused-by-policy"}, {Reachability::InvalidAddress, "invalid-address"},
        {Reachability::TransportFailed, "transport-failed"},
    };
    for (const auto& [value, token] : reach) check(std::string(reachabilityToken(value)) == token, std::string("token ") + token);
    const std::vector<std::pair<ProtocolVerdict, const char*>> verdicts = {
        {ProtocolVerdict::NotChecked, "not-checked"}, {ProtocolVerdict::ModelListOk, "model-list-ok"},
        {ProtocolVerdict::Unauthorized, "unauthorized"}, {ProtocolVerdict::Forbidden, "forbidden"},
        {ProtocolVerdict::RouteNotFound, "route-not-found"}, {ProtocolVerdict::ServerError, "server-error"},
        {ProtocolVerdict::UnexpectedStatus, "unexpected-status"}, {ProtocolVerdict::BodyIncomplete, "body-incomplete"},
        {ProtocolVerdict::NotJson, "not-json"}, {ProtocolVerdict::UnexpectedShape, "unexpected-shape"},
        {ProtocolVerdict::ParseLimitReached, "parse-limit-reached"},
    };
    for (const auto& [value, token] : verdicts) check(std::string(protocolVerdictToken(value)) == token, std::string("token ") + token);

    // Every pair has a non-empty fixed sentence that carries no placeholder.
    for (const auto& [r, rt] : reach) {
        for (const auto& [v, vt] : verdicts) {
            const std::string message = modelDiscoverySafeMessage(r, v);
            check(!message.empty() && message.find('%') == std::string::npos && message.find('{') == std::string::npos,
                  std::string("safe message for ") + rt + "/" + vt);
        }
    }
    check(std::string(modelDiscoverySafeMessage(Reachability::Reachable, ProtocolVerdict::BodyIncomplete)) ==
              "The server's answer was cut off before it was complete.",
          "the cut-off sentence");
    check(std::string(modelDiscoverySafeMessage(Reachability::RedirectNotFollowed, ProtocolVerdict::NotChecked)) ==
              "The server redirected the request; redirects are not followed.",
          "the redirect sentence");
}

void testReportDefaults()
{
    const ModelDiscoveryReport report;
    check(report.reachability == Reachability::Unknown && report.verdict == ProtocolVerdict::NotChecked && report.httpStatus == 0,
          "default report: nothing observed");
    check(!report.list.listPublished && report.list.completeness.reason == CompletenessReason::NoList, "default report: no list");
    check(report.requestsSubmitted == 0 && report.transportAttempts == 0 && !report.bodyBytes && !report.nativeCurlCode && !report.checkedUrl &&
              !report.redirectOrigin && report.elapsed == 0ms && report.safeMessage.empty(),
          "default report: empty details");
    check(modelPresenceInReport(report, "a") == ModelPresence::Unknown, "default report: presence Unknown");
}

} // namespace

int main()
{
    testCapture();
    testAnonymousRequest();
    testBearerRequest();
    testUrlForms();
    testKindsAndAddresses();
    testGateAdmission();
    testKeyHandling();
    testChangeDuringKeyLoad();
    testCancellation();
    testTimeBudget();
    testStatusClassification();
    testListCompletenessPassThrough();
    testTransportClassification();
    testRedirectOrigin();
    testNoSentinelsAnywhere();
    testTransportCause();
    testTokens();
    testReportDefaults();

    std::cout << "[model-discovery] checks=" << checks << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
