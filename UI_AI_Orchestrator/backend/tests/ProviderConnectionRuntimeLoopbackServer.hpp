#pragma once

// L1-5d: a self-contained loopback HTTP stand for the runtime shutdown measurements (Windows / Winsock only; the target that uses it is
// registered on Windows only). No Qt and no product logic. All Winsock types live in the .cpp (pimpl), so this header can be included
// before or after anything else.
//
// What it does: listens on the literal 127.0.0.1 with an OS-chosen port; serves exactly ONE `GET /v1/models HTTP/1.1` (no
// Authorization, no body) per scenario. Two modes:
//   - FullReply:      a complete HTTP 200 answer with Content-Length, then the connection is closed (a normal fast server);
//   - PrefixThenHold: valid HTTP 200 headers that DECLARE the full Content-Length plus only a PREFIX of the body; the barrier
//                     `responsePrefixSentAtMs()` is published only AFTER the headers and the prefix were SUCCESSFULLY sent; then the
//                     connection is held open WITHOUT completing the message and without closing the socket, until the peer closes or
//                     resets it (an expected event, NOT a fault), the stand is stopped by the test (after the measured step), or the
//                     absolute hold deadline (30 s by default, longer than the product's 10 s) passes (that is a FAULT).
//
// Bounds: the listener and every accepted socket are non-blocking BEFORE any wait or I/O; every wait is a select() slice of at most 50 ms
// that also looks at the stop flag; every stage has ONE absolute deadline (no refreshed trickle budget). Nothing is detached, no socket
// is closed from another thread to wake the worker, and the worker never waits for a UI callback.
//
// Audit: faults() is final only after stop() (which joins the worker). Faults are start/socket/head/send/hold-deadline failures, a worker
// exception, and UNEXPECTED TRAFFIC (a second connection, a wrong request line, an Authorization header, a request body). A client close or
// reset while the stand holds the connection is counted separately (peerClosed) and is never a fault. Only fixed labels and counters are
// kept: never a request/response dump and never an exception message.

#ifdef _WIN32

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace ai::testing::slow {

/// Milliseconds on the steady clock since the first call in this process: the single time base of the stand and of the test.
[[nodiscard]] long long steadyMs();

enum class ServerMode { FullReply, PrefixThenHold };

struct ServerOptions {
    ServerMode mode = ServerMode::FullReply;
    std::string body;                         // the full JSON body that the headers declare
    std::size_t prefixBodyBytes = 8;          // PrefixThenHold: how many body bytes are sent before holding
    int headDeadlineMs = 10000;               // absolute, from the accept
    int sendDeadlineMs = 10000;               // absolute, per send stage
    int holdDeadlineMs = 30000;               // absolute, from the successful prefix send; longer than the product's 10 s
    // TEST-ONLY controls of the stand's own fault logic (never set by the measured scenarios S1-S5):
    bool throwAfterPrefix = false;            // PrefixThenHold: throw in the worker right AFTER the prefix barrier was published
};

/// TEST-ONLY control client: connects to 127.0.0.1:port, sends one valid `GET /v1/models HTTP/1.1` (no Authorization, no body) and reads
/// (non-blocking, 50 ms slices, ONE absolute limit) until the peer closes or resets the connection or the limit passes.
struct ProbeResult {
    bool connected = false;
    bool requestSent = false;
    std::size_t bytesReceived = 0;
    bool closeObserved = false;   // the stand's side closed (orderly or reset)
    bool timedOut = false;
    long long closeAtMs = -1;
};
[[nodiscard]] ProbeResult runProbeClient(unsigned short port, int limitMs);

struct ServerFaults {
    int start = 0;
    int socketError = 0;
    int headDeadline = 0;
    int sendDeadline = 0;
    int holdDeadline = 0;
    int workerException = 0;
    int unexpectedTraffic = 0;
    [[nodiscard]] int total() const noexcept
    {
        return start + socketError + headDeadline + sendDeadline + holdDeadline + workerException + unexpectedTraffic;
    }
};

class SlowLoopbackServer {
public:
    explicit SlowLoopbackServer(ServerOptions options);
    ~SlowLoopbackServer();
    SlowLoopbackServer(const SlowLoopbackServer&) = delete;
    SlowLoopbackServer& operator=(const SlowLoopbackServer&) = delete;

    [[nodiscard]] bool ready() const noexcept;
    [[nodiscard]] unsigned short port() const noexcept;
    /// "http://127.0.0.1:<port>/v1" and "http://127.0.0.1:<port>/v1/models"
    [[nodiscard]] std::string base() const;
    [[nodiscard]] std::string url() const;

    // Barriers / timestamps (steadyMs(); -1 until published; readable from any thread).
    /// Published AFTER the headers and the prefix were successfully sent (PrefixThenHold only).
    [[nodiscard]] long long responsePrefixSentAtMs() const noexcept;
    /// Published after the complete answer was successfully sent (FullReply only).
    [[nodiscard]] long long fullReplySentAtMs() const noexcept;
    /// The client closed or reset the connection while it was held (an expected event).
    [[nodiscard]] long long peerClosedAtMs() const noexcept;
    /// The request head was received and validated.
    [[nodiscard]] long long requestReceivedAtMs() const noexcept;

    // Counters.
    [[nodiscard]] int accepts() const noexcept;
    [[nodiscard]] int requests() const noexcept;
    [[nodiscard]] bool sawAuthorization() const noexcept;
    [[nodiscard]] long long requestBodyBytes() const noexcept;
    /// The request LINES only (never headers or bodies).
    [[nodiscard]] std::vector<std::string> requestLines() const;
    /// True when the stand ended the hold because it was told to stop (not a fault).
    [[nodiscard]] bool stoppedWhileHolding() const noexcept;

    /// Stops the worker (it notices within one 50 ms slice), joins it and closes the listener. Idempotent. Call it only AFTER the measured
    /// step of a scenario.
    void stop();
    /// Final faults (valid after stop()).
    [[nodiscard]] ServerFaults faults() const noexcept;
    /// Fixed labels of the first fault ("" when none).
    [[nodiscard]] std::string faultLabel() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ai::testing::slow

#endif  // _WIN32
