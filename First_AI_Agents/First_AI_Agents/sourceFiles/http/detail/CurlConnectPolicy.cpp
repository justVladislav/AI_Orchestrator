#include "CurlConnectPolicy.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <curl/curl.h>

#include <cstddef>
#include <cstring>

namespace ai::http::detail {

namespace {

// ---- test-seam storage (thread-local: a seam set by a test thread never affects another thread) ----------------

struct SetupFailureSeam {
    bool active {false};
    SetupStep step {SetupStep::OpenSocketFunction};
};

thread_local SetupFailureSeam tlsSetupFailure;
thread_local std::optional<std::string> tlsResolveEntry;
thread_local bool tlsSocketCreateFailure = false;

struct Ledger {
    std::atomic<long> performCalls {0};
    std::atomic<long> socketsOpened {0};
    std::atomic<long> socketsClosed {0};
};

Ledger& ledger() noexcept
{
    static Ledger instance;
    return instance;
}

// ---- socket callbacks --------------------------------------------------------------------------------------------
// C callbacks: no allocation, no exception, no string building. Detailed text is built by the caller after perform.

curl_socket_t openSocketCallback(void* clientp, curlsocktype purpose, curl_sockaddr* address) noexcept
{
    auto* state = static_cast<ConnectGuardState*>(clientp);
    if (state == nullptr || address == nullptr) {
        return CURL_SOCKET_BAD;
    }

    // Only an ordinary outgoing connection to an allowed resolved address may get a socket.
    if (purpose != CURLSOCKTYPE_IPCXN
        || !isAllowedLoopbackSockaddr(&address->addr, static_cast<std::size_t>(address->addrlen))) {
        state->blockedOpens.fetch_add(1, std::memory_order_relaxed);
        return CURL_SOCKET_BAD;
    }

    state->allowedOpens.fetch_add(1, std::memory_order_relaxed);
    if (state->injectSocketCreateFailure) {
        state->socketCreateFailures.fetch_add(1, std::memory_order_relaxed);
        return CURL_SOCKET_BAD;
    }

    const curl_socket_t created = ::socket(address->family, address->socktype, address->protocol);
    if (created == CURL_SOCKET_BAD) {
        state->socketCreateFailures.fetch_add(1, std::memory_order_relaxed);
        return CURL_SOCKET_BAD;
    }

    // From here libcurl owns the socket; the close callback below is the single place that closes it.
    ledger().socketsOpened.fetch_add(1, std::memory_order_relaxed);
    return created;
}

int closeSocketCallback(void* clientp, curl_socket_t item) noexcept
{
    auto* state = static_cast<ConnectGuardState*>(clientp);
    if (state != nullptr) {
        state->closes.fetch_add(1, std::memory_order_relaxed);
    }
    ledger().socketsClosed.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
    return ::closesocket(item) == 0 ? 0 : 1;
#else
    return ::close(item) == 0 ? 0 : 1;
#endif
}

bool setupFailureInjected(SetupStep step) noexcept
{
    return tlsSetupFailure.active && tlsSetupFailure.step == step;
}

template <typename Value>
bool setRequired(void* handle, SetupStep step, CURLoption option, Value value) noexcept
{
    if (setupFailureInjected(step)) {
        return false;
    }
    return curl_easy_setopt(handle, option, value) == CURLE_OK;
}

} // namespace

const char* setupStepName(SetupStep step) noexcept
{
    switch (step) {
    case SetupStep::OpenSocketFunction: return "open-socket callback";
    case SetupStep::OpenSocketData: return "open-socket state";
    case SetupStep::CloseSocketFunction: return "close-socket callback";
    case SetupStep::CloseSocketData: return "close-socket state";
    case SetupStep::Proxy: return "proxy switch";
    case SetupStep::NoProxy: return "no-proxy switch";
    }
    return "unknown step";
}

bool isAllowedLoopbackSockaddr(const void* address, std::size_t length) noexcept
{
    if (address == nullptr) {
        return false;
    }

    constexpr std::size_t familyEnd = offsetof(sockaddr, sa_family) + sizeof(sockaddr::sa_family);
    if (length < familyEnd) {
        return false;
    }

    decltype(sockaddr::sa_family) family {};
    std::memcpy(&family, static_cast<const unsigned char*>(address) + offsetof(sockaddr, sa_family), sizeof(family));

    if (family == AF_INET) {
        if (length != sizeof(sockaddr_in)) {
            return false;
        }
        sockaddr_in in4 {};
        std::memcpy(&in4, address, sizeof(in4));
        static constexpr unsigned char kLoopback4[4] = {127, 0, 0, 1};
        return std::memcmp(&in4.sin_addr, kLoopback4, sizeof(kLoopback4)) == 0;
    }

    if (family == AF_INET6) {
        if (length != sizeof(sockaddr_in6)) {
            return false;
        }
        sockaddr_in6 in6 {};
        std::memcpy(&in6, address, sizeof(in6));
        static constexpr unsigned char kLoopback6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        return std::memcmp(&in6.sin6_addr, kLoopback6, sizeof(kLoopback6)) == 0;
    }

    return false;
}

TransportFailure classifyCurlCode(int curlCode) noexcept
{
    switch (static_cast<CURLcode>(curlCode)) {
    case CURLE_OK:
        return TransportFailure::None;
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
        return TransportFailure::NameNotResolved;
    case CURLE_COULDNT_CONNECT:
        return TransportFailure::ConnectFailed;
    case CURLE_OPERATION_TIMEDOUT:
        return TransportFailure::TimedOut;
    case CURLE_ABORTED_BY_CALLBACK:
        return TransportFailure::Cancelled;
    case CURLE_PARTIAL_FILE:
        return TransportFailure::BodyIncomplete;
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_ENGINE_NOTFOUND:
    case CURLE_SSL_ENGINE_SETFAILED:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CIPHER:
    case CURLE_SSL_ENGINE_INITFAILED:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_SHUTDOWN_FAILED:
    case CURLE_SSL_CRL_BADFILE:
    case CURLE_SSL_ISSUER_ERROR:
    case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
    case CURLE_SSL_INVALIDCERTSTATUS:
        return TransportFailure::TlsFailed;
    default:
        return TransportFailure::Other;
    }
}

std::optional<SetupStep> installLoopbackGuard(void* easyHandle, ConnectGuardState& state) noexcept
{
    state.injectSocketCreateFailure = tlsSocketCreateFailure;

    if (!setRequired(easyHandle, SetupStep::OpenSocketData, CURLOPT_OPENSOCKETDATA, static_cast<void*>(&state))) {
        return SetupStep::OpenSocketData;
    }
    if (!setRequired(easyHandle, SetupStep::CloseSocketData, CURLOPT_CLOSESOCKETDATA, static_cast<void*>(&state))) {
        return SetupStep::CloseSocketData;
    }
    if (!setRequired(easyHandle, SetupStep::CloseSocketFunction, CURLOPT_CLOSESOCKETFUNCTION, &closeSocketCallback)) {
        return SetupStep::CloseSocketFunction;
    }
    // Installed last: a handle never has the open callback without its state and close counterpart.
    if (!setRequired(easyHandle, SetupStep::OpenSocketFunction, CURLOPT_OPENSOCKETFUNCTION, &openSocketCallback)) {
        return SetupStep::OpenSocketFunction;
    }
    return std::nullopt;
}

std::optional<SetupStep> disableEnvironmentProxy(void* easyHandle) noexcept
{
    if (!setRequired(easyHandle, SetupStep::Proxy, CURLOPT_PROXY, "")) {
        return SetupStep::Proxy;
    }
    if (!setRequired(easyHandle, SetupStep::NoProxy, CURLOPT_NOPROXY, "*")) {
        return SetupStep::NoProxy;
    }
    return std::nullopt;
}

// ---- test seams ----------------------------------------------------------------------------------------------------

ScopedSetupFailure::ScopedSetupFailure(SetupStep step) noexcept
    : hadPrevious_(tlsSetupFailure.active)
    , previous_(tlsSetupFailure.step)
{
    tlsSetupFailure.active = true;
    tlsSetupFailure.step = step;
}

ScopedSetupFailure::~ScopedSetupFailure()
{
    tlsSetupFailure.active = hadPrevious_;
    tlsSetupFailure.step = previous_;
}

ScopedResolveOverride::ScopedResolveOverride(std::string host, unsigned short port, std::string addresses)
    : previous_(tlsResolveEntry)
{
    tlsResolveEntry = host + ":" + std::to_string(port) + ":" + addresses;
}

ScopedResolveOverride::~ScopedResolveOverride()
{
    tlsResolveEntry = previous_;
}

ScopedSocketCreateFailure::ScopedSocketCreateFailure() noexcept
    : previous_(tlsSocketCreateFailure)
{
    tlsSocketCreateFailure = true;
}

ScopedSocketCreateFailure::~ScopedSocketCreateFailure()
{
    tlsSocketCreateFailure = previous_;
}

std::optional<std::string> currentResolveEntry()
{
    return tlsResolveEntry;
}

bool socketCreateFailureRequested() noexcept
{
    return tlsSocketCreateFailure;
}

void notePerformCall() noexcept
{
    ledger().performCalls.fetch_add(1, std::memory_order_relaxed);
}

long performCallCount() noexcept
{
    return ledger().performCalls.load(std::memory_order_relaxed);
}

long socketsOpenedByGuard() noexcept
{
    return ledger().socketsOpened.load(std::memory_order_relaxed);
}

long socketsClosedByGuard() noexcept
{
    return ledger().socketsClosed.load(std::memory_order_relaxed);
}

} // namespace ai::http::detail
