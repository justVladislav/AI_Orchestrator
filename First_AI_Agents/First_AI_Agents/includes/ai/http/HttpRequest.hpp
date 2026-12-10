#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>

namespace ai::http {

/**
 * @brief Which resolved peer addresses a request is allowed to connect to.
 *
 * Unrestricted is the historical behaviour of every existing caller.
 * LoopbackOnly is a strict transport guarantee: only the exact addresses
 * 127.0.0.1 and ::1 may receive a socket, and no proxy is used. It is selected
 * by the caller's code, never by data from a catalog, a list or the UI.
 */
enum class ConnectPolicy {
    Unrestricted,
    LoopbackOnly,
};

/**
 * @brief Provider-neutral HTTP request description.
 *
 * Providers fill this structure after translating their domain request into an
 * API call. Keeping it simple avoids leaking transport-library types into
 * provider code.
 */
struct HttpRequest {
    /// Absolute URL including scheme, host, path, and optional query string.
    std::string url;

    /// HTTP verb. Empty values are treated as GET by HttpClient.
    std::string method {"GET"};

    /// Header map already formatted as logical name/value pairs.
    std::unordered_map<std::string, std::string> headers;

    /// Raw request body. Providers are responsible for JSON serialization.
    std::string body;

    /// Optional limit for DNS/TCP/TLS connection establishment.
    std::optional<std::chrono::milliseconds> connectTimeout;

    /// Optional limit for the complete non-streaming HTTP request.
    std::optional<std::chrono::milliseconds> totalTimeout;

    /// When true, do not install a total request deadline. The independent
    /// connect timeout still applies.
    bool disableTotalTimeout {false};

    /// Optional callback checked by libcurl while the transfer is active.
    std::function<bool()> cancellationRequested;

    // The fields below were added after the layout above and are deliberately last, so that every existing
    // initialisation keeps its meaning and every default preserves the previous behaviour.

    /// Peer-address policy checked before a socket is created. LoopbackOnly also disables any proxy, whatever
    /// useEnvironmentProxy says, because a proxy would move the real peer away from the checked address.
    ConnectPolicy connectPolicy {ConnectPolicy::Unrestricted};

    /// When false the transport ignores proxy settings from the environment (explicit empty PROXY, NOPROXY="*").
    /// If that cannot be configured the request is refused before any network activity.
    bool useEnvironmentProxy {true};

    /// When false the logical send performs exactly one transport attempt: no backoff and no retry, neither after
    /// a transport error nor after HTTP 429/5xx.
    bool allowRetry {true};

    /// Upper bound on the response BODY payload bytes kept for one transport attempt. Empty (the default) means the
    /// historical behaviour: no limit. 0 allows an empty body and refuses the first body byte. It counts the bytes
    /// handed to the body callback (not headers, not wire framing, not memory capacity) and is checked before a
    /// portion is added. Exceeding it aborts the transfer with TransportFailure::ResponseTooLarge, which is never
    /// retried. Callers opt in explicitly; nothing applies it globally.
    std::optional<std::size_t> maxResponseBytes;
};

} // namespace ai::http
