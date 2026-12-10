#pragma once

// Scripted-response loopback fixture for the response-limit tests (Windows / Winsock only). It binds 127.0.0.1 with an
// OS-chosen port and answers the i-th request it receives with the i-th scripted reply (the last one repeats), sending
// the raw bytes the test provides: exact framing, chunked bodies, a Content-Length larger than what follows, a
// connection closed mid-body, or a connection that is held open without finishing.
//
// Ownership and bounds (this is what the first version lacked):
//  * The listener is created before the worker thread, only READ by the worker and closed by finish()/the destructor
//    after join. If the thread cannot be started, the listener is closed at once and the fixture reports failure.
//  * Each accepted socket is owned and closed by the worker that accepted it. It is made non-blocking (checked), and
//    ALL waiting is select() in slices of at most kSliceMs, so the stop flag is looked at every slice: a stalled send,
//    a half-received request head or a held-open connection can delay join() by about one slice, never by the peer's
//    behaviour. Nothing is detached and no socket is closed from another thread to wake the worker.
//  * Reading one request head has ONE total deadline (headReadBudgetMs) and sending one reply has ONE total deadline
//    (sendBudgetMs); trickling bytes or accepting data slowly cannot extend either. Holding a connection open is bounded
//    by the reply's holdOpenMs.
//  * A peer that closes or resets while we read/send (what a product-side abort looks like) is an EXPECTED event
//    (clientGone()), not a fixture failure. Reaching a deadline or being stopped is recorded as a separate stage counter
//    (headDeadlineHits/sendDeadlineHits/shutdownInterrupts); only an unexpected socket error or an exception in the
//    worker sets workerFailed(). Tests must call finish() (or let a scope do it) and read the result AFTER the join.
//
// Counters are atomics; after finish() they are stable.

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace ai::testing {

/// WSAStartup/WSACleanup scope for the scripted fixture (kept separate from the other fixture header on purpose).
class ScriptedWinsockSession {
public:
    ScriptedWinsockSession()
    {
        WSADATA data {};
        started_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~ScriptedWinsockSession()
    {
        if (started_) WSACleanup();
    }
    ScriptedWinsockSession(const ScriptedWinsockSession&) = delete;
    ScriptedWinsockSession& operator=(const ScriptedWinsockSession&) = delete;
    [[nodiscard]] bool ok() const noexcept { return started_; }

private:
    bool started_ {false};
};

struct ScriptedReply {
    /// Raw bytes sent after the request head has been read (status line, headers, body: all test-provided).
    std::string bytes;
    /// 0 = send everything in one go; otherwise the bytes are sent in pieces of this many bytes.
    std::size_t pieceSize {0};
    /// After sending, keep the connection open for at most this long, or until the client closes it. 0 = close at once.
    int holdOpenMs {0};
    /// Set partialSent() after the bytes were sent (lets a test synchronise on "the client has a partial response").
    bool signalPartialSent {false};
};

struct ScriptedServerOptions {
    /// Total time allowed to receive one complete request head.
    int headReadBudgetMs {4000};
    /// Total time allowed to send one complete reply.
    int sendBudgetMs {8000};
    /// Test control only: after a reply was fully sent the worker throws, proving that a late worker failure is seen.
    bool injectWorkerExceptionAfterReply {false};
    /// Test control only: constructing the worker thread "fails", proving the listener is not left open.
    bool simulateThreadStartFailure {false};
};

class ScriptedLoopbackServer {
public:
    explicit ScriptedLoopbackServer(std::vector<ScriptedReply> replies, ScriptedServerOptions options = {})
        : replies_(std::move(replies)), options_(options)
    {
        if (replies_.empty()) return;
        listener_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) return;
        const BOOL exclusive = TRUE;
        ::setsockopt(listener_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        int length = static_cast<int>(sizeof(address));
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), length) != 0
            || ::listen(listener_, 8) != 0
            || ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            closeListener();
            return;
        }
        port_ = ntohs(address.sin_port);
        try {
            if (options_.simulateThreadStartFailure) {
                throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
            }
            worker_ = std::thread([this] { serve(); });
            ready_ = true;
        } catch (...) {
            closeListener();          // never leave the listener open when no worker owns it
            fail("worker thread could not be started");
        }
    }

    ~ScriptedLoopbackServer() { finish(); }

    ScriptedLoopbackServer(const ScriptedLoopbackServer&) = delete;
    ScriptedLoopbackServer& operator=(const ScriptedLoopbackServer&) = delete;

    /// Stops the worker (it notices within one slice), joins it and closes the listener. Idempotent; after it returns
    /// every counter and workerFailed() are stable.
    void finish() noexcept
    {
        stopping_.store(true);
        if (worker_.joinable()) worker_.join();
        closeListener();
    }

    [[nodiscard]] bool ready() const noexcept { return ready_; }
    [[nodiscard]] unsigned short port() const noexcept { return port_; }
    [[nodiscard]] std::string url(const std::string& path = "/v1/models") const
    {
        return "http://127.0.0.1:" + std::to_string(port_) + path;
    }
    [[nodiscard]] int accepts() const noexcept { return accepts_.load(); }
    /// Complete request heads received (the number of replies consumed).
    [[nodiscard]] int requests() const noexcept { return requests_.load(); }
    [[nodiscard]] bool partialSent() const noexcept { return partialSent_.load(); }

    // Stage evidence, so a test can show which bounded path was actually taken.
    [[nodiscard]] long long headBytesReceived() const noexcept { return headBytes_.load(); }
    [[nodiscard]] long long bytesSent() const noexcept { return bytesSent_.load(); }
    /// Times a send found the socket buffer full (WSAEWOULDBLOCK): the peer was not draining fast enough.
    [[nodiscard]] int sendStalls() const noexcept { return sendStalls_.load(); }
    [[nodiscard]] int headDeadlineHits() const noexcept { return headDeadlineHits_.load(); }
    [[nodiscard]] int sendDeadlineHits() const noexcept { return sendDeadlineHits_.load(); }
    /// Times a wait was cut short because the fixture was asked to stop.
    [[nodiscard]] int shutdownInterrupts() const noexcept { return shutdownInterrupts_.load(); }
    /// Expected events: the peer closed or reset the connection while we read or sent.
    [[nodiscard]] int clientGone() const noexcept { return clientGone_.load(); }

    /// True when the worker hit an unexpected socket error or an exception, or could not start.
    [[nodiscard]] bool workerFailed() const noexcept { return failed_.load(); }
    [[nodiscard]] std::string failureText() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return failureText_;
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr int kSliceMs = 50;

    enum class Io { Done, ClientGone, Stopped, DeadlineHit, Failed };
    enum class Wait { Ready, Slice, Failed };

    void closeListener() noexcept
    {
        if (listener_ != INVALID_SOCKET) {
            ::closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
    }

    void fail(const std::string& text)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failureText_.empty()) failureText_ = text;
        failed_.store(true);
    }

    static bool isPeerGone(int error) noexcept
    {
        return error == WSAECONNRESET || error == WSAECONNABORTED || error == WSAESHUTDOWN || error == WSAENOTCONN
            || error == WSAENETRESET;
    }

    // One select() of at most one slice on a single socket.
    static Wait waitSocket(SOCKET socket, bool forWrite) noexcept
    {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(socket, &set);
        timeval slice {0, kSliceMs * 1000};
        const int ready = ::select(0, forWrite ? nullptr : &set, forWrite ? &set : nullptr, nullptr, &slice);
        if (ready == SOCKET_ERROR) return Wait::Failed;
        return ready == 0 ? Wait::Slice : Wait::Ready;
    }

    void serve()
    {
        try {
            while (!stopping_.load()) {
                fd_set readable;
                FD_ZERO(&readable);
                FD_SET(listener_, &readable);
                timeval slice {0, kSliceMs * 1000};
                const int ready = ::select(0, &readable, nullptr, nullptr, &slice);
                if (ready == SOCKET_ERROR) {
                    fail("select on the listener failed: " + std::to_string(WSAGetLastError()));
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

    // Reads one complete request head within ONE total deadline.
    Io readRequestHead(SOCKET client, Clock::time_point deadline)
    {
        std::string received;
        char buffer[2048];
        for (;;) {
            if (stopping_.load()) { ++shutdownInterrupts_; return Io::Stopped; }
            if (Clock::now() >= deadline) { ++headDeadlineHits_; return Io::DeadlineHit; }
            const Wait wait = waitSocket(client, false);
            if (wait == Wait::Failed) {
                const int error = WSAGetLastError();
                if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
                fail("select (read) failed: " + std::to_string(error));
                return Io::Failed;
            }
            if (wait == Wait::Slice) continue;
            const int count = ::recv(client, buffer, sizeof(buffer), 0);
            if (count == 0) { ++clientGone_; return Io::ClientGone; }    // closed before the head was complete
            if (count < 0) {
                const int error = WSAGetLastError();
                if (error == WSAEWOULDBLOCK) continue;
                if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
                fail("recv failed: " + std::to_string(error));
                return Io::Failed;
            }
            headBytes_ += count;
            received.append(buffer, static_cast<std::size_t>(count));
            if (received.find("\r\n\r\n") != std::string::npos) return Io::Done;
            if (received.size() > 64 * 1024) {
                fail("request head larger than 64 KiB");
                return Io::Failed;
            }
        }
    }

    // Sends all of `data` within the shared deadline, handling partial sends and a full socket buffer.
    Io sendAll(SOCKET client, const char* data, std::size_t size, Clock::time_point deadline)
    {
        std::size_t sent = 0;
        while (sent < size) {
            if (stopping_.load()) { ++shutdownInterrupts_; return Io::Stopped; }
            if (Clock::now() >= deadline) { ++sendDeadlineHits_; return Io::DeadlineHit; }
            const std::size_t part = (std::min)(size - sent, static_cast<std::size_t>(64 * 1024));
            const int written = ::send(client, data + sent, static_cast<int>(part), 0);
            if (written > 0) {
                sent += static_cast<std::size_t>(written);
                bytesSent_ += written;
                continue;
            }
            const int error = WSAGetLastError();
            if (error == WSAEWOULDBLOCK) {
                ++sendStalls_;
                if (waitSocket(client, true) == Wait::Failed) {
                    const int waitError = WSAGetLastError();
                    if (isPeerGone(waitError)) { ++clientGone_; return Io::ClientGone; }
                    fail("select (write) failed: " + std::to_string(waitError));
                    return Io::Failed;
                }
                continue;
            }
            if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
            fail("send failed: " + std::to_string(error));
            return Io::Failed;
        }
        return Io::Done;
    }

    void handle(SOCKET client)
    {
        u_long nonBlocking = 1;
        if (::ioctlsocket(client, FIONBIO, &nonBlocking) != 0) {
            fail("ioctlsocket(FIONBIO) failed: " + std::to_string(WSAGetLastError()));
            return;
        }

        if (readRequestHead(client, Clock::now() + std::chrono::milliseconds(options_.headReadBudgetMs)) != Io::Done) return;
        const int index = requests_.fetch_add(1);
        const ScriptedReply& reply = replies_[static_cast<std::size_t>(index) < replies_.size()
            ? static_cast<std::size_t>(index) : replies_.size() - 1];

        const Clock::time_point sendDeadline = Clock::now() + std::chrono::milliseconds(options_.sendBudgetMs);
        Io delivered = Io::Done;
        if (reply.pieceSize == 0) {
            delivered = sendAll(client, reply.bytes.data(), reply.bytes.size(), sendDeadline);
        } else {
            for (std::size_t at = 0; at < reply.bytes.size() && delivered == Io::Done; at += reply.pieceSize) {
                delivered = sendAll(client, reply.bytes.data() + at,
                    (std::min)(reply.pieceSize, reply.bytes.size() - at), sendDeadline);
            }
        }
        if (delivered != Io::Done) return;
        if (reply.signalPartialSent) partialSent_.store(true);
        if (options_.injectWorkerExceptionAfterReply) throw std::runtime_error("injected worker exception after reply");

        // Hold the connection open (bounded) until the client closes it, the hold time ends, or the fixture stops.
        const Clock::time_point holdDeadline = Clock::now() + std::chrono::milliseconds(reply.holdOpenMs);
        while (reply.holdOpenMs > 0 && Clock::now() < holdDeadline) {
            if (stopping_.load()) { ++shutdownInterrupts_; return; }
            const Wait wait = waitSocket(client, false);
            if (wait == Wait::Failed) return;
            if (wait == Wait::Ready) {
                char scratch[256];
                const int count = ::recv(client, scratch, sizeof(scratch), 0);
                if (count == 0) return;                                          // the client closed
                if (count < 0 && WSAGetLastError() != WSAEWOULDBLOCK) return;   // reset: expected after an abort
            }
        }
    }

    std::vector<ScriptedReply> replies_;
    ScriptedServerOptions options_;
    SOCKET listener_ {INVALID_SOCKET};
    unsigned short port_ {0};
    bool ready_ {false};
    std::atomic<bool> stopping_ {false};
    std::atomic<int> accepts_ {0};
    std::atomic<int> requests_ {0};
    std::atomic<bool> partialSent_ {false};
    std::atomic<long long> headBytes_ {0};
    std::atomic<long long> bytesSent_ {0};
    std::atomic<int> sendStalls_ {0};
    std::atomic<int> headDeadlineHits_ {0};
    std::atomic<int> sendDeadlineHits_ {0};
    std::atomic<int> shutdownInterrupts_ {0};
    std::atomic<int> clientGone_ {0};
    std::atomic<bool> failed_ {false};
    mutable std::mutex mutex_;
    std::string failureText_;
    std::thread worker_;
};

} // namespace ai::testing

#endif // _WIN32
