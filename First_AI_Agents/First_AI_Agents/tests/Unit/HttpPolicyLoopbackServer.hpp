#pragma once

// Loopback fixtures for the HttpClient connect-policy tests (Windows / Winsock only; the target that includes it is
// registered on Windows only). Own sockets only: a tiny single-threaded HTTP/1.1 listener on an explicit loopback
// address with an OS-chosen port, plus a reserved port with no listener. Nothing here reaches beyond the machine.
//
// Ownership rules (the reason this is not a copy of the prototype stand): the listener socket is created before the
// worker thread exists, is only READ by the worker, and is closed by the destructor strictly AFTER the worker was
// joined; the worker polls a stop flag with select() so no accept() has to be interrupted. Any exception inside the
// worker is caught and reported through workerFailed(), which tests must assert on.

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#pragma comment(lib, "ws2_32.lib")

namespace ai::testing {

class WinsockSession {
public:
    WinsockSession()
    {
        WSADATA data {};
        started_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~WinsockSession()
    {
        if (started_) WSACleanup();
    }
    WinsockSession(const WinsockSession&) = delete;
    WinsockSession& operator=(const WinsockSession&) = delete;
    [[nodiscard]] bool ok() const noexcept { return started_; }

private:
    bool started_ {false};
};

/// Binds `address` (an IPv4 or IPv6 literal) with port 0. Returns INVALID_SOCKET on any failure; on success the
/// chosen port is stored in `port`. `listenNow=false` leaves a bound socket that is not listening (a closed port).
inline SOCKET bindLoopbackSocket(const std::string& address, bool listenNow, unsigned short& port)
{
    const bool v6 = address.find(':') != std::string::npos;
    const SOCKET sock = ::socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) return INVALID_SOCKET;

    // Another process must not share the port, and a lingering one must not be reused.
    const BOOL exclusive = TRUE;
    ::setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

    sockaddr_storage storage {};
    int length = 0;
    if (v6) {
        auto* in6 = reinterpret_cast<sockaddr_in6*>(&storage);
        in6->sin6_family = AF_INET6;
        in6->sin6_port = 0;
        if (inet_pton(AF_INET6, address.c_str(), &in6->sin6_addr) != 1) { ::closesocket(sock); return INVALID_SOCKET; }
        length = static_cast<int>(sizeof(sockaddr_in6));
    } else {
        auto* in4 = reinterpret_cast<sockaddr_in*>(&storage);
        in4->sin_family = AF_INET;
        in4->sin_port = 0;
        if (inet_pton(AF_INET, address.c_str(), &in4->sin_addr) != 1) { ::closesocket(sock); return INVALID_SOCKET; }
        length = static_cast<int>(sizeof(sockaddr_in));
    }

    if (::bind(sock, reinterpret_cast<sockaddr*>(&storage), length) != 0
        || (listenNow && ::listen(sock, 8) != 0)) {
        ::closesocket(sock);
        return INVALID_SOCKET;
    }

    sockaddr_storage bound {};
    int boundLength = static_cast<int>(sizeof(bound));
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &boundLength) != 0) {
        ::closesocket(sock);
        return INVALID_SOCKET;
    }
    port = ntohs(v6 ? reinterpret_cast<sockaddr_in6*>(&bound)->sin6_port
                    : reinterpret_cast<sockaddr_in*>(&bound)->sin_port);
    return sock;
}

/// A port that is bound but has no listener: connecting to it is refused. Held for the object's lifetime so nothing
/// else can take the port meanwhile.
class ClosedLoopbackPort {
public:
    explicit ClosedLoopbackPort(const std::string& address = "127.0.0.1")
    {
        socket_ = bindLoopbackSocket(address, false, port_);
    }
    ~ClosedLoopbackPort()
    {
        if (socket_ != INVALID_SOCKET) ::closesocket(socket_);
    }
    ClosedLoopbackPort(const ClosedLoopbackPort&) = delete;
    ClosedLoopbackPort& operator=(const ClosedLoopbackPort&) = delete;

    [[nodiscard]] bool ready() const noexcept { return socket_ != INVALID_SOCKET; }
    [[nodiscard]] unsigned short port() const noexcept { return port_; }

private:
    SOCKET socket_ {INVALID_SOCKET};
    unsigned short port_ {0};
};

/// Answers every complete request with one scripted status and body, and counts what it saw.
class PolicyLoopbackServer {
public:
    PolicyLoopbackServer(std::string bindAddress, int status, std::string body)
        : bindAddress_(std::move(bindAddress)), status_(status), body_(std::move(body))
    {
        listener_ = bindLoopbackSocket(bindAddress_, true, port_);
        if (listener_ == INVALID_SOCKET) return;
        worker_ = std::thread([this] { serve(); });
    }

    ~PolicyLoopbackServer()
    {
        stopping_.store(true);
        if (worker_.joinable()) worker_.join();      // the worker no longer touches listener_ after this
        if (listener_ != INVALID_SOCKET) ::closesocket(listener_);
    }

