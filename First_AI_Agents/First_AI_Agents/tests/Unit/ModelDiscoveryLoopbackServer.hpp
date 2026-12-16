#pragma once

// L1-4b loopback fixture (Windows / Winsock only): a scripted server that also CAPTURES every request head, so a test can
// say "exactly one GET /v1/models, with this header and no other". It listens on an explicit loopback address with an
// OS-chosen port; nothing here reaches beyond the machine. The same class serves as a TRAP (a listener that must never be
// contacted): the test then reads accepts()/bytesReceived()/sawAuthorization() after the join.
//
// Bounds (the reason this is not a copy of the prototype stand):
//  * The listener is created before the worker thread, is switched to non-blocking mode (checked) before the worker starts,
//    is only READ by the worker and is closed by finish()/the destructor after join. If either step fails the listener is
//    closed at once and the fixture reports a start failure. accept() can therefore never block: select() readiness is not
//    the only thing standing between the worker and a blocking call, and WSAEWOULDBLOCK simply starts the next slice.
//  * Each accepted socket is owned and closed by the worker. It is non-blocking and ALL waiting is select() in slices of
//    kSliceMs, so the stop flag is seen every slice: a stalled send, a half-received request head or a held-open connection
//    delays join() by about one slice, never by the peer's behaviour. Nothing is detached; no socket is closed from another
//    thread to wake the worker.
//  * Reading one request head has ONE total deadline and sending one reply has ONE total deadline (budgets are options, so
//    a control can use short ones); trickling cannot extend either. Holding a connection open is bounded by the reply's
//    holdOpenMs and is part of a scenario, not a fault.
//
// What is a fixture FAULT and what is not (the audit, valid after finish()):
//  * Faults (workerFailed() is true, the safe reason is in failureText()): the head deadline was reached, the send deadline
//    was reached, an unexpected socket error (including accept), an exception in the worker, a start failure. Each kind has
//    its own counter, so a control that provokes one can subtract exactly that and nothing else.
//  * NOT faults, counted separately: the peer closed or reset while we read or sent (clientGone: what a product-side abort
//    looks like), and being stopped (stopInterrupts: the normal end of a worker that was still waiting).
// A test must call finish() (the join) and audit AFTER it: only then are the counters final and a late failure, after the
// HTTP exchange itself completed, visible.

#ifdef _WIN32

#include "HttpPolicyLoopbackServer.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ai::testing {

struct CaptureReply {
    /// Raw bytes sent after the request head was read (status line, headers, body: all test-provided).
    std::string bytes;
    /// After sending, keep the connection open for at most this long, or until the client closes it. 0 = close at once.
    int holdOpenMs {0};
};

struct CaptureOptions {
    /// Total time allowed to receive one complete request head / to send one complete reply (controls use short ones).
    int headBudgetMs {4000};
    int sendBudgetMs {8000};
    /// Test control only: after the FIRST reply was fully sent the worker throws, proving that a late fault is audited.
    bool throwAfterFirstReply {false};
};

struct FaultCounts {
    int headDeadline {0};
    int sendDeadline {0};
    int socketError {0};
    int workerException {0};
    int startFailure {0};

    [[nodiscard]] int total() const noexcept { return headDeadline + sendDeadline + socketError + workerException + startFailure; }
    friend bool operator==(const FaultCounts&, const FaultCounts&) = default;
};

class CaptureServer {
public:
    explicit CaptureServer(std::vector<CaptureReply> replies, std::string bindAddress = "127.0.0.1", CaptureOptions options = {})
        : replies_(std::move(replies)), bindAddress_(std::move(bindAddress)), options_(options)
    {
        if (replies_.empty()) {
            fault(Fault::Start, "no reply was scripted");
            return;
        }
        listener_ = bindLoopbackSocket(bindAddress_, true, port_);
        if (listener_ == INVALID_SOCKET) {
            fault(Fault::Start, "the listener could not be bound");
            return;
        }
        u_long nonBlocking = 1;
        if (::ioctlsocket(listener_, FIONBIO, &nonBlocking) != 0) {
            closeListener();
            fault(Fault::Start, "the listener could not be made non-blocking");
            return;
        }
        listenerNonBlocking_ = true;
        try {
            worker_ = std::thread([this] { serve(); });
            ready_ = true;
        } catch (...) {
            closeListener();
            fault(Fault::Start, "the worker thread could not be started");
        }
    }

    ~CaptureServer() { finish(); }

    CaptureServer(const CaptureServer&) = delete;
    CaptureServer& operator=(const CaptureServer&) = delete;

    /// Stops the worker (it notices within one slice), joins it and closes the listener. Idempotent.
    void finish() noexcept
    {
        stopping_.store(true);
        if (worker_.joinable()) worker_.join();
        closeListener();
    }

