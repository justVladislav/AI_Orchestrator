#include "ModelDiscoveryResponse.hpp"

#include "ai/application/providers/OpenAiModelListParser.hpp"
#include "ai/application/providers/ProviderEndpoint.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <utility>

namespace ai::backend::detail {

namespace {

using application::ProtocolVerdict;
using application::Reachability;
using http::TransportFailure;

bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// Every value is mapped explicitly (no numeric cast), so a new transport value cannot slip through unnoticed.
application::TransportCause causeOf(TransportFailure failure) noexcept
{
    using application::TransportCause;
    switch (failure) {
    case TransportFailure::None: return TransportCause::None;
    case TransportFailure::ConnectFailed: return TransportCause::ConnectFailed;
    case TransportFailure::TimedOut: return TransportCause::TimedOut;
    case TransportFailure::NameNotResolved: return TransportCause::NameNotResolved;
    case TransportFailure::TlsFailed: return TransportCause::TlsFailed;
    case TransportFailure::Cancelled: return TransportCause::Cancelled;
    case TransportFailure::ResponseTooLarge: return TransportCause::ResponseTooLarge;
    case TransportFailure::RefusedByPolicy: return TransportCause::RefusedByPolicy;
    case TransportFailure::Other: return TransportCause::Other;
    case TransportFailure::BodyIncomplete: return TransportCause::BodyIncomplete;
    case TransportFailure::CallbackFailed: return TransportCause::CallbackFailed;
    }
    return TransportCause::Other;   // an unknown future value is not "no failure"
}

void copyTransportFacts(const http::HttpResponse& response, ResponseClassification& out)
{
    out.transportCause = causeOf(response.transportFailure);
    out.httpStatus = response.statusCode;
    out.transportAttempts = response.transportAttempts;
    out.connectAttempts = response.connectAttempts;
    out.blockedConnectAttempts = response.blockedConnectAttempts;
    out.nativeCurlCode = response.nativeCurlCode;
}

} // namespace

std::optional<std::string> sanitisedRedirectOrigin(const http::HttpResponse& response)
{
    for (const auto& [name, value] : response.headers) {
        if (!equalsIgnoreCaseAscii(name, "location")) {
            continue;
        }
        // Syntax only: an absolute http(s) address with no userinfo, query, fragment, backslash or percent. A relative or
        // unsupported value is simply not shown. Only the origin of a clean value is kept, never its path.
        const application::EndpointSyntaxResult parsed = application::parseEndpointSyntax(value);
        if (parsed.problem != application::AddressProblem::None || !parsed.endpoint) {
            return std::nullopt;
        }
        return application::originOf(*parsed.endpoint);
    }
    return std::nullopt;
}

ResponseClassification classifyModelListResponse(const http::HttpResponse& response)
{
    ResponseClassification out;
    copyTransportFacts(response, out);

    // 1. A transport-level failure of any kind: nothing of the body is ever used.
    const bool typedFailure = response.transportFailure != TransportFailure::None;
    const bool anyError = typedFailure || !response.errorMessage.empty();
    const bool noResponse = !anyError && response.statusCode == 0;
    if (anyError || noResponse) {
        switch (response.transportFailure) {
        case TransportFailure::ConnectFailed: out.reachability = Reachability::ConnectFailed; break;
        case TransportFailure::TimedOut: out.reachability = Reachability::TimedOut; break;
        case TransportFailure::NameNotResolved: out.reachability = Reachability::NameNotResolved; break;
        case TransportFailure::TlsFailed: out.reachability = Reachability::TlsFailed; break;
        case TransportFailure::Cancelled: out.reachability = Reachability::Cancelled; break;
        case TransportFailure::ResponseTooLarge: out.reachability = Reachability::ResponseTooLarge; break;
        case TransportFailure::RefusedByPolicy: out.reachability = Reachability::RefusedByPolicy; break;
        case TransportFailure::BodyIncomplete:
            out.reachability = Reachability::Reachable;   // the server did answer; the transfer was cut
            out.verdict = ProtocolVerdict::BodyIncomplete;
            break;
        case TransportFailure::Other:
        case TransportFailure::CallbackFailed:
        case TransportFailure::None:   // an error text without a typed cause, or neither a status nor an error
            out.reachability = Reachability::TransportFailed;
            break;
        }
        return out;
    }

    // From here on the transfer completed with a real HTTP status: the payload size is known.
    out.bodyBytes = response.body.size();
    const int status = response.statusCode;

    // 2. Statuses other than 200: the body is not parsed (it may be an error page and says nothing about the list).
    if (status >= 300 && status < 400) {
        out.reachability = Reachability::RedirectNotFollowed;
        out.redirectOrigin = sanitisedRedirectOrigin(response);
        return out;
    }
    if (status != 200) {
        out.reachability = Reachability::Reachable;
        if (status == 401) {
            out.verdict = ProtocolVerdict::Unauthorized;
        } else if (status == 403) {
            out.verdict = ProtocolVerdict::Forbidden;
        } else if (status == 404) {
            out.verdict = ProtocolVerdict::RouteNotFound;
        } else if (status >= 500 && status < 600) {
            out.verdict = ProtocolVerdict::ServerError;
        } else {
            out.verdict = ProtocolVerdict::UnexpectedStatus;   // 1xx, 201, 204, other 2xx and 4xx, anything unusual
        }
        return out;
    }

    // 3. HTTP 200 and a completely received body: the parser decides, its list rules are not repeated here.
    application::ParsedModelList parsed = application::OpenAiModelListParser::parse(response.body);
    switch (parsed.status) {
    case application::ModelListParseStatus::ModelListOk:
        out.reachability = Reachability::Reachable;
        out.verdict = ProtocolVerdict::ModelListOk;
        out.list = std::move(parsed);
        break;
    case application::ModelListParseStatus::NotJson:
        out.reachability = Reachability::Reachable;
        out.verdict = ProtocolVerdict::NotJson;
        break;
    case application::ModelListParseStatus::UnexpectedShape:
        out.reachability = Reachability::Reachable;
        out.verdict = ProtocolVerdict::UnexpectedShape;
        break;
    case application::ModelListParseStatus::ParseLimitReached:
        out.reachability = Reachability::Reachable;
        out.verdict = ProtocolVerdict::ParseLimitReached;
        break;
    case application::ModelListParseStatus::BodyTooLarge:
        // Our own check of a complete body that the transport limit should already have refused.
        out.reachability = Reachability::ResponseTooLarge;
        break;
    case application::ModelListParseStatus::NotParsed:
        // Not reachable through the parser; never publish anything on an unknown status.
        out.reachability = Reachability::TransportFailed;
        break;
    }
    return out;
}

} // namespace ai::backend::detail