    PolicyLoopbackServer(const PolicyLoopbackServer&) = delete;
    PolicyLoopbackServer& operator=(const PolicyLoopbackServer&) = delete;

    [[nodiscard]] bool ready() const noexcept { return listener_ != INVALID_SOCKET; }
    [[nodiscard]] unsigned short port() const noexcept { return port_; }
    [[nodiscard]] std::string url(const std::string& path = "/v1/models") const
    {
        const bool v6 = bindAddress_.find(':') != std::string::npos;
        return "http://" + (v6 ? "[" + bindAddress_ + "]" : bindAddress_) + ":" + std::to_string(port_) + path;
    }
    [[nodiscard]] std::string localhostUrl(const std::string& path = "/v1/models") const
    {
        return "http://localhost:" + std::to_string(port_) + path;
    }

    /// Connections accepted (including ones that never sent a complete request).
    [[nodiscard]] int accepts() const noexcept { return accepts_.load(); }
    /// Complete HTTP requests received.
    [[nodiscard]] int requests() const noexcept { return requests_.load(); }
    /// Every byte received on every connection.
    [[nodiscard]] long long bytesReceived() const noexcept { return bytes_.load(); }
    /// True when any received request carried an Authorization header.
    [[nodiscard]] bool sawAuthorization() const noexcept { return sawAuthorization_.load(); }
    [[nodiscard]] std::string firstRequestLine() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return firstRequestLine_;
    }
    /// True when the worker thread ended with an exception or a socket error it could not handle.
    [[nodiscard]] bool workerFailed() const noexcept { return failed_.load(); }
    [[nodiscard]] std::string failureText() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return failureText_;
    }

private:
    void fail(const std::string& text)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failureText_.empty()) failureText_ = text;
        failed_.store(true);
    }

    void serve()
    {
        try {
            while (!stopping_.load()) {
                fd_set readable;
                FD_ZERO(&readable);
                FD_SET(listener_, &readable);
                timeval wait {0, 50 * 1000};
                const int ready = ::select(0, &readable, nullptr, nullptr, &wait);
                if (ready == SOCKET_ERROR) {
                    fail("select failed: " + std::to_string(WSAGetLastError()));
                    return;
                }
                if (ready == 0) continue;
                const SOCKET client = ::accept(listener_, nullptr, nullptr);
                if (client == INVALID_SOCKET) continue;
                ++accepts_;
                try {
                    handle(client);
                } catch (...) {
                    ::closesocket(client);
                    throw;
                }
                ::closesocket(client);
            }
        } catch (const std::exception& error) {
            fail(std::string("worker exception: ") + error.what());
        } catch (...) {
            fail("worker exception: unknown");
        }
    }

    void handle(SOCKET client)
    {
        DWORD timeoutMs = 3000;
        ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        std::string received;
        char buffer[4096];
        std::size_t headerEnd = std::string::npos;
        std::size_t needed = 0;
        for (;;) {
            const int count = ::recv(client, buffer, sizeof(buffer), 0);
            if (count <= 0) break;
            bytes_ += count;
            received.append(buffer, static_cast<std::size_t>(count));
            if (headerEnd == std::string::npos) {
                headerEnd = received.find("\r\n\r\n");
                if (headerEnd != std::string::npos) {
                    needed = headerEnd + 4;
                    std::string lower = received.substr(0, headerEnd);
                    for (auto& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    if (lower.find("\r\nauthorization:") != std::string::npos) sawAuthorization_.store(true);
                    const auto at = lower.find("content-length:");
                    if (at != std::string::npos) needed += static_cast<std::size_t>(std::atoll(lower.c_str() + at + 15));
                }
            }
            if (headerEnd != std::string::npos && received.size() >= needed) break;
        }
        if (headerEnd == std::string::npos) return;   // not a complete request: accepted but not counted
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (firstRequestLine_.empty()) firstRequestLine_ = received.substr(0, received.find("\r\n"));
        }
        ++requests_;
        const std::string reply = "HTTP/1.1 " + std::to_string(status_) + " Scripted\r\n"
            "Content-Type: text/plain\r\nContent-Length: " + std::to_string(body_.size())
            + "\r\nConnection: close\r\n\r\n" + body_;
        ::send(client, reply.data(), static_cast<int>(reply.size()), 0);
    }

    std::string bindAddress_;
    int status_;
    std::string body_;
    SOCKET listener_ {INVALID_SOCKET};
    unsigned short port_ {0};
    std::atomic<bool> stopping_ {false};
    std::atomic<int> accepts_ {0};
    std::atomic<int> requests_ {0};
    std::atomic<long long> bytes_ {0};
    std::atomic<bool> sawAuthorization_ {false};
    std::atomic<bool> failed_ {false};
    mutable std::mutex mutex_;
    std::string firstRequestLine_;
    std::string failureText_;
    std::thread worker_;
};

} // namespace ai::testing

#endif // _WIN32
