#include "ai/http/HttpRetryPolicy.hpp"

namespace ai::http {

bool isRetryableResponse(const HttpResponse& response)
{
    // A refusal by the transport's own connect policy is deterministic: repeating it can only repeat the refusal.
    if (response.transportFailure == TransportFailure::RefusedByPolicy)
        return false;

    // An over-limit body or a failure of the transport's own receive code is deterministic for the same request.
    if (response.transportFailure == TransportFailure::ResponseTooLarge
        || response.transportFailure == TransportFailure::CallbackFailed)
        return false;

    if (response.hasTransportError())
        return true;

    return response.statusCode == 429
        || (response.statusCode >= 500 && response.statusCode < 600);
}

HttpResponse sendWithRetry(
    const HttpRequest& request,
    const std::function<HttpResponse()>& sendOnce,
    const std::function<void(std::chrono::milliseconds)>& sleepFn,
    int maxAttempts,
    std::chrono::milliseconds baseDelay,
    const RetryVeto& retryVeto)
{
    // Counters of the whole logical send: every call of sendOnce is one transport attempt (a refused setup counts
    // too); socket-open counters reported by each attempt are summed so the final response describes all of them.
    int transportAttempts = 0;
    int connectAttempts = 0;
    int blockedConnectAttempts = 0;
    const auto attemptOnce = [&]() {
        HttpResponse attempt = sendOnce();
        ++transportAttempts;
        connectAttempts += attempt.connectAttempts;
        blockedConnectAttempts += attempt.blockedConnectAttempts;
        return attempt;
    };

    // allowRetry=false means exactly one attempt: no backoff, no second send, after a transport error or 429/5xx.
    const int attemptLimit = request.allowRetry ? maxAttempts : 1;

    HttpResponse response = attemptOnce();

    // The veto is consulted on EVERY received response, before the next sendOnce: a durable refusal ends the loop
    // with that very response (no wait, no further send); everything else keeps the unchanged retry rules.
    for (int attempt = 1; attempt < attemptLimit && isRetryableResponse(response)
             && !(retryVeto && retryVeto(response)); ++attempt) {
        if (request.cancellationRequested && request.cancellationRequested())
            break;

        sleepFn(baseDelay * attempt);

        if (request.cancellationRequested && request.cancellationRequested())
            break;

        response = attemptOnce();
    }

    response.transportAttempts = transportAttempts;
    response.connectAttempts = connectAttempts;
    response.blockedConnectAttempts = blockedConnectAttempts;
    return response;
}

} // namespace ai::http