    [[nodiscard]] bool ready() const noexcept { return ready_; }
    [[nodiscard]] bool listenerNonBlocking() const noexcept { return listenerNonBlocking_; }
    [[nodiscard]] unsigned short port() const noexcept { return port_; }
    [[nodiscard]] std::string url(const std::string& path = "/v1/models") const
    {
        const bool v6 = bindAddress_.find(':') != std::string::npos;
        return "http://" + (v6 ? "[" + bindAddress_ + "]" : bindAddress_) + ":" + std::to_string(port_) + path;
    }
    [[nodiscard]] std::string base(const std::string& path = "/v1") const
    {
        return "http://127.0.0.1:" + std::to_string(port_) + path;
    }

    // Counters (atomics: readable at any time, final after finish()).
    [[nodiscard]] int accepts() const noexcept { return accepts_.load(); }
    /// Complete request heads received (= replies consumed).
    [[nodiscard]] int requests() const noexcept { return requests_.load(); }
    [[nodiscard]] long long bytesReceived() const noexcept { return bytes_.load(); }
    /// Expected events, not faults: the peer closed/reset while we read or sent; we were stopped while waiting.
    [[nodiscard]] int clientGone() const noexcept { return clientGone_.load(); }
    [[nodiscard]] int stopInterrupts() const noexcept { return stopInterrupts_.load(); }
    /// Times a send found the socket buffer full (WSAEWOULDBLOCK): the peer was not draining.
    [[nodiscard]] int sendStalls() const noexcept { return sendStalls_.load(); }

