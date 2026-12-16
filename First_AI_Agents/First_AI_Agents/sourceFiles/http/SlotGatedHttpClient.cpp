#include "ai/http/SlotGatedHttpClient.hpp"

#include <utility>

namespace ai::http {

namespace {

// A response that proves the inner transport was never entered. Everything except the typed cause, the text and the claim stays at its
// default (no status, no body, no headers, no native code, zero attempts), which is what provesNotDispatched() demands.
HttpResponse notDispatched(TransportFailure cause, const char* text)
{
    HttpResponse response;
    response.errorMessage = text;
    response.transportFailure = cause;
    response.neverAttempted = true;
    return response;
}

bool cancelRequested(const HttpRequest& request) noexcept
{
    if (!request.cancellationRequested) return false;
    try {
        return request.cancellationRequested();
    } catch (...) {
        return true;   // a broken probe is read as "stop", like in the transport; nothing has been sent yet
    }
}

} // namespace

SlotGatedHttpClient::SlotGatedHttpClient(
    std::shared_ptr<IHttpClient> inner, std::shared_ptr<RequestSlotRegistry> registry, std::string resourceKey)
    : inner_(std::move(inner))
    , registry_(std::move(registry))
    , resourceKey_(std::move(resourceKey))
{
}

std::shared_ptr<IHttpClient> SlotGatedHttpClient::borrow(IHttpClient& transport)
{
    return std::shared_ptr<IHttpClient>(&transport, [](IHttpClient*) {});
}

HttpResponse SlotGatedHttpClient::send(const HttpRequest& request)
{
    if (!inner_ || !registry_) {
        return notDispatched(TransportFailure::Other, "The local request queue is not configured");
    }
    RequestSlotRegistry::Acquired acquired = registry_->acquire(resourceKey_, request.cancellationRequested);
    switch (acquired.status) {
    case RequestSlotRegistry::AcquireStatus::Cancelled:
        return notDispatched(TransportFailure::Cancelled, "The request was cancelled before it was sent");
    case RequestSlotRegistry::AcquireStatus::PolicyUnavailable:
        return notDispatched(TransportFailure::Other, "The local request queue is not available");
    case RequestSlotRegistry::AcquireStatus::Acquired:
        break;
    }
    // the last look before the inner transport: a cancel that arrived while the slot was being granted sends nothing
    if (cancelRequested(request)) {
        return notDispatched(TransportFailure::Cancelled, "The request was cancelled before it was sent");
    }
    // From here the request is the inner transport's: whatever it returns or throws is passed on unchanged, and the lease (held by
    // `acquired`) is returned when this function ends, whatever the way.
    return inner_->send(request);
}

} // namespace ai::http
