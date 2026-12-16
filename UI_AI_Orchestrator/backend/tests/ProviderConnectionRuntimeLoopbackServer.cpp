// L1-5d loopback stand: see the header for the contract. Winsock only; no Qt, no product code.

#ifdef _WIN32

#include "ProviderConnectionRuntimeLoopbackServer.hpp"

#include "HttpPolicyLoopbackServer.hpp"   // first Winsock include: winsock2.h before windows.h; WinsockSession, bindLoopbackSocket

#include <algorithm>
#include <cctype>
#include <chrono>
#include <exception>
#include <stdexcept>
#include <mutex>
#include <thread>

namespace ai::testing::slow {

long long steadyMs()
{
    static const auto epoch = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - epoch).count();
}

namespace {

using Clock = std::chrono::steady_clock;
constexpr int kSliceMs = 50;   // every wait is at most this long and also looks at the stop flag

bool isClientGoneError(int error)
{
    return error == WSAECONNRESET || error == WSAECONNABORTED || error == WSAESHUTDOWN || error == WSAENOTCONN;
}

// Owns an accepted socket from the moment of the accept: shutdown + close on EVERY exit (normal return, early return, exception), in the
// thread that uses it. Never closes twice.
class SocketGuard {
public:
    explicit SocketGuard(SOCKET socket) noexcept : socket_(socket) {}
    ~SocketGuard()
    {
        if (socket_ != INVALID_SOCKET) {
            ::shutdown(socket_, SD_BOTH);
            ::closesocket(socket_);
        }
    }
    SocketGuard(const SocketGuard&) = delete;
    SocketGuard& operator=(const SocketGuard&) = delete;
    [[nodiscard]] SOCKET get() const noexcept { return socket_; }

private:
    SOCKET socket_;
};

std::string lower(std::string text)
{
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

}  // namespace

struct SlowLoopbackServer::Impl {
    explicit Impl(ServerOptions opts) : options(std::move(opts)) {}

    ServerOptions options;
    WinsockSession winsock;
    SOCKET listener = INVALID_SOCKET;
    unsigned short port = 0;
    bool ready = false;
    std::thread worker;
    std::atomic<bool> stopping {false};

    std::atomic<long long> prefixAt {-1};
    std::atomic<long long> fullAt {-1};
    std::atomic<long long> peerClosedAt {-1};
    std::atomic<long long> requestAt {-1};
    std::atomic<int> accepts {0};
    std::atomic<int> requests {0};
    std::atomic<bool> sawAuthorization {false};
    std::atomic<bool> stoppedHolding {false};
    std::atomic<long long> bodyBytes {0};

    std::atomic<int> fStart {0};
    std::atomic<int> fSocket {0};
    std::atomic<int> fHead {0};
    std::atomic<int> fSend {0};
    std::atomic<int> fHold {0};
    std::atomic<int> fException {0};
    std::atomic<int> fTraffic {0};

    mutable std::mutex mutex;
    std::vector<std::string> lines;
    std::string firstFault;

    void fault(std::atomic<int>& counter, const char* label)
    {
        counter.fetch_add(1);
        std::lock_guard<std::mutex> lock(mutex);
        if (firstFault.empty()) firstFault = label;
    }

    void closeListener() noexcept
    {
        if (listener != INVALID_SOCKET) {
            ::closesocket(listener);
            listener = INVALID_SOCKET;
        }
    }

    // One select() slice on one socket. Ready / Slice (nothing yet) / Failed.
    enum class Wait { Ready, Slice, Failed };
    Wait waitSocket(SOCKET sock, bool forWrite)
    {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(sock, &set);
        timeval slice {0, kSliceMs * 1000};
        const int ready = ::select(0, forWrite ? nullptr : &set, forWrite ? &set : nullptr, nullptr, &slice);
        if (ready == SOCKET_ERROR) return Wait::Failed;
        return ready > 0 ? Wait::Ready : Wait::Slice;
    }

    enum class Io { Done, Stopped, Failed, ClientGone };

