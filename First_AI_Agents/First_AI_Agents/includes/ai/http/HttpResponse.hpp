#pragma once

#include <optional>
#include <string>
#include <unordered_map>

namespace ai::http {

/**
 * @brief Why a request ended without an HTTP response. None for every received response.
 *
 * ConnectFailed covers both a refused connection and an unreachable host (libcurl reports one code for both).
 * RefusedByPolicy means the transport itself declined the request: either a mandatory restriction could not be
 * installed (nothing was sent) or every candidate address was refused by the connect policy. It is decided from
 * the transport's own state, never from the libcurl code alone.
 *
 * ResponseTooLarge: the body would have exceeded HttpRequest::maxResponseBytes; it is decided by the receiver's own
 * evidence, never from CURLE_WRITE_ERROR alone. BodyIncomplete: libcurl reported a partial transfer (the body ended
 * before the framing said it would). CallbackFailed: the transport's own receive code failed (arithmetic, allocation,
 * capture). ResponseTooLarge and CallbackFailed are terminal: they are never retried. New values are appended so the
 * earlier ones keep their numbers.
 */
enum class TransportFailure {
    None,
    ConnectFailed,
    TimedOut,
    NameNotResolved,
    TlsFailed,
    Cancelled,
    ResponseTooLarge,
    RefusedByPolicy,
    Other,
    BodyIncomplete,
    CallbackFailed,
};

/**
 * @brief Normalized HTTP response returned by IHttpClient implementations.
 *
 * A response can fail in two different ways: the transport can fail before an
 * HTTP response exists, or the server can return a non-2xx status code. The
 * separate helpers below keep provider code explicit about those cases.
 */
struct HttpResponse {
    /// HTTP status code, or 0 when no server response was received. For a request with maxResponseBytes the status
    /// that libcurl actually received is kept even when receiving the body then failed (so HTTP 200 can accompany a
    /// transport error: check hasTransportError()/isSuccess(), not the status alone). Without maxResponseBytes a
    /// transport error keeps the historical projection: status 0, no headers.
    int statusCode {0};

    /// Raw response body. Providers parse it according to their own API schema. Always empty when the transfer
    /// failed: a partial body is never published.
    std::string body;

    /// Response headers captured by the transport layer (kept on a receive error only for maxResponseBytes requests).
    std::unordered_map<std::string, std::string> headers;

    /// Transport error text. Empty means the transfer completed (any HTTP status). Non-empty for every transport or
    /// receive error, including one that happened after an HTTP status had arrived.
    std::string errorMessage;

    // The fields below were added after the layout above and are deliberately last, so positional
    // initialisation {status, body, headers, errorMessage} keeps working.

    /// Typed cause of a transport failure; None when a response was received.
    TransportFailure transportFailure {TransportFailure::None};

    /// The libcurl result code when libcurl actually returned one (0 after a completed transfer). Empty when the
    /// request was stopped before libcurl was asked to perform it. The type does not depend on curl.h.
    std::optional<int> nativeCurlCode;

    /// Calls of the single-attempt sender made for this logical send (a refused setup counts as one). It is not
    /// the number of HTTP requests that reached a server. Filled by sendWithRetry / HttpClient::send.
    int transportAttempts {0};

    /// Socket opens that the connect policy allowed, summed over every attempt of the logical send. For
    /// `localhost` one HTTP request can open IPv4 and IPv6 sockets, so this is not a retry count.
    int connectAttempts {0};

    /// Resolved addresses the connect policy refused before any socket existed, summed over every attempt.
    int blockedConnectAttempts {0};

    /// P2-1: set ONLY by a decorator that stopped the request BEFORE it called the inner transport (a queue wait that was cancelled, or a
    /// request queue whose policy is not available). It is a claim of the decorator, not of libcurl: nothing was handed to any transport.
    /// Default false; a real transport never sets it. A reader must use provesNotDispatched(), never this flag alone.
    bool neverAttempted {false};

    /**
     * @brief Returns true only for completed transport and HTTP 2xx status.
     */
    [[nodiscard]] bool isSuccess() const noexcept
    {
        return !hasTransportError() && statusCode >= 200 && statusCode < 300;
    }

    /**
     * @brief true only when the response PROVES that the request never reached any transport: the neverAttempted claim together with a
     * consistent empty transport failure (an error text and a typed cause, no HTTP status, body, headers, native libcurl code, transport
     * attempt, connect attempt or blocked address). Any contradicting field makes the claim void: a request that may have been sent is
     * never reported as not sent because of a flag.
     */
    [[nodiscard]] bool provesNotDispatched() const noexcept
    {
        return neverAttempted && !errorMessage.empty() && transportFailure != TransportFailure::None && statusCode == 0 && body.empty()
            && headers.empty() && !nativeCurlCode.has_value() && transportAttempts == 0 && connectAttempts == 0 && blockedConnectAttempts == 0;
    }

    /**
     * @brief Returns true when the request failed before receiving HTTP status.
     */
    [[nodiscard]] bool hasTransportError() const noexcept
    {
        return !errorMessage.empty();
    }
};

} // namespace ai::http
