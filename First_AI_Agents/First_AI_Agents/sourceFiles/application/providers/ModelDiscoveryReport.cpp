#include "ai/application/providers/ModelDiscoveryReport.hpp"

#include "ai/application/providers/OpenAiModelListParser.hpp"

namespace ai::application {

const char* reachabilityToken(Reachability value) noexcept
{
    switch (value) {
    case Reachability::Unknown: return "unknown";
    case Reachability::Reachable: return "reachable";
    case Reachability::ConnectFailed: return "connect-failed";
    case Reachability::TimedOut: return "timed-out";
    case Reachability::NameNotResolved: return "name-not-resolved";
    case Reachability::TlsFailed: return "tls-failed";
    case Reachability::RedirectNotFollowed: return "redirect-not-followed";
    case Reachability::Cancelled: return "cancelled";
    case Reachability::ResponseTooLarge: return "response-too-large";
    case Reachability::RefusedByPolicy: return "refused-by-policy";
    case Reachability::InvalidAddress: return "invalid-address";
    case Reachability::TransportFailed: return "transport-failed";
    }
    return "unknown";
}

const char* protocolVerdictToken(ProtocolVerdict value) noexcept
{
    switch (value) {
    case ProtocolVerdict::NotChecked: return "not-checked";
    case ProtocolVerdict::ModelListOk: return "model-list-ok";
    case ProtocolVerdict::Unauthorized: return "unauthorized";
    case ProtocolVerdict::Forbidden: return "forbidden";
    case ProtocolVerdict::RouteNotFound: return "route-not-found";
    case ProtocolVerdict::ServerError: return "server-error";
    case ProtocolVerdict::UnexpectedStatus: return "unexpected-status";
    case ProtocolVerdict::BodyIncomplete: return "body-incomplete";
    case ProtocolVerdict::NotJson: return "not-json";
    case ProtocolVerdict::UnexpectedShape: return "unexpected-shape";
    case ProtocolVerdict::ParseLimitReached: return "parse-limit-reached";
    }
    return "not-checked";
}

const char* transportCauseToken(TransportCause value) noexcept
{
    switch (value) {
    case TransportCause::None: return "none";
    case TransportCause::ConnectFailed: return "connect-failed";
    case TransportCause::TimedOut: return "timed-out";
    case TransportCause::NameNotResolved: return "name-not-resolved";
    case TransportCause::TlsFailed: return "tls-failed";
    case TransportCause::Cancelled: return "cancelled";
    case TransportCause::ResponseTooLarge: return "response-too-large";
    case TransportCause::RefusedByPolicy: return "refused-by-policy";
    case TransportCause::Other: return "other";
    case TransportCause::BodyIncomplete: return "body-incomplete";
    case TransportCause::CallbackFailed: return "callback-failed";
    }
    return "none";
}

const char* modelDiscoverySafeMessage(Reachability reachability, ProtocolVerdict verdict) noexcept
{
    // A verdict about the protocol is more specific than "reachable"; a transport-level value wins otherwise.
    switch (verdict) {
    case ProtocolVerdict::ModelListOk: return "The server returned a list of models.";
    case ProtocolVerdict::Unauthorized: return "The server answered, but refused the credentials (401).";
    case ProtocolVerdict::Forbidden: return "The server answered, but forbids the request (403).";
    case ProtocolVerdict::RouteNotFound: return "The server answered, but has no model list at this address (404).";
    case ProtocolVerdict::ServerError: return "The server answered with a server error.";
    case ProtocolVerdict::UnexpectedStatus: return "The server answered with an unexpected HTTP status.";
    case ProtocolVerdict::BodyIncomplete: return "The server's answer was cut off before it was complete.";
    case ProtocolVerdict::NotJson: return "The server's answer is not usable JSON.";
    case ProtocolVerdict::UnexpectedShape: return "The server's answer is not a model list in the expected form.";
    case ProtocolVerdict::ParseLimitReached: return "The server's answer exceeds a local reading limit.";
    case ProtocolVerdict::NotChecked: break;
    }
    switch (reachability) {
    case Reachability::Unknown: return "Nothing was checked.";
    case Reachability::Reachable: return "The server answered.";
    case Reachability::ConnectFailed: return "The server could not be reached.";
    case Reachability::TimedOut: return "The check ran out of time.";
    case Reachability::NameNotResolved: return "The host name could not be resolved.";
    case Reachability::TlsFailed: return "The secure connection could not be established.";
    case Reachability::RedirectNotFollowed: return "The server redirected the request; redirects are not followed.";
    case Reachability::Cancelled: return "The check was cancelled.";
    case Reachability::ResponseTooLarge: return "The server's answer is larger than the allowed size.";
    case Reachability::RefusedByPolicy: return "The address is not allowed for this check.";
    case Reachability::InvalidAddress: return "The stored address is not valid.";
    case Reachability::TransportFailed: return "The request failed before a complete answer was received.";
    }
    return "Nothing was checked.";
}

ModelPresence modelPresenceInReport(const ModelDiscoveryReport& report, std::string_view apiModelId)
{
    return OpenAiModelListParser::modelPresence(report.list, apiModelId);
}

} // namespace ai::application