    // Sends all of `data` within ONE absolute deadline.
    Io sendAll(SOCKET client, const std::string& data, Clock::time_point deadline)
    {
        std::size_t sent = 0;
        while (sent < data.size()) {
            if (stopping.load()) return Io::Stopped;
            // The ONE absolute deadline is checked before EVERY send step (the first one and every step after a partial send), not only
            // when the socket would block: progress never extends it, and an already expired deadline sends nothing at all.
            if (Clock::now() >= deadline) {
                fault(fSend, "send deadline");
                return Io::Failed;
            }
            const int count = ::send(client, data.data() + sent, static_cast<int>((std::min)(data.size() - sent, static_cast<std::size_t>(64 * 1024))), 0);
            if (count > 0) {
                sent += static_cast<std::size_t>(count);
                continue;
            }
            const int error = WSAGetLastError();
            if (count == SOCKET_ERROR && error == WSAEWOULDBLOCK) {
                if (waitSocket(client, true) == Wait::Failed) {
                    fault(fSocket, "socket error while waiting to send");
                    return Io::Failed;
                }
                continue;
            }
            if (isClientGoneError(error)) {
                notePeerClosed();
                return Io::ClientGone;
            }
            fault(fSocket, "socket error while sending");
            return Io::Failed;
        }
        return Io::Done;
    }

    void notePeerClosed()
    {
        long long expected = -1;
        peerClosedAt.compare_exchange_strong(expected, steadyMs());
    }

    // Reads one request head within ONE absolute deadline; leftover bytes after the head are request BODY bytes (unexpected).
    Io readHead(SOCKET client, Clock::time_point deadline, std::string& head)
    {
        std::string buffer;
        char chunk[2048];
        for (;;) {
            if (stopping.load()) return Io::Stopped;
            const std::size_t end = buffer.find("\r\n\r\n");
            if (end != std::string::npos) {
                const std::size_t extra = buffer.size() - (end + 4);
                if (extra > 0) {
                    bodyBytes.fetch_add(static_cast<long long>(extra));
                    fault(fTraffic, "request body bytes");
                }
                head = buffer.substr(0, end + 2);   // keeps the CRLF of the last header line
                return Io::Done;
            }
            if (Clock::now() >= deadline) {
                fault(fHead, "request head deadline");
                return Io::Failed;
            }
            const Wait wait = waitSocket(client, false);
            if (wait == Wait::Failed) {
                fault(fSocket, "socket error while waiting for the head");
                return Io::Failed;
            }
            if (wait == Wait::Slice) continue;
            const int count = ::recv(client, chunk, sizeof(chunk), 0);
            if (count > 0) {
                buffer.append(chunk, static_cast<std::size_t>(count));
                continue;
            }
            const int error = WSAGetLastError();
            if (count == SOCKET_ERROR && error == WSAEWOULDBLOCK) continue;
            if (count == 0 || isClientGoneError(error)) {
                notePeerClosed();
                fault(fTraffic, "the client went away before sending a complete request");
                return Io::ClientGone;
            }
            fault(fSocket, "socket error while reading the head");
            return Io::Failed;
        }
    }

    // Validates the head: exactly "GET /v1/models HTTP/1.1", no Authorization, no body framing.
    bool validate(const std::string& head)
    {
        const std::size_t lineEnd = head.find("\r\n");
        const std::string line = head.substr(0, lineEnd);
        {
            std::lock_guard<std::mutex> lock(mutex);
            lines.push_back(line);
        }
        bool ok = true;
        if (line != "GET /v1/models HTTP/1.1") {
            fault(fTraffic, "unexpected request line");
            ok = false;
        }
        const std::string lowered = lower(head);
        if (lowered.find("\r\nauthorization:") != std::string::npos) {
            sawAuthorization.store(true);
            fault(fTraffic, "an Authorization header was sent");
            ok = false;
        }
        if (lowered.find("\r\ntransfer-encoding:") != std::string::npos) {
            fault(fTraffic, "a request body framing was sent");
            ok = false;
        }
        const std::size_t cl = lowered.find("\r\ncontent-length:");
        if (cl != std::string::npos) {
            const std::size_t valueStart = cl + std::string("\r\ncontent-length:").size();
            const std::size_t valueEnd = lowered.find("\r\n", valueStart);
            std::string value = lowered.substr(valueStart, valueEnd - valueStart);
            value.erase(std::remove(value.begin(), value.end(), ' '), value.end());
            if (value != "0") {
                fault(fTraffic, "a request body was announced");
                ok = false;
            }
        }
        return ok;
    }

