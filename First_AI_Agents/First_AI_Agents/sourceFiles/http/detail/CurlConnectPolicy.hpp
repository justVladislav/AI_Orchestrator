#pragma once

// Private implementation detail of HttpClient (not installed, not part of includes/): the connect-policy guard that
// refuses a resolved peer address before libcurl creates a socket, the proxy switch, the mapping from a libcurl
// result to a TransportFailure, and a few narrow test seams. Nothing here includes curl.h or a socket header, so the
// types may be used from tests without leaking transport-library types.

#include "ai/http/HttpResponse.hpp"

#include <atomic>
#include <cstddef>
#include <optional>
#include <string>

namespace ai::http::detail {

/// A transport option that must be installed for a restriction to hold. A failure of any of them refuses the request.
enum class SetupStep {
    OpenSocketFunction,
    OpenSocketData,
    CloseSocketFunction,
    CloseSocketData,
    Proxy,
    NoProxy,
};

inline constexpr int kSetupStepCount = 6;

[[nodiscard]] const char* setupStepName(SetupStep step) noexcept;

/// True only for a binary socket address that is exactly IPv4 127.0.0.1 or IPv6 ::1 with the exact structure size of
/// its family. Everything else is refused: other loopback addresses (127.0.0.2), IPv4-mapped ::ffff:127.0.0.1,
/// private/link-local/documentation ranges, unknown families, a null pointer, a short or oversized length.
[[nodiscard]] bool isAllowedLoopbackSockaddr(const void* address, std::size_t length) noexcept;

/// Maps a libcurl result (CURLcode as int) to a TransportFailure. CURLE_OK is None. This is NOT used to decide
/// RefusedByPolicy: libcurl reports a refused callback with the same code as a refused connection.
[[nodiscard]] TransportFailure classifyCurlCode(int curlCode) noexcept;

/// Counters written by the socket callbacks of one easy handle. It must outlive the handle (declare it before the
/// handle): the close callback can still run during curl_easy_cleanup. The callbacks never allocate and never throw.
class ConnectGuardState {
public:
    std::atomic<int> allowedOpens {0};
    std::atomic<int> blockedOpens {0};
    std::atomic<int> socketCreateFailures {0};
    std::atomic<int> closes {0};

    /// Copied from the test seam when the guard is installed; makes ::socket "fail" after an allowed address.
    bool injectSocketCreateFailure {false};
};

/// Installs the open/close socket callbacks on an easy handle (CURL*). Returns the first step that failed, or nothing.
[[nodiscard]] std::optional<SetupStep> installLoopbackGuard(void* easyHandle, ConnectGuardState& state) noexcept;

/// Disables proxy use: PROXY="" and NOPROXY="*". Returns the first step that failed, or nothing.
[[nodiscard]] std::optional<SetupStep> disableEnvironmentProxy(void* easyHandle) noexcept;

// ---- test seams -------------------------------------------------------------------------------------------------
// Narrow, thread-local, RAII-scoped. They exist so the product composition can be exercised against its own
// loopback fixtures. They are reachable only from code that includes this private header: no request field, catalog
// value or UI value can reach them, and the mandatory guard stays installed whatever they do.

/// While alive, every required setopt for `step` on this thread reports failure (the real option is not applied).
class ScopedSetupFailure {
public:
    explicit ScopedSetupFailure(SetupStep step) noexcept;
    ~ScopedSetupFailure();
    ScopedSetupFailure(const ScopedSetupFailure&) = delete;
    ScopedSetupFailure& operator=(const ScopedSetupFailure&) = delete;

private:
    bool hadPrevious_;
    SetupStep previous_;
};

/// While alive, requests sent from this thread get CURLOPT_RESOLVE "host:port:addresses" (addresses may be a comma
/// separated list). The URL and the string filters still see the original host name.
class ScopedResolveOverride {
public:
    ScopedResolveOverride(std::string host, unsigned short port, std::string addresses);
    ~ScopedResolveOverride();
    ScopedResolveOverride(const ScopedResolveOverride&) = delete;
    ScopedResolveOverride& operator=(const ScopedResolveOverride&) = delete;

private:
    std::optional<std::string> previous_;
};

/// While alive, an allowed address on this thread gets a native socket-creation failure instead of a socket.
class ScopedSocketCreateFailure {
public:
    ScopedSocketCreateFailure() noexcept;
    ~ScopedSocketCreateFailure();
    ScopedSocketCreateFailure(const ScopedSocketCreateFailure&) = delete;
    ScopedSocketCreateFailure& operator=(const ScopedSocketCreateFailure&) = delete;

private:
    bool previous_;
};

/// Read by HttpClient while it builds an attempt.
[[nodiscard]] std::optional<std::string> currentResolveEntry();
[[nodiscard]] bool socketCreateFailureRequested() noexcept;

/// Process-wide counters for tests: calls of curl_easy_perform made by HttpClient, and sockets opened/closed by the
/// guard callbacks (equal once every handle is cleaned up, so a difference means a leaked socket).
void notePerformCall() noexcept;
[[nodiscard]] long performCallCount() noexcept;
[[nodiscard]] long socketsOpenedByGuard() noexcept;
[[nodiscard]] long socketsClosedByGuard() noexcept;

} // namespace ai::http::detail
