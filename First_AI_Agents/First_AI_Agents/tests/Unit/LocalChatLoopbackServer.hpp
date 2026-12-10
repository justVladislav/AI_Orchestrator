#pragma once

// L3-a loopback fixture (Windows / Winsock only): a scripted HTTP/1.1 server for ONE chat client, bound to 127.0.0.1 with an
// OS-chosen port. It CAPTURES every complete request (request line, head, body by Content-Length), answers with scripted raw
// bytes and can HOLD a reply until the test releases it or the client goes away. Nothing here reaches beyond the machine; it never
// uses 11434/11435 and never touches any real model server.
//
// Bounds (same rules as the accepted L1-4b fixture, written again for the request BODY):
//  * The listener is created before the worker, is non-blocking, is only read by the worker and is closed by finish()/the
//    destructor after the join. ALL waiting is select() in slices of kSliceMs, so the stop flag is seen every slice.
//  * Reading one request (head + body) has ONE total deadline, sending one reply has ONE total deadline, a HELD reply has its own
//    ceiling (holdBudgetMs). Reaching a ceiling is a fixture FAULT: a stand timeout is never counted as a product cancellation.
//  * Framing is strict: a request without Content-Length, with Transfer-Encoding, with a body above kMaxBody or with bytes beyond
//    Content-Length is a protocol fault. "Expect: 100-continue" is answered once so a client that waits for it is not stalled.
//
// Audit (valid after finish()): faults() has one counter per kind, workerFailed()/failureText() summarise them. NOT faults and
// counted separately: clientGone() (the peer closed/reset: what a product-side abort looks like) and stopInterrupts().

#ifdef _WIN32

#include "HttpPolicyLoopbackServer.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ai::testing {

struct ChatReply {
    /// Raw bytes sent after the whole request was received (status line, headers, body: all test-provided).
    std::string bytes;
    /// Do not send `bytes` until release() is called or the client disconnects (then nothing is sent).
    bool holdUntilReleased {false};
};

struct ChatCapturedRequest {
    std::string requestLine;   // e.g. "POST /prefix/v1/chat/completions HTTP/1.1"
    std::string head;          // request line + headers + the blank line
    std::string body;          // exactly Content-Length bytes
};

struct ChatFaultCounts {
    int headOrBodyDeadline {0};
    int sendDeadline {0};
    int holdDeadline {0};
    int protocol {0};
    int socketError {0};
    int workerException {0};
    int startFailure {0};

    [[nodiscard]] int total() const noexcept
    {
        return headOrBodyDeadline + sendDeadline + holdDeadline + protocol + socketError + workerException + startFailure;
    }
};

struct ChatServerOptions {
    int requestBudgetMs {5000};
    int sendBudgetMs {8000};
    int holdBudgetMs {30000};
};

class LocalChatLoopbackServer {
public:
    explicit LocalChatLoopbackServer(std::vector<ChatReply> replies, ChatServerOptions options = {});
    ~LocalChatLoopbackServer();
    LocalChatLoopbackServer(const LocalChatLoopbackServer&) = delete;
    LocalChatLoopbackServer& operator=(const LocalChatLoopbackServer&) = delete;

    /// Stops the worker (noticed within one slice), joins it and closes the listener. Idempotent.
    void finish() noexcept;

    [[nodiscard]] bool ready() const noexcept { return ready_; }
    [[nodiscard]] bool listenerNonBlocking() const noexcept { return listenerNonBlocking_; }
    [[nodiscard]] unsigned short port() const noexcept { return port_; }
    /// "http://127.0.0.1:<port><path>" - the address a provider record stores (path e.g. "/prefix/v1", or "" for none).
    [[nodiscard]] std::string base(const std::string& path = "") const;

    /// Lets ONE held reply go. A release made before the hold starts is not lost.
    void release() noexcept { ++releaseTokens_; }

    [[nodiscard]] int accepts() const noexcept { return accepts_.load(); }
    /// Complete requests (head AND body) received: the barrier that "the POST was actually accepted".
    [[nodiscard]] int requests() const noexcept { return requests_.load(); }
    [[nodiscard]] int repliesSent() const noexcept { return repliesSent_.load(); }
    [[nodiscard]] int clientGone() const noexcept { return clientGone_.load(); }
    [[nodiscard]] int stopInterrupts() const noexcept { return stopInterrupts_.load(); }

    [[nodiscard]] ChatFaultCounts faults() const noexcept;
    [[nodiscard]] bool workerFailed() const noexcept { return faults().total() != 0; }
    /// The safe reason of the first fault (fixed phrases and Winsock error numbers, never request or response bytes).
    [[nodiscard]] std::string failureText() const;
    [[nodiscard]] std::vector<ChatCapturedRequest> captured() const;

    /// Waits (bounded polling) until `requests() >= count`. False on timeout.
    [[nodiscard]] bool waitForRequests(int count, std::chrono::milliseconds limit) const;

private:
    enum class Io { Done, ClientGone, Stopped, DeadlineHit, Failed };
    enum class Fault { RequestDeadline, SendDeadline, HoldDeadline, Protocol, Socket, Exception, Start };

    void serve();
    void handle(SOCKET client);
    void fault(Fault kind, const std::string& reason);
    void closeListener() noexcept;

    std::vector<ChatReply> replies_;
    ChatServerOptions options_;
    SOCKET listener_ {INVALID_SOCKET};
    unsigned short port_ {0};
    bool ready_ {false};
    bool listenerNonBlocking_ {false};
    std::atomic<bool> stopping_ {false};
    std::atomic<int> releaseTokens_ {0};
    std::atomic<int> accepts_ {0};
    std::atomic<int> requests_ {0};
    std::atomic<int> repliesSent_ {0};
    std::atomic<int> clientGone_ {0};
    std::atomic<int> stopInterrupts_ {0};
    std::atomic<int> requestDeadline_ {0};
    std::atomic<int> sendDeadline_ {0};
    std::atomic<int> holdDeadline_ {0};
    std::atomic<int> protocol_ {0};
    std::atomic<int> socketError_ {0};
    std::atomic<int> workerException_ {0};
    std::atomic<int> startFailure_ {0};
    mutable std::mutex mutex_;
    std::string failureText_;
    std::vector<ChatCapturedRequest> captured_;
    std::thread worker_;

    Io readRequest(SOCKET client, ChatCapturedRequest& out);
    Io sendAll(SOCKET client, const std::string& bytes);
    Io holdUntilReleasedOrGone(SOCKET client);
};

} // namespace ai::testing

#endif // _WIN32