    void handle(SOCKET client)
    {
        std::string head;
        if (readHead(client, Clock::now() + std::chrono::milliseconds(options.headDeadlineMs), head) != Io::Done) return;
        requests.fetch_add(1);
        requestAt.store(steadyMs());
        if (!validate(head)) return;

        const std::string header = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                   std::to_string(options.body.size()) + "\r\nConnection: close\r\n\r\n";
        if (options.mode == ServerMode::FullReply) {
            if (sendAll(client, header + options.body, Clock::now() + std::chrono::milliseconds(options.sendDeadlineMs)) == Io::Done) {
                fullAt.store(steadyMs());
            }
            return;
        }

        // PrefixThenHold: the headers DECLARE the whole body, only a prefix is sent.
        const std::size_t prefix = (std::min)(options.prefixBodyBytes, options.body.size());
        if (sendAll(client, header + options.body.substr(0, prefix), Clock::now() + std::chrono::milliseconds(options.sendDeadlineMs)) != Io::Done) return;
        prefixAt.store(steadyMs());   // the barrier: published only AFTER a successful send
        if (options.throwAfterPrefix) throw std::runtime_error("controlled stand exception");   // TEST-ONLY control; the text is never logged

        const auto holdDeadline = Clock::now() + std::chrono::milliseconds(options.holdDeadlineMs);
        for (;;) {
            if (stopping.load()) {
                stoppedHolding.store(true);
                return;
            }
            if (Clock::now() >= holdDeadline) {
                fault(fHold, "held-open deadline expired");
                return;
            }
            fd_set set;
            FD_ZERO(&set);
            FD_SET(client, &set);
            FD_SET(listener, &set);
            timeval slice {0, kSliceMs * 1000};
            const int ready = ::select(0, &set, nullptr, nullptr, &slice);
            if (ready == SOCKET_ERROR) {
                fault(fSocket, "socket error while holding");
                return;
            }
            if (ready == 0) continue;
            if (FD_ISSET(listener, &set)) {   // a second connection while holding: unexpected
                const SOCKET accepted = ::accept(listener, nullptr, nullptr);
                if (accepted == INVALID_SOCKET) {
                    if (WSAGetLastError() != WSAEWOULDBLOCK) {   // only WOULDBLOCK is benign; anything else must reach the audit
                        fault(fSocket, "accept failed during the hold");
                        return;
                    }
                } else {
                    SocketGuard extra(accepted);   // closed on every exit, never twice
                    accepts.fetch_add(1);
                    fault(fTraffic, "a second connection");
                }
            }
            if (FD_ISSET(client, &set)) {
                char scratch[512];
                const int count = ::recv(client, scratch, sizeof(scratch), 0);
                if (count == 0) {
                    notePeerClosed();   // an orderly close by the client: expected
                    return;
                }
                if (count > 0) {
                    bodyBytes.fetch_add(count);
                    fault(fTraffic, "unexpected bytes from the client while holding");
                    continue;
                }
                const int error = WSAGetLastError();
                if (error == WSAEWOULDBLOCK) continue;
                if (isClientGoneError(error)) {
                    notePeerClosed();   // a reset by the client: expected
                    return;
                }
                fault(fSocket, "socket error while reading during the hold");
                return;
            }
        }
    }