    [[nodiscard]] FaultCounts faults() const noexcept
    {
        FaultCounts counts;
        counts.headDeadline = headDeadline_.load();
        counts.sendDeadline = sendDeadline_.load();
        counts.socketError = socketError_.load();
        counts.workerException = workerException_.load();
        counts.startFailure = startFailure_.load();
        return counts;
    }
    /// True when any fault was recorded (including a start failure).
    [[nodiscard]] bool workerFailed() const noexcept { return faults().total() != 0; }
    /// The safe reason of the first fault: fixed phrases and Winsock error numbers, never request or response bytes.
    [[nodiscard]] std::string failureText() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return failureText_;
    }

    /// A copy of every request head received so far (request line + headers + the blank line).
    [[nodiscard]] std::vector<std::string> heads() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return heads_;
    }
    /// True when any received head carried an Authorization header (case-insensitive name).
    [[nodiscard]] bool sawAuthorization() const
    {
        for (std::string head : heads()) {
            for (char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (head.find("\r\nauthorization:") != std::string::npos) return true;
        }
        return false;
    }

    /// Waits (bounded, polling) until `condition()` holds. False on timeout.
    template <typename Condition>
    [[nodiscard]] static bool waitUntil(Condition condition, std::chrono::milliseconds limit)
    {
        const auto deadline = Clock::now() + limit;
        while (!condition()) {
            if (Clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }
    [[nodiscard]] bool waitForRequests(int count, std::chrono::milliseconds limit) const
    {
        return waitUntil([&] { return requests_.load() >= count; }, limit);
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr int kSliceMs = 50;

    enum class Io { Done, ClientGone, Stopped, DeadlineHit, Failed };
    enum class Wait { Ready, Slice, Failed };
    enum class Fault { HeadDeadline, SendDeadline, Socket, Exception, Start };

    void closeListener() noexcept
    {
        if (listener_ != INVALID_SOCKET) {
            ::closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
    }

    void fault(Fault kind, const std::string& reason)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (failureText_.empty()) failureText_ = reason;
        }
        switch (kind) {
        case Fault::HeadDeadline: ++headDeadline_; break;
        case Fault::SendDeadline: ++sendDeadline_; break;
        case Fault::Socket: ++socketError_; break;
        case Fault::Exception: ++workerException_; break;
        case Fault::Start: ++startFailure_; break;
        }
    }

    static bool isPeerGone(int error) noexcept
    {
        return error == WSAECONNRESET || error == WSAECONNABORTED || error == WSAESHUTDOWN || error == WSAENOTCONN ||
               error == WSAENETRESET;
    }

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
                    fault(Fault::Socket, "select on the listener failed: " + std::to_string(WSAGetLastError()));
                    return;
                }
                if (ready == 0) continue;
                const SOCKET client = ::accept(listener_, nullptr, nullptr);
                if (client == INVALID_SOCKET) {
                    const int error = WSAGetLastError();
                    if (error == WSAEWOULDBLOCK || isPeerGone(error)) continue;   // nothing there after all: the next slice
                    fault(Fault::Socket, "accept failed: " + std::to_string(error));
                    return;
                }
                ++accepts_;
                try {
                    handle(client);
                } catch (...) {
                    ::closesocket(client);
                    throw;
                }
                ::closesocket(client);
            }
        } catch (...) {
            fault(Fault::Exception, "an exception escaped the worker");
        }
    }

    Io readRequestHead(SOCKET client, Clock::time_point deadline, std::string& head)
    {
        char buffer[2048];
        for (;;) {
            if (stopping_.load()) { ++stopInterrupts_; return Io::Stopped; }
            if (Clock::now() >= deadline) {
                fault(Fault::HeadDeadline, "the request head was not complete within its deadline");
                return Io::DeadlineHit;
            }
            const Wait wait = waitSocket(client, false);
            if (wait == Wait::Failed) {
                const int error = WSAGetLastError();
                if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
                fault(Fault::Socket, "select (read) failed: " + std::to_string(error));
                return Io::Failed;
            }
            if (wait == Wait::Slice) continue;
            const int count = ::recv(client, buffer, sizeof(buffer), 0);
            if (count == 0) { ++clientGone_; return Io::ClientGone; }
            if (count < 0) {
                const int error = WSAGetLastError();
                if (error == WSAEWOULDBLOCK) continue;
                if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
                fault(Fault::Socket, "recv failed: " + std::to_string(error));
                return Io::Failed;
            }
            bytes_ += count;
            head.append(buffer, static_cast<std::size_t>(count));
            if (head.find("\r\n\r\n") != std::string::npos) return Io::Done;
            if (head.size() > 64 * 1024) {
                fault(Fault::Socket, "request head larger than 64 KiB");
                return Io::Failed;
            }
        }
    }

    Io sendAll(SOCKET client, const char* data, std::size_t size, Clock::time_point deadline)
    {
        std::size_t sent = 0;
        while (sent < size) {
            if (stopping_.load()) { ++stopInterrupts_; return Io::Stopped; }
            if (Clock::now() >= deadline) {
                fault(Fault::SendDeadline, "the reply was not fully sent within its deadline");
                return Io::DeadlineHit;
            }
            const std::size_t part = (std::min)(size - sent, static_cast<std::size_t>(64 * 1024));
            const int written = ::send(client, data + sent, static_cast<int>(part), 0);
            if (written > 0) {
                sent += static_cast<std::size_t>(written);
                continue;
            }
            const int error = WSAGetLastError();
            if (error == WSAEWOULDBLOCK) {
                ++sendStalls_;
                if (waitSocket(client, true) == Wait::Failed) {
                    const int waitError = WSAGetLastError();
                    if (isPeerGone(waitError)) { ++clientGone_; return Io::ClientGone; }
                    fault(Fault::Socket, "select (write) failed: " + std::to_string(waitError));
                    return Io::Failed;
                }
                continue;
            }
            if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
            fault(Fault::Socket, "send failed: " + std::to_string(error));
            return Io::Failed;
        }
        return Io::Done;
    }

    void handle(SOCKET client)
    {
        u_long nonBlocking = 1;
        if (::ioctlsocket(client, FIONBIO, &nonBlocking) != 0) {
            fault(Fault::Socket, "ioctlsocket(FIONBIO) on a client failed: " + std::to_string(WSAGetLastError()));
            return;
        }
        std::string head;
        if (readRequestHead(client, Clock::now() + std::chrono::milliseconds(options_.headBudgetMs), head) != Io::Done) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            heads_.push_back(head);
        }
        const int index = requests_.fetch_add(1);
        const CaptureReply& reply = replies_[static_cast<std::size_t>(index) < replies_.size()
                                                 ? static_cast<std::size_t>(index) : replies_.size() - 1];
        if (!reply.bytes.empty() &&
            sendAll(client, reply.bytes.data(), reply.bytes.size(), Clock::now() + std::chrono::milliseconds(options_.sendBudgetMs)) != Io::Done) {
            return;
        }
        if (options_.throwAfterFirstReply && index == 0) throw std::runtime_error("injected late worker exception");

        // Hold the connection open (bounded) until the client closes it, the hold time ends, or the fixture stops.
        const Clock::time_point holdDeadline = Clock::now() + std::chrono::milliseconds(reply.holdOpenMs);
        while (reply.holdOpenMs > 0 && Clock::now() < holdDeadline) {
            if (stopping_.load()) { ++stopInterrupts_; return; }
            const Wait wait = waitSocket(client, false);
            if (wait == Wait::Failed) return;
            if (wait == Wait::Ready) {
                char scratch[256];
                const int count = ::recv(client, scratch, sizeof(scratch), 0);
                if (count == 0) return;                                        // the client closed
                if (count < 0 && WSAGetLastError() != WSAEWOULDBLOCK) return;  // reset: expected after an abort
            }
        }
    }

    std::vector<CaptureReply> replies_;
    std::string bindAddress_;
    CaptureOptions options_;
    SOCKET listener_ {INVALID_SOCKET};
    unsigned short port_ {0};
    bool ready_ {false};
    bool listenerNonBlocking_ {false};
    std::atomic<bool> stopping_ {false};
    std::atomic<int> accepts_ {0};
    std::atomic<int> requests_ {0};
    std::atomic<long long> bytes_ {0};
    std::atomic<int> clientGone_ {0};
    std::atomic<int> stopInterrupts_ {0};
    std::atomic<int> sendStalls_ {0};
    std::atomic<int> headDeadline_ {0};
    std::atomic<int> sendDeadline_ {0};
    std::atomic<int> socketError_ {0};
    std::atomic<int> workerException_ {0};
    std::atomic<int> startFailure_ {0};
    mutable std::mutex mutex_;
    std::string failureText_;
    std::vector<std::string> heads_;
    std::thread worker_;
};

} // namespace ai::testing

#endif // _WIN32
