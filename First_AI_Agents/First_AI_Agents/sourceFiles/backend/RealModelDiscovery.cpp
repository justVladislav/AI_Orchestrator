#include "ai/backend/RealModelDiscovery.hpp"

#include "detail/ModelDiscoveryResponse.hpp"

#include "ai/application/providers/ProviderEndpoint.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

namespace ai::backend {

namespace {

using application::GateState;
using application::ModelDiscoveryReport;
using application::ProtocolVerdict;
using application::Reachability;

constexpr std::chrono::milliseconds kTotalBudget {10000};
constexpr std::chrono::milliseconds kConnectLimit {3000};

common::Error makeError(const char* code, const char* message)
{
    return common::Error {code, message};
}

// A gate pair that is not the admitted one: busy while a mutation is open, changed otherwise.
std::optional<common::Error> gateProblem(const GateState& now, const GateState& admitted)
{
    if (now.mutating != 0) {
        return makeError("provider.config_busy", "The provider configuration is being changed; try again");
    }
    if (!(now == admitted)) {
        return makeError("provider.config_changed", "The provider configuration changed during the check");
    }
    return std::nullopt;
}

bool hasForbiddenSecretCharacter(const std::string& secret) noexcept
{
    return secret.find_first_of(std::string("\r\n\0", 3)) != std::string::npos;
}

} // namespace

RealModelDiscovery::RealModelDiscovery(
    const application::ProviderCatalogService& catalog,
    const application::ICredentialStore& credentials,
    http::IHttpClient& httpClient)
    : RealModelDiscovery(catalog, credentials, httpClient, [] { return std::chrono::steady_clock::now(); })
{
}

RealModelDiscovery::RealModelDiscovery(
    const application::ProviderCatalogService& catalog,
    const application::ICredentialStore& credentials,
    http::IHttpClient& httpClient,
    Clock clock)
    : catalog_(catalog), credentials_(credentials), http_(httpClient), clock_(std::move(clock))
{
}

common::Result<ModelDiscoveryReport> RealModelDiscovery::discover(const application::ModelDiscoveryRequest& request)
{
    using ReportResult = common::Result<ModelDiscoveryReport>;
    const application::ProviderConfigSnapshot& snapshot = request.config;
    const auto start = clock_();

    ModelDiscoveryReport report;
    report.providerId = snapshot.providerId;
    report.epoch = snapshot.epoch;

    // A report that ends the discovery without a request (or after it): fills elapsed and the fixed sentence.
    const auto finish = [&](Reachability reachability, ProtocolVerdict verdict) {
        report.reachability = reachability;
        report.verdict = verdict;
        report.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(clock_() - start);
        report.safeMessage = application::modelDiscoverySafeMessage(reachability, verdict);
        return ReportResult::ok(std::move(report));
    };

    // ---- admission A, part 1: the gate, the kind and the address, all before any key or connection ----------------
    const application::ProviderConfigGate& gate = catalog_.configGate();
    const GateState admitted = gate.read(snapshot.providerId);
    if (const auto problem = gateProblem(admitted, GateState {snapshot.epoch, 0})) {
        return ReportResult::failure(*problem);
    }

    const auto configurable = application::usesConfigurableEndpoint(snapshot.kind);
    if (!configurable.success() || !configurable.value()) {
        return ReportResult::failure(makeError("provider.unsupported_kind",
            "This provider kind has no configurable model-list address; the check is not available for it"));
    }

    const auto parsed = application::parseProviderEndpoint(snapshot.kind, snapshot.baseUrlBytes);
    if (!parsed.success()) {
        const bool policy = parsed.error() && parsed.error()->code == "provider.address_policy_refused";
        return finish(policy ? Reachability::RefusedByPolicy : Reachability::InvalidAddress, ProtocolVerdict::NotChecked);
    }
    const auto url = application::joinApiPath(parsed.value().endpoint, "models");
    if (!url.success()) {
        return finish(Reachability::InvalidAddress, ProtocolVerdict::NotChecked);
    }
    report.checkedUrl = url.value();

    // ---- admission A, part 2: the snapshot is not a channel for an arbitrary address -----------------------------
    const auto current = catalog_.findProvider(snapshot.providerId);
    if (!current.success()) {
        return ReportResult::failure(*current.error());   // a repository error is never disguised as a network one
    }
    if (!current.value().has_value()) {
        return ReportResult::failure(makeError("provider.not_found", "Provider not found"));
    }
    const application::Provider& stored = *current.value();
    if (stored.kind != snapshot.kind || stored.baseUrl != snapshot.baseUrlBytes ||
        stored.credentialReference != snapshot.credentialReference) {
        return ReportResult::failure(makeError("provider.config_changed", "The provider configuration changed during the check"));
    }
    if (const auto problem = gateProblem(gate.read(snapshot.providerId), admitted)) {
        return ReportResult::failure(*problem);
    }

    // ---- cancellation before the key is loaded ---------------------------------------------------------------------
    if (request.stop.stop_requested()) {
        return finish(Reachability::Cancelled, ProtocolVerdict::NotChecked);
    }

    // ---- the key: only through the given store, never an anonymous fallback ---------------------------------------
    std::optional<std::string> secret;
    if (snapshot.credentialReference.has_value()) {
        const auto loaded = credentials_.load(*snapshot.credentialReference);
        if (!loaded.success()) {
            return ReportResult::failure(makeError("credential.unavailable", "The credential could not be read"));
        }
        if (!loaded.value().has_value() || loaded.value()->empty()) {
            return ReportResult::failure(makeError("credential.missing", "No credential is stored for this provider"));
        }
        if (hasForbiddenSecretCharacter(*loaded.value())) {
            return ReportResult::failure(makeError("credential.invalid", "The stored credential cannot be sent"));
        }
        secret = *loaded.value();
    }

    // ---- admission A, part 3: nothing changed while the key was read ---------------------------------------------
    if (const auto problem = gateProblem(gate.read(snapshot.providerId), admitted)) {
        return ReportResult::failure(*problem);
    }
    if (request.stop.stop_requested()) {
        return finish(Reachability::Cancelled, ProtocolVerdict::NotChecked);
    }

    // ---- the shared time budget ------------------------------------------------------------------------------------
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(kTotalBudget - (clock_() - start));
    if (remaining.count() <= 0) {
        return finish(Reachability::TimedOut, ProtocolVerdict::NotChecked);
    }

    // ---- the one request --------------------------------------------------------------------------------------------
    http::HttpRequest httpRequest;
    httpRequest.url = url.value();
    httpRequest.method = "GET";
    if (secret.has_value()) {
        httpRequest.headers["Authorization"] = "Bearer " + *secret;
    }
    httpRequest.connectTimeout = std::min(kConnectLimit, remaining);
    httpRequest.totalTimeout = remaining;
    httpRequest.connectPolicy = http::ConnectPolicy::LoopbackOnly;
    httpRequest.useEnvironmentProxy = false;
    httpRequest.allowRetry = false;
    httpRequest.maxResponseBytes = application::kModelListMaxBodyBytes;
    const std::stop_token stop = request.stop;
    httpRequest.cancellationRequested = [stop] { return stop.stop_requested(); };

    if (request.stop.stop_requested()) {   // last look before the send
        return finish(Reachability::Cancelled, ProtocolVerdict::NotChecked);
    }

    const http::HttpResponse response = http_.send(httpRequest);
    report.requestsSubmitted = 1;

    detail::ResponseClassification classified = detail::classifyModelListResponse(response);
    report.httpStatus = classified.httpStatus;
    report.transportCause = classified.transportCause;
    report.list = std::move(classified.list);
    report.redirectOrigin = std::move(classified.redirectOrigin);
    report.bodyBytes = classified.bodyBytes;
    report.transportAttempts = classified.transportAttempts;
    report.connectAttempts = classified.connectAttempts;
    report.blockedConnectAttempts = classified.blockedConnectAttempts;
    report.nativeCurlCode = classified.nativeCurlCode;
    return finish(classified.reachability, classified.verdict);
}

} // namespace ai::backend
