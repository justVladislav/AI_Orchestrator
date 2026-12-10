#pragma once

#include "ai/application/providers/ModelDiscoveryTypes.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ai::application {

/**
 * L1-4b, design section 3.4: the typed report of one model-list discovery. Pure data: no Qt, no curl, no HTTP types, no
 * secret. The list itself, its completeness and counters are the parser's ParsedModelList (L1-4a), reused as it is.
 *
 * What a report may contain: fixed tokens and fixed sentences chosen by this code (the diagnostic tokens and safeMessage),
 * plus the values that are the point of the report and are deliberately kept: the model ids and owned_by strings of a
 * published list (exactly as the server listed them), checkedUrl (the canonical request address, no secret, no credential
 * reference) and, for a clean 3xx Location, its origin. Never in a report: the response body as such, an error text from the
 * transport or the credential store, a header, the raw Location, or the Authorization value. A diagnostic token or sentence
 * never carries input data.
 */

// What was observed about the server at transport level. "Reachable": a complete HTTP response was received and no more
// specific value applies. A more specific value is used when it explains the outcome better; the HTTP status that was
// received (if any) is kept separately in ModelDiscoveryReport::httpStatus whatever the value is.
enum class Reachability {
    Unknown,              // nothing was attempted or observed (default)
    Reachable,            // a complete HTTP response was received
    ConnectFailed,
    TimedOut,             // also: the shared time budget was spent before the request could be submitted
    NameNotResolved,
    TlsFailed,
    RedirectNotFollowed,  // a 3xx response; nothing was followed
    Cancelled,
    ResponseTooLarge,     // the body exceeded the 1 MiB limit (transport or own check of the complete body)
    RefusedByPolicy,      // the address is valid but not allowed (not loopback), or the transport refused the peer
    InvalidAddress,       // the stored address text is not an acceptable address
    TransportFailed       // the transport failed in a way that blames neither the server nor the policy
};

// Why the transport ended the way it did, as the transport itself typed it (a one-to-one copy of its own classification,
// declared here so that no HTTP type crosses into the Application layer). It is a separate fact: CallbackFailed (the
// transport's own receive code failed), Other (an unknown transport error) and a plain error text without any type are all
// shown as Reachability::TransportFailed, and only this value tells them apart. It is never derived from the native code and
// never replaced by a more convenient value.
enum class TransportCause {
    None,              // the transport reported no typed failure
    ConnectFailed,
    TimedOut,
    NameNotResolved,
    TlsFailed,
    Cancelled,
    ResponseTooLarge,
    RefusedByPolicy,
    Other,
    BodyIncomplete,
    CallbackFailed
};

// What the response BODY and STATUS mean for the protocol. NotChecked: no complete response was judged.
enum class ProtocolVerdict {
    NotChecked,
    ModelListOk,
    Unauthorized,
    Forbidden,
    RouteNotFound,
    ServerError,
    UnexpectedStatus,
    BodyIncomplete,     // the transfer ended before the framing said it would; no body was parsed
    NotJson,
    UnexpectedShape,
    ParseLimitReached   // a local limit of the parser (nesting depth, unrepresentable number); the rest is unknown
};

[[nodiscard]] const char* reachabilityToken(Reachability value) noexcept;
[[nodiscard]] const char* protocolVerdictToken(ProtocolVerdict value) noexcept;
[[nodiscard]] const char* transportCauseToken(TransportCause value) noexcept;

// A fixed, user-presentable sentence for the pair (no input data in it).
[[nodiscard]] const char* modelDiscoverySafeMessage(Reachability reachability, ProtocolVerdict verdict) noexcept;

struct ModelDiscoveryReport {
    // Identity of the configuration the discovery was admitted for.
    std::string providerId;
    std::uint64_t epoch {0};

    Reachability reachability {Reachability::Unknown};
    ProtocolVerdict verdict {ProtocolVerdict::NotChecked};

    // The transport's typed cause. Empty until the transport was called (no request was submitted: refused address,
    // cancellation or an exhausted budget before the send). After the call: None when it reported no typed failure - for
    // every received HTTP response, and also for an error text that came without a type (the outcome is then
    // Reachability::TransportFailed and this stays None) - otherwise the cause it reported.
    std::optional<TransportCause> transportCause;

    // The HTTP status of the response that was received, 0 when none was. It is kept independently of the outcome: a
    // timeout or a cut transfer after "HTTP 200" does not mean that the server did not answer.
    int httpStatus {0};

    // Published list, completeness, counters: exactly the parser's result. Without a published list it is the parser's
    // default (nothing published, Unknown/no-list, counters 0), so presence is Unknown.
    ParsedModelList list;

    // The canonical request URL, set once the stored address was parsed and canonicalised (it carries no secret and no
    // credential reference), even if the request itself later failed.
    std::optional<std::string> checkedUrl;

    // For a 3xx response only: scheme://host[:port] of an absolute http(s) Location, when it parses cleanly. Never the
    // raw Location, its path, query or userinfo; nothing was followed.
    std::optional<std::string> redirectOrigin;

    // Calls of IHttpClient::send made for this discovery: 0 or 1 (requestsSubmitted, not "requests that reached a server").
    int requestsSubmitted {0};
    // Copied from the transport as it reported them; not curl_easy_perform calls and not HTTP retries.
    int transportAttempts {0};
    int connectAttempts {0};
    int blockedConnectAttempts {0};
    std::optional<int> nativeCurlCode;

    // Size of the completely received body payload (not wire bytes); empty after a transport error or a partial transfer,
    // because the transport erases a partial body.
    std::optional<std::size_t> bodyBytes;

    std::chrono::milliseconds elapsed {0};

    // A fixed sentence from modelDiscoverySafeMessage().
    std::string safeMessage;
};

// Exact byte comparison against the published list (see OpenAiModelListParser::modelPresence).
[[nodiscard]] ModelPresence modelPresenceInReport(const ModelDiscoveryReport& report, std::string_view apiModelId);

} // namespace ai::application
