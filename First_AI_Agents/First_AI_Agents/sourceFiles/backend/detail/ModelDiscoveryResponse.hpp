#pragma once

// Private implementation detail of RealModelDiscovery (not installed, not part of includes/): the pure classification of
// one transport result (ai::http::HttpResponse) into the typed parts of a ModelDiscoveryReport (design section 3.4,
// levels 0-3). No network, no secrets, no clock; the list rules themselves (P1-P7) stay inside OpenAiModelListParser.

#include "ai/application/providers/ModelDiscoveryReport.hpp"
#include "ai/http/HttpResponse.hpp"

#include <cstddef>
#include <optional>
#include <string>

namespace ai::backend::detail {

struct ResponseClassification {
    application::Reachability reachability {application::Reachability::Unknown};
    application::ProtocolVerdict verdict {application::ProtocolVerdict::NotChecked};
    int httpStatus {0};                              // as received (kept even when the transfer then failed), else 0
    application::TransportCause transportCause {application::TransportCause::None};   // the transport's own typed cause
    application::ParsedModelList list;               // the parser's default unless a list was published
    std::optional<std::string> redirectOrigin;       // 3xx only
    std::optional<std::size_t> bodyBytes;            // completely received payload only
    int transportAttempts {0};
    int connectAttempts {0};
    int blockedConnectAttempts {0};
    std::optional<int> nativeCurlCode;
};

/**
 * Order of decisions (first match wins):
 *  1. Any typed transport failure, OR a non-empty error text, OR "no status and no error": the body is NEVER looked at,
 *     even with HTTP 200 and a valid JSON prefix. The typed failure maps to Reachability; BodyIncomplete is the explicit
 *     verdict BodyIncomplete (the server did answer); CallbackFailed/Other and an untyped error text are the neutral
 *     TransportFailed. The status that was received is kept in httpStatus, and the transport's OWN typed cause is copied
 *     one-to-one into transportCause (so CallbackFailed, Other and an untyped error text stay distinguishable although they
 *     share one outcome); it is never derived from the native code.
 *  2. A completely received response: 3xx -> RedirectNotFollowed (optional sanitised origin, no body judged);
 *     401/403/404 and 5xx -> the matching verdict; every other status except 200 (including 201 and 204) ->
 *     UnexpectedStatus. The body of any status except 200 is not parsed.
 *  3. 200: the body goes to OpenAiModelListParser. ModelListOk publishes the list; NotJson/UnexpectedShape/
 *     ParseLimitReached are shown as such; a body over the 1 MiB limit is Reachability::ResponseTooLarge.
 * A list that is not published is always the parser's default (empty, Unknown/no-list).
 */
[[nodiscard]] ResponseClassification classifyModelListResponse(const http::HttpResponse& response);

/// scheme://host[:port] of an absolute http(s) Location that parses cleanly as an address (no userinfo, query, fragment,
/// backslash, percent ...); nothing otherwise. Never returns the path of the value.
[[nodiscard]] std::optional<std::string> sanitisedRedirectOrigin(const http::HttpResponse& response);

} // namespace ai::backend::detail
