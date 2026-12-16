#include "CurlResponseReceiver.hpp"

#include <curl/curl.h>

#include <limits>
#include <stdexcept>

namespace ai::http::detail {

namespace {

constexpr std::size_t kMaxSize = (std::numeric_limits<std::size_t>::max)();

struct ReceiveSetupSeam {
    bool active {false};
    ReceiveSetupStep step {ReceiveSetupStep::BodyFunction};
};

struct CaptureFailureSeam {
    bool active {false};
    ReceiveStage stage {ReceiveStage::None};
    std::string what;
};

thread_local ReceiveSetupSeam tlsReceiveSetup;
thread_local CaptureFailureSeam tlsCaptureFailure;

// A write callback reports success by returning exactly the number of bytes it was given; any other value aborts the
// transfer. Return a value that can never equal the portion size (also for an empty or enormous portion).
std::size_t abortFor(std::size_t chunkBytes) noexcept
{
    return chunkBytes != 0 ? 0 : 1;
}

void throwIfCaptureFailureInjected(ReceiveStage stage)
{
    if (tlsCaptureFailure.active && tlsCaptureFailure.stage == stage) {
        throw std::runtime_error(tlsCaptureFailure.what);
    }
}

bool isBlank(char ch) noexcept
{
    return ch == ' ' || ch == '\t';
}

bool isLineEnd(char ch) noexcept
{
    return ch == '\r' || ch == '\n';
}

// Same shape as the trimming the transport always applied to header lines: trailing CR/LF/blank, leading blank.
std::string trimmed(std::string value)
{
    while (!value.empty() && (isLineEnd(value.back()) || isBlank(value.back()))) {
        value.pop_back();
    }
    std::size_t start = 0;
    while (start < value.size() && isBlank(value[start])) {
        ++start;
    }
    if (start > 0) {
        value.erase(0, start);
    }
    return value;
}

std::size_t bodyTrampoline(char* contents, std::size_t size, std::size_t count, void* userData) noexcept
{
    return static_cast<ResponseReceiver*>(userData)->acceptBody(contents, size, count);
}

std::size_t headerTrampoline(char* buffer, std::size_t size, std::size_t count, void* userData) noexcept
{
    return static_cast<ResponseReceiver*>(userData)->acceptHeader(buffer, size, count);
}

bool setReceiveOption(void* handle, ReceiveSetupStep step, CURLoption option, void* value) noexcept
{
    if (tlsReceiveSetup.active && tlsReceiveSetup.step == step) {
        return false;
    }
    return curl_easy_setopt(handle, option, value) == CURLE_OK;
}

template <typename Function>
bool setReceiveFunction(void* handle, ReceiveSetupStep step, CURLoption option, Function function) noexcept
{
    if (tlsReceiveSetup.active && tlsReceiveSetup.step == step) {
        return false;
    }
    return curl_easy_setopt(handle, option, function) == CURLE_OK;
}

} // namespace

const char* receiveSetupStepName(ReceiveSetupStep step) noexcept
{
    switch (step) {
    case ReceiveSetupStep::BodyFunction: return "response body callback";
    case ReceiveSetupStep::BodyData: return "response body state";
    case ReceiveSetupStep::HeaderFunction: return "response header callback";
    case ReceiveSetupStep::HeaderData: return "response header state";
    }
    return "unknown receive step";
}

const char* receiveStageText(ReceiveStage stage) noexcept
{
    switch (stage) {
    case ReceiveStage::None: return "unknown stage";
    case ReceiveStage::BodyArithmetic: return "body size arithmetic";
    case ReceiveStage::BodyCapture: return "body capture";
    case ReceiveStage::HeaderCapture: return "header capture";
    }
    return "unknown stage";
}

BodyChunkVerdict judgeBodyChunk(
    std::size_t size,
    std::size_t count,
    std::optional<std::size_t> limit,
    std::size_t currentSize,
    std::size_t& chunkBytes) noexcept
{
    // The product is validated before it is computed, so it never wraps.
    if (size != 0 && count > kMaxSize / size) {
        return BodyChunkVerdict::ArithmeticFailure;
    }
    chunkBytes = size * count;

    if (limit.has_value()) {
        const std::size_t remaining = currentSize >= *limit ? 0 : *limit - currentSize;
        if (chunkBytes > remaining) {
            return BodyChunkVerdict::LimitExceeded;
        }
    }

    // Without a limit the stored size itself must stay representable.
    if (chunkBytes > kMaxSize - currentSize) {
        return BodyChunkVerdict::ArithmeticFailure;
    }
    return BodyChunkVerdict::Accept;
}

ResponseReceiver::ResponseReceiver(std::optional<std::size_t> limit) noexcept
    : limit_(limit)
{
}

void ResponseReceiver::latch(ReceiveStop cause, ReceiveStage stage) noexcept
{
    if (stop_ == ReceiveStop::None) {
        stop_ = cause;
        stage_ = stage;
    }
}

std::optional<ReceiveSetupStep> ResponseReceiver::install(void* easyHandle) noexcept
{
    // Data before function: a handle never has a callback without its state.
    if (!setReceiveOption(easyHandle, ReceiveSetupStep::BodyData, CURLOPT_WRITEDATA, this)) {
        return ReceiveSetupStep::BodyData;
    }
    if (!setReceiveOption(easyHandle, ReceiveSetupStep::HeaderData, CURLOPT_HEADERDATA, this)) {
        return ReceiveSetupStep::HeaderData;
    }
    if (!setReceiveFunction(easyHandle, ReceiveSetupStep::HeaderFunction, CURLOPT_HEADERFUNCTION, &headerTrampoline)) {
        return ReceiveSetupStep::HeaderFunction;
    }
    if (!setReceiveFunction(easyHandle, ReceiveSetupStep::BodyFunction, CURLOPT_WRITEFUNCTION, &bodyTrampoline)) {
        return ReceiveSetupStep::BodyFunction;
    }
    return std::nullopt;
}

std::size_t ResponseReceiver::acceptBody(const char* data, std::size_t size, std::size_t count) noexcept
{
    std::size_t chunk = 0;
    const BodyChunkVerdict verdict = judgeBodyChunk(size, count, limit_, body_.size(), chunk);

    // The first own cause is final: once set, no further bytes are taken and the cause is never rewritten.
    if (stop_ != ReceiveStop::None) {
        return abortFor(verdict == BodyChunkVerdict::ArithmeticFailure ? 0 : chunk);
    }

    if (verdict == BodyChunkVerdict::ArithmeticFailure) {
        latch(ReceiveStop::CallbackFailure, ReceiveStage::BodyArithmetic);
        return abortFor(0);
    }
    if (verdict == BodyChunkVerdict::LimitExceeded) {
        // Decided before anything of the portion is appended.
        latch(ReceiveStop::ResponseLimit, ReceiveStage::None);
        return abortFor(chunk);
    }
    if (chunk == 0) {
        return 0;   // an empty portion is legal and changes nothing
    }
    if (data == nullptr) {
        latch(ReceiveStop::CallbackFailure, ReceiveStage::BodyCapture);
        return abortFor(chunk);
    }

    try {
        throwIfCaptureFailureInjected(ReceiveStage::BodyCapture);
        body_.append(data, chunk);
    } catch (...) {
        // No exception text is kept: only the fixed stage is latched, without allocating.
        latch(ReceiveStop::CallbackFailure, ReceiveStage::BodyCapture);
        return abortFor(chunk);
    }
    return chunk;
}

std::size_t ResponseReceiver::acceptHeader(const char* data, std::size_t size, std::size_t count) noexcept
{
    if (size != 0 && count > kMaxSize / size) {
        latch(ReceiveStop::CallbackFailure, ReceiveStage::HeaderCapture);
        return abortFor(0);
    }
    const std::size_t total = size * count;

    if (stop_ != ReceiveStop::None) {
        return abortFor(total);
    }
    if (total == 0) {
        return 0;
    }
    if (data == nullptr) {
        latch(ReceiveStop::CallbackFailure, ReceiveStage::HeaderCapture);
        return abortFor(total);
    }

    try {
        throwIfCaptureFailureInjected(ReceiveStage::HeaderCapture);

        // Header lines are captured for diagnostics; request headers (credentials) never pass through here. The
        // body limit does not apply to them.
        const std::string line = trimmed(std::string(data, total));
        if (line.empty() || line.starts_with("HTTP/")) {
            return total;
        }
        const std::size_t separator = line.find(':');
        if (separator == std::string::npos) {
            return total;
        }
        const std::string name = trimmed(line.substr(0, separator));
        const std::string value = trimmed(line.substr(separator + 1));
        if (!name.empty()) {
            headers_[name] = value;
        }
    } catch (...) {
        latch(ReceiveStop::CallbackFailure, ReceiveStage::HeaderCapture);
        return abortFor(total);
    }
    return total;
}

// ---- test seams --------------------------------------------------------------------------------------------------

ScopedReceiveSetupFailure::ScopedReceiveSetupFailure(ReceiveSetupStep step) noexcept
    : hadPrevious_(tlsReceiveSetup.active)
    , previous_(tlsReceiveSetup.step)
{
    tlsReceiveSetup.active = true;
    tlsReceiveSetup.step = step;
}

ScopedReceiveSetupFailure::~ScopedReceiveSetupFailure()
{
    tlsReceiveSetup.active = hadPrevious_;
    tlsReceiveSetup.step = previous_;
}

ScopedReceiveCaptureFailure::ScopedReceiveCaptureFailure(ReceiveStage stage, std::string what)
    : hadPrevious_(tlsCaptureFailure.active)
    , previousStage_(tlsCaptureFailure.stage)
    , previousWhat_(tlsCaptureFailure.what)
{
    tlsCaptureFailure.active = true;
    tlsCaptureFailure.stage = stage;
    tlsCaptureFailure.what = std::move(what);
}

ScopedReceiveCaptureFailure::~ScopedReceiveCaptureFailure()
{
    tlsCaptureFailure.active = hadPrevious_;
    tlsCaptureFailure.stage = previousStage_;
    tlsCaptureFailure.what = std::move(previousWhat_);
}

} // namespace ai::http::detail
