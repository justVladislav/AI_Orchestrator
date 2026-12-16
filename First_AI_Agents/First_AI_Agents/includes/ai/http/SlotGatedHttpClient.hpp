#pragma once

#include "ai/http/IHttpClient.hpp"
#include "ai/http/RequestSlotRegistry.hpp"

#include <memory>
#include <string>

namespace ai::http {

/**
 * P2-1: an IHttpClient that sends ONE request only while it holds a slot of its resource in a shared RequestSlotRegistry.
 *
 * The lease covers exactly one inner.send() call: it is taken before it, returned by RAII after it (a normal answer, a transport
 * error, a cancellation in flight, an exception), and never kept across the caller's own work. The inner transport's timeouts therefore
 * start after the slot was granted. The wait itself is the registry's FIFO wait; the request's cancellationRequested callback is the
 * only way out of it.
 *
 * What the caller can rely on when this class did NOT call the inner transport (a cancelled wait, an unavailable policy):
 * HttpResponse::provesNotDispatched() is true - an error text, a typed cause (Cancelled; or Other for an unavailable policy), no
 * status/body/headers, no native code, zero attempts, neverAttempted = true. Once inner.send() was entered, nothing here ever claims
 * "not sent": an exception is rethrown, an answer is returned exactly as the inner transport produced it.
 *
 * No retry, no second send, no thread, no static state. The inner transport and the registry are shared (shared_ptr); a caller that has
 * only a borrowed transport wraps it with borrow() for the length of its own synchronous call.
 */
class SlotGatedHttpClient final : public IHttpClient {
public:
    SlotGatedHttpClient(
        std::shared_ptr<IHttpClient> inner,
        std::shared_ptr<RequestSlotRegistry> registry,
        std::string resourceKey);

    HttpResponse send(const HttpRequest& request) override;

    /// A non-owning shared_ptr to a transport that outlives the wrapper (a stack object of one synchronous call).
    [[nodiscard]] static std::shared_ptr<IHttpClient> borrow(IHttpClient& transport);

private:
    std::shared_ptr<IHttpClient> inner_;
    std::shared_ptr<RequestSlotRegistry> registry_;
    std::string resourceKey_;
};

} // namespace ai::http
