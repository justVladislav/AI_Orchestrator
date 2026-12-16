#pragma once

// Private implementation detail of HttpClient: receives one attempt's response (headers and body), enforces the
// optional body-size limit BEFORE bytes are appended, and records its own first cause for stopping the transfer.
// No curl.h here: the libcurl callbacks are thin trampolines inside the .cpp. Everything the callbacks do is
// noexcept and allocation-failure safe: an exception never crosses the C ABI, it becomes a latched cause.

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace ai::http::detail {

/// The receiver's own, first reason for aborting the transfer. Never overwritten once set.
enum class ReceiveStop {
    None,
    ResponseLimit,    // the next body portion would have exceeded the configured limit (nothing of it was added)
    CallbackFailure,  // arithmetic failure, null data, or an exception while capturing body/headers
};

/// Where a CallbackFailure happened; selects a fixed, safe error text (never an exception message or payload).
enum class ReceiveStage {
    None,
    BodyArithmetic,
    BodyCapture,
    HeaderCapture,
};

/// Required libcurl options for receiving; a failure to install any of them refuses the request before perform.
enum class ReceiveSetupStep {
    BodyFunction,
    BodyData,
    HeaderFunction,
    HeaderData,
};

inline constexpr int kReceiveSetupStepCount = 4;

[[nodiscard]] const char* receiveSetupStepName(ReceiveSetupStep step) noexcept;
[[nodiscard]] const char* receiveStageText(ReceiveStage stage) noexcept;

enum class BodyChunkVerdict {
    Accept,
    LimitExceeded,      // the portion does not fit into the remaining allowance
    ArithmeticFailure,  // size*count or current+portion would overflow size_t
};

/// Pure decision for one body portion of `size * count` bytes when `currentSize` bytes are already stored.
/// The product is checked for overflow before it is computed; `chunkBytes` is set whenever the product fits (also when
/// the verdict is an overflow of the stored size) and left untouched when the product itself overflows.
/// A limit of 0 allows an empty body and refuses the first byte; an empty portion is always acceptable.
[[nodiscard]] BodyChunkVerdict judgeBodyChunk(
    std::size_t size,
    std::size_t count,
    std::optional<std::size_t> limit,
    std::size_t currentSize,
    std::size_t& chunkBytes) noexcept;

/// One transport attempt's receive state. Declare it before the easy handle so it outlives the handle.
class ResponseReceiver {
public:
    explicit ResponseReceiver(std::optional<std::size_t> limit) noexcept;

    ResponseReceiver(const ResponseReceiver&) = delete;
    ResponseReceiver& operator=(const ResponseReceiver&) = delete;

    /// Installs the body/header callbacks and their data. Returns the first step that failed, or nothing.
    [[nodiscard]] std::optional<ReceiveSetupStep> install(void* easyHandle) noexcept;

    /// The write-callback contract: returns `size * count` to accept, anything else to abort the transfer.
    [[nodiscard]] std::size_t acceptBody(const char* data, std::size_t size, std::size_t count) noexcept;
    [[nodiscard]] std::size_t acceptHeader(const char* data, std::size_t size, std::size_t count) noexcept;

    [[nodiscard]] ReceiveStop stop() const noexcept { return stop_; }
    [[nodiscard]] ReceiveStage stage() const noexcept { return stage_; }
    [[nodiscard]] std::size_t bodySize() const noexcept { return body_.size(); }
    [[nodiscard]] std::optional<std::size_t> limit() const noexcept { return limit_; }

    /// Moves the collected data out. The caller publishes the body only for a completed transfer.
    [[nodiscard]] std::string takeBody() noexcept { return std::move(body_); }
    [[nodiscard]] std::unordered_map<std::string, std::string> takeHeaders() noexcept { return std::move(headers_); }

private:
    void latch(ReceiveStop cause, ReceiveStage stage) noexcept;

    std::optional<std::size_t> limit_;
    std::string body_;
    std::unordered_map<std::string, std::string> headers_;
    ReceiveStop stop_ {ReceiveStop::None};
    ReceiveStage stage_ {ReceiveStage::None};
};

// ---- test seams (thread-local, RAII; reachable only through this private header) ---------------------------------

/// While alive, the next receive-setup `step` on this thread reports failure (the real option is not applied).
class ScopedReceiveSetupFailure {
public:
    explicit ScopedReceiveSetupFailure(ReceiveSetupStep step) noexcept;
    ~ScopedReceiveSetupFailure();
    ScopedReceiveSetupFailure(const ScopedReceiveSetupFailure&) = delete;
    ScopedReceiveSetupFailure& operator=(const ScopedReceiveSetupFailure&) = delete;

private:
    bool hadPrevious_;
    ReceiveSetupStep previous_;
};

/// While alive, capturing a body portion (BodyCapture) or a header line (HeaderCapture) on this thread throws a
/// std::runtime_error carrying `what`, from inside the guarded capture code. Used to prove that nothing escapes the C
/// callback and that the text never reaches the published error.
class ScopedReceiveCaptureFailure {
public:
    ScopedReceiveCaptureFailure(ReceiveStage stage, std::string what);
    ~ScopedReceiveCaptureFailure();
    ScopedReceiveCaptureFailure(const ScopedReceiveCaptureFailure&) = delete;
    ScopedReceiveCaptureFailure& operator=(const ScopedReceiveCaptureFailure&) = delete;

private:
    bool hadPrevious_;
    ReceiveStage previousStage_;
    std::string previousWhat_;
};

} // namespace ai::http::detail