    void serve()
    {
        try {
            while (!stopping.load()) {
                const Wait wait = waitSocket(listener, false);
                if (wait == Wait::Failed) {
                    fault(fSocket, "socket error on the listener");
                    return;
                }
                if (wait == Wait::Slice) continue;
                const SOCKET accepted = ::accept(listener, nullptr, nullptr);
                if (accepted == INVALID_SOCKET) {
                    if (WSAGetLastError() != WSAEWOULDBLOCK) {
                        fault(fSocket, "accept failed");
                        return;
                    }
                    continue;
                }
                SocketGuard client(accepted);   // owned from the accept on: closed here, in the worker thread, whatever happens next
                u_long nonBlocking = 1;
                if (::ioctlsocket(client.get(), FIONBIO, &nonBlocking) != 0) {
                    fault(fSocket, "accepted socket could not be made non-blocking");
                    return;
                }
                const int count = accepts.fetch_add(1) + 1;
                if (count > 1) {
                    fault(fTraffic, "a second connection");
                    continue;
                }
                handle(client.get());
            }
        } catch (...) {
            fault(fException, "worker exception");
        }
    }
};

ProbeResult runProbeClient(unsigned short port, int limitMs)
{
    ProbeResult result;
    WinsockSession winsock;
    if (!winsock.ok()) return result;
    const SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) return result;
    SocketGuard guard(sock);
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (::connect(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) return result;
    result.connected = true;
    u_long nonBlocking = 1;
    ::ioctlsocket(sock, FIONBIO, &nonBlocking);
    const std::string request = "GET /v1/models HTTP/1.1\r\nHost: 127.0.0.1\r\nAccept: application/json\r\n\r\n";
    if (::send(sock, request.data(), static_cast<int>(request.size()), 0) != static_cast<int>(request.size())) return result;
    result.requestSent = true;

    const auto deadline = Clock::now() + std::chrono::milliseconds(limitMs);
    char chunk[1024];
    for (;;) {
        if (Clock::now() >= deadline) {
            result.timedOut = true;
            return result;
        }
        fd_set set;
        FD_ZERO(&set);
        FD_SET(sock, &set);
        timeval slice {0, kSliceMs * 1000};
        const int ready = ::select(0, &set, nullptr, nullptr, &slice);
        if (ready == SOCKET_ERROR) return result;
        if (ready == 0) continue;
        const int count = ::recv(sock, chunk, sizeof(chunk), 0);
        if (count > 0) {
            result.bytesReceived += static_cast<std::size_t>(count);
            continue;
        }
        const int error = WSAGetLastError();
        if (count == SOCKET_ERROR && error == WSAEWOULDBLOCK) continue;
        if (count == 0 || isClientGoneError(error)) {
            result.closeObserved = true;
            result.closeAtMs = steadyMs();
            return result;
        }
        return result;
    }
}

SlowLoopbackServer::SlowLoopbackServer(ServerOptions options)
    : impl_(std::make_unique<Impl>(std::move(options)))
{
    Impl& impl = *impl_;
    if (!impl.winsock.ok()) {
        impl.fault(impl.fStart, "Winsock could not start");
        return;
    }
    impl.listener = bindLoopbackSocket("127.0.0.1", true, impl.port);
    if (impl.listener == INVALID_SOCKET) {
        impl.fault(impl.fStart, "the listener could not be bound");
        return;
    }
    u_long nonBlocking = 1;   // BEFORE the worker exists and before any wait
    if (::ioctlsocket(impl.listener, FIONBIO, &nonBlocking) != 0) {
        impl.closeListener();
        impl.fault(impl.fStart, "the listener could not be made non-blocking");
        return;
    }
    try {
        impl.worker = std::thread([this] { impl_->serve(); });
        impl.ready = true;
    } catch (...) {
        impl.closeListener();
        impl.fault(impl.fStart, "the worker thread could not be started");
    }
}

SlowLoopbackServer::~SlowLoopbackServer()
{
    stop();
}

void SlowLoopbackServer::stop()
{
    impl_->stopping.store(true);
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->closeListener();
}

bool SlowLoopbackServer::ready() const noexcept { return impl_->ready; }
unsigned short SlowLoopbackServer::port() const noexcept { return impl_->port; }
std::string SlowLoopbackServer::base() const { return "http://127.0.0.1:" + std::to_string(impl_->port) + "/v1"; }
std::string SlowLoopbackServer::url() const { return base() + "/models"; }
long long SlowLoopbackServer::responsePrefixSentAtMs() const noexcept { return impl_->prefixAt.load(); }
long long SlowLoopbackServer::fullReplySentAtMs() const noexcept { return impl_->fullAt.load(); }
long long SlowLoopbackServer::peerClosedAtMs() const noexcept { return impl_->peerClosedAt.load(); }
long long SlowLoopbackServer::requestReceivedAtMs() const noexcept { return impl_->requestAt.load(); }
int SlowLoopbackServer::accepts() const noexcept { return impl_->accepts.load(); }
int SlowLoopbackServer::requests() const noexcept { return impl_->requests.load(); }
bool SlowLoopbackServer::sawAuthorization() const noexcept { return impl_->sawAuthorization.load(); }
long long SlowLoopbackServer::requestBodyBytes() const noexcept { return impl_->bodyBytes.load(); }
bool SlowLoopbackServer::stoppedWhileHolding() const noexcept { return impl_->stoppedHolding.load(); }

std::vector<std::string> SlowLoopbackServer::requestLines() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->lines;
}

ServerFaults SlowLoopbackServer::faults() const noexcept
{
    ServerFaults faults;
    faults.start = impl_->fStart.load();
    faults.socketError = impl_->fSocket.load();
    faults.headDeadline = impl_->fHead.load();
    faults.sendDeadline = impl_->fSend.load();
    faults.holdDeadline = impl_->fHold.load();
    faults.workerException = impl_->fException.load();
    faults.unexpectedTraffic = impl_->fTraffic.load();
    return faults;
}

std::string SlowLoopbackServer::faultLabel() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->firstFault;
}

}  // namespace ai::testing::slow

#endif  // _WIN32
