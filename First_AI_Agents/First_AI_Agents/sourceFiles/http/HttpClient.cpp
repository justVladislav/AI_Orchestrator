#include "ai/http/HttpClient.hpp"

#include "ai/http/HttpRetryPolicy.hpp"
#include "ai/http/HttpTimeout.hpp"

#include "detail/CurlConnectPolicy.hpp"
#include "detail/CurlResponseReceiver.hpp"

#include <curl/curl.h>

#include <array>
#include <chrono>
#include <cctype>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

namespace ai::http {

namespace {

class CurlGlobal {
public:
    CurlGlobal()
        : code_(curl_global_init(CURL_GLOBAL_DEFAULT))
    {
    }

    CurlGlobal(const CurlGlobal&) = delete;
    CurlGlobal& operator=(const CurlGlobal&) = delete;

    ~CurlGlobal()
    {
        if (code_ == CURLE_OK) {
            curl_global_cleanup();
        }
    }

    [[nodiscard]] CURLcode code() const noexcept
    {
        return code_;
    }

private:
    CURLcode code_;
};

class CurlHandle {
public:
    CurlHandle()
        : handle_(curl_easy_init())
    {
    }

    CurlHandle(const CurlHandle&) = delete;
    CurlHandle& operator=(const CurlHandle&) = delete;

    ~CurlHandle()
    {
        if (handle_ != nullptr) {
            curl_easy_cleanup(handle_);
        }
    }

    [[nodiscard]] CURL* get() const noexcept
    {
        return handle_;
    }

private:
    CURL* handle_;
};

class CurlHeaderList {
public:
    CurlHeaderList() = default;

    CurlHeaderList(const CurlHeaderList&) = delete;
    CurlHeaderList& operator=(const CurlHeaderList&) = delete;

    ~CurlHeaderList()
    {
        if (headers_ != nullptr) {
            curl_slist_free_all(headers_);
        }
    }

    [[nodiscard]] curl_slist* get() const noexcept
    {
        return headers_;
    }

    [[nodiscard]] bool append(const std::string& header)
    {
        curl_slist* updated = curl_slist_append(headers_, header.c_str());
        if (updated == nullptr) {
            return false;
        }

        headers_ = updated;
        return true;
    }

private:
    curl_slist* headers_ {nullptr};
};

const CurlGlobal& curlGlobal()
{
    // libcurl requires process-wide initialization before any easy handle is
    // created. A function-local static keeps the setup lazy and shared by all
    // providers that use this transport boundary.
    static const CurlGlobal global;
    return global;
}

std::string toLower(std::string_view value)
{
    std::string result;
    result.reserve(value.size());
    for (const char ch : value) {
        result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return result;
}

std::string extractHost(std::string_view endpoint)
{
    const std::size_t schemeEnd = endpoint.find("://");
    if (schemeEnd == std::string_view::npos) {
        return {};
    }

    const std::size_t authorityStart = schemeEnd + 3;
    const std::size_t authorityEnd = endpoint.find_first_of("/?#", authorityStart);
    std::string authority(endpoint.substr(
        authorityStart,
        authorityEnd == std::string_view::npos ? std::string_view::npos : authorityEnd - authorityStart));

    const std::size_t userInfoEnd = authority.rfind('@');
    if (userInfoEnd != std::string::npos) {
        authority.erase(0, userInfoEnd + 1);
    }

    if (authority.starts_with('[')) {
        const std::size_t bracketEnd = authority.find(']');
        if (bracketEnd == std::string::npos) {
            return {};
        }
        return toLower(std::string_view {authority}.substr(1, bracketEnd - 1));
    }

    const std::size_t portStart = authority.find(':');
    if (portStart != std::string::npos) {
        authority.erase(portStart);
    }

    return toLower(authority);
}

bool isLocalhostEndpoint(std::string_view endpoint)
{
    const std::string lower = toLower(endpoint);
    if (!lower.starts_with("http://")) {
        return false;
    }

    const std::string host = extractHost(lower);
    return host == "localhost" || host == "127.0.0.1" || host == "::1";
}

bool isSecureEndpoint(std::string_view endpoint)
{
    // Provider API keys travel in headers, so remote endpoints must use TLS.
    // Plain HTTP is reserved for local development servers where TLS is often
    // intentionally absent.
    const std::string lower = toLower(endpoint);
    return lower.starts_with("https://") || isLocalhostEndpoint(endpoint);
}

long toCurlMilliseconds(std::chrono::milliseconds timeout, std::string_view timeoutName)
{
    if (timeout.count() <= 0) {
        throw std::invalid_argument(
            "Invalid HTTP " + std::string(timeoutName)
            + " timeout value: expected a positive duration.");
    }

    if (timeout.count() > (std::numeric_limits<long>::max)()) {
        throw std::out_of_range(
            "Invalid HTTP " + std::string(timeoutName)
            + " timeout value: milliseconds value is too large for libcurl.");
    }

    return static_cast<long>(timeout.count());
}

HttpResponse makeTransportError(std::string message, TransportFailure failure = TransportFailure::Other)
{
    HttpResponse response {
        0,
        {},
        {},
        std::move(message)
    };
    response.transportFailure = failure;
    return response;
}

// A mandatory receive callback/state option could not be installed: the request is not performed, and there is no
// fallback to an uncontrolled receive. Same cause as a failed guard step, so the same typed reason.
HttpResponse makeReceiveSetupRefusal(detail::ReceiveSetupStep failedStep)
{
    return makeTransportError(
        std::string {"transport refused: could not install the "} + detail::receiveSetupStepName(failedStep)
            + "; request not sent",
        TransportFailure::RefusedByPolicy);
}

// A mandatory restriction (connect guard / proxy switch) could not be installed. Nothing was sent and libcurl was
// never asked to perform, so there is no native code to report. The text names the step, never a request value.
HttpResponse makeSetupRefusal(detail::SetupStep failedStep)
{
    return makeTransportError(
        std::string {"transport refused by connect policy: could not install the "}
            + detail::setupStepName(failedStep) + "; request not sent",
        TransportFailure::RefusedByPolicy);
}

std::string secondsText(std::chrono::milliseconds timeout)
{
    std::ostringstream output;
    if (timeout.count() % 1000 == 0) {
        output << (timeout.count() / 1000) << " seconds";
    } else {
        output << timeout.count() << " ms";
    }
    return output.str();
}

std::string curlErrorMessage(
    CURLcode code,
    const std::array<char, CURL_ERROR_SIZE>& errorBuffer,
    std::chrono::milliseconds connectTimeout,
    std::optional<std::chrono::milliseconds> totalTimeout)
{
    std::ostringstream message;
    if (code == CURLE_OPERATION_TIMEDOUT) {
        if (totalTimeout.has_value()) {
            message << "transport timeout: request exceeded total timeout of "
                    << secondsText(*totalTimeout)
                    << " (connect timeout: "
                    << secondsText(connectTimeout)
                    << ")";
        } else {
            message << "transport timeout: connection exceeded connect timeout of "
                    << secondsText(connectTimeout);
        }
    } else {
        message << "curl error " << static_cast<int>(code);
    }

    if (errorBuffer[0] != '\0') {
        message << ": " << errorBuffer.data();
    } else {
        message << ": " << curl_easy_strerror(code);
    }

    return message.str();
}

int transferProgressCallback(
    void* userData,
    curl_off_t,
    curl_off_t,
    curl_off_t,
    curl_off_t)
{
    const auto* cancellationRequested =
        static_cast<const std::function<bool()>*>(userData);
    if (cancellationRequested == nullptr || !*cancellationRequested) {
        return 0;
    }
    try {
        return (*cancellationRequested)() ? 1 : 0;
    } catch (...) {
        // Exceptions must never cross libcurl's C callback boundary. Treat a
        // broken cancellation probe as a request to abort safely.
        return 1;
    }
}

bool appendHeaders(const std::unordered_map<std::string, std::string>& headers, CurlHeaderList& curlHeaders)
{
    for (const auto& [name, value] : headers) {
        if (!curlHeaders.append(name + ": " + value)) {
            return false;
        }
    }

    return true;
}

// Retry parameters for transient provider/network failures (transport
// errors, HTTP 429, HTTP 5xx). Three attempts with linear 1s/2s backoff caps
// worst-case added latency at 3s while giving genuinely transient failures
// (e.g. the 502 seen in production) a real chance to succeed on retry.
constexpr int kMaxAttempts = 3;
constexpr std::chrono::milliseconds kRetryBaseDelay {1000};

HttpResponse performRequest(const HttpRequest& request)
{
    if (!isSecureEndpoint(request.url)) {
        return makeTransportError("HTTP endpoint must use HTTPS unless the host is localhost.");
    }

    const CurlGlobal& global = curlGlobal();
    if (global.code() != CURLE_OK) {
        return makeTransportError(std::string {"curl_global_init failed: "} + curl_easy_strerror(global.code()));
    }

    // Declared BEFORE the handle so they outlive it: the close-socket callback may still run, with this state as its
    // data, while curl_easy_cleanup tears the handle down; the resolve list likewise stays valid for the handle.
    detail::ConnectGuardState guardState;
    CurlHeaderList resolveList;
    // One receive state per attempt: nothing (body, headers, own stop cause) is shared between retries.
    detail::ResponseReceiver receiver(request.maxResponseBytes);

    CurlHandle curl;
    if (curl.get() == nullptr) {
        return makeTransportError("curl_easy_init failed");
    }

    CurlHeaderList curlHeaders;
    if (!appendHeaders(request.headers, curlHeaders)) {
        return makeTransportError("Failed to allocate curl request headers");
    }

    std::array<char, CURL_ERROR_SIZE> errorBuffer {};

    const std::string method = request.method.empty() ? "GET" : request.method;
    const std::chrono::milliseconds connectTimeout =
        request.connectTimeout.value_or(defaultConnectTimeout());
    const std::optional<std::chrono::milliseconds> totalTimeout =
        request.disableTotalTimeout
        ? std::nullopt
        : std::optional<std::chrono::milliseconds> {
              request.totalTimeout.value_or(defaultTotalTimeout())};

    long connectTimeoutMs = 0;
    long totalTimeoutMs = 0;
    try {
        connectTimeoutMs = toCurlMilliseconds(connectTimeout, "connect");
        if (totalTimeout.has_value()) {
            totalTimeoutMs = toCurlMilliseconds(*totalTimeout, "total");
        }
    } catch (const std::exception& ex) {
        return makeTransportError(ex.what());
    }

    // Mandatory restrictions come first and are fail-closed: if one cannot be installed the request ends here, before
    // libcurl is asked to perform, with no fallback to an unrestricted transfer. LoopbackOnly also forces the proxy
    // off, whatever useEnvironmentProxy says: through a proxy the connected peer would no longer be the checked one.
    const bool loopbackOnly = request.connectPolicy == ConnectPolicy::LoopbackOnly;
    if (loopbackOnly) {
        if (const auto failedStep = detail::installLoopbackGuard(curl.get(), guardState)) {
            return makeSetupRefusal(*failedStep);
        }
    }
    if (loopbackOnly || !request.useEnvironmentProxy) {
        if (const auto failedStep = detail::disableEnvironmentProxy(curl.get())) {
            return makeSetupRefusal(*failedStep);
        }
    }

    // Test seam only (private header): pin the name resolution so a test can reach the guard with an address the
    // string filters would never produce. It never replaces the guard above.
    if (const auto resolveEntry = detail::currentResolveEntry()) {
        if (!resolveList.append(*resolveEntry)
            || curl_easy_setopt(curl.get(), CURLOPT_RESOLVE, resolveList.get()) != CURLE_OK) {
            return makeTransportError("Failed to install the test resolve override");
        }
    }

    // Response receiving is installed fail-closed too: the body limit and the safe callbacks are not optional.
    if (const auto failedReceiveStep = receiver.install(curl.get())) {
        return makeReceiveSetupRefusal(*failedReceiveStep);
    }

    curl_easy_setopt(curl.get(), CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_CUSTOMREQUEST, method.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, curlHeaders.get());
    curl_easy_setopt(curl.get(), CURLOPT_ERRORBUFFER, errorBuffer.data());
    // The connect timeout covers only connection establishment. The total
    // timeout covers the entire non-streaming request, including model work.
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, connectTimeoutMs);
    if (totalTimeout.has_value()) {
        curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, totalTimeoutMs);
    }
    if (request.cancellationRequested) {
        curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, transferProgressCallback);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &request.cancellationRequested);
    }
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
    // Keep TLS verification explicit because both OpenAI and Anthropic send
    // credentials in headers and rely on the transport layer for confidentiality.
    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "AiOrchestrator/0.1");

    if (!request.body.empty() || method == "POST" || method == "PUT" || method == "PATCH") {
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, request.body.data());
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
    }

    detail::notePerformCall();
    const CURLcode code = curl_easy_perform(curl.get());

    const int allowedOpens = guardState.allowedOpens.load();
    const int blockedOpens = guardState.blockedOpens.load();

    // The receiver's own first cause outranks the libcurl code: WRITE_ERROR (23) also covers failures that are not ours,
    // so "too large" is never inferred from the code, only from the latch set before the abort.
    const detail::ReceiveStop ownStop = receiver.stop();

    if (code != CURLE_OK || ownStop != detail::ReceiveStop::None) {
        HttpResponse failed = makeTransportError(
            curlErrorMessage(code, errorBuffer, connectTimeout, totalTimeout),
            detail::classifyCurlCode(static_cast<int>(code)));
        if (ownStop == detail::ReceiveStop::ResponseLimit) {
            failed.transportFailure = TransportFailure::ResponseTooLarge;
            failed.errorMessage = "response body exceeded the configured limit of "
                + std::to_string(receiver.limit().value_or(0)) + " bytes; transfer aborted";
        } else if (ownStop == detail::ReceiveStop::CallbackFailure) {
            failed.transportFailure = TransportFailure::CallbackFailed;
            failed.errorMessage = std::string {"response receive failed during "}
                + detail::receiveStageText(receiver.stage()) + "; transfer aborted";
        } else if (loopbackOnly && code == CURLE_COULDNT_CONNECT && blockedOpens > 0 && allowedOpens == 0) {
            // libcurl reports a refused open-socket callback with the same code as a refused connection, so the cause
            // comes from the guard's own state: the policy refused the request only when it refused EVERY candidate
            // address. Allowed candidates that failed to connect (or to get a socket) keep the ordinary reason.
            failed.transportFailure = TransportFailure::RefusedByPolicy;
            failed.errorMessage = "transport refused by connect policy: every resolved address was refused before a "
                                  "socket was created (loopback only); curl error "
                + std::to_string(static_cast<int>(code));
        }
        failed.nativeCurlCode = static_cast<int>(code);
        failed.connectAttempts = allowedOpens;
        failed.blockedConnectAttempts = blockedOpens;
        // A partial body is never published. Only a request that opted into maxResponseBytes also reports what was
        // actually received (status, headers); the unbounded mode keeps its historical failure projection.
        if (request.maxResponseBytes.has_value()) {
            long receivedStatus = 0;
            curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &receivedStatus);
            failed.statusCode = static_cast<int>(receivedStatus);
            failed.headers = receiver.takeHeaders();
        }
        return failed;
    }

    long statusCode = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &statusCode);

    HttpResponse response;
    response.statusCode = static_cast<int>(statusCode);
    response.body = receiver.takeBody();
    response.headers = receiver.takeHeaders();
    response.nativeCurlCode = static_cast<int>(code);
    response.connectAttempts = allowedOpens;
    response.blockedConnectAttempts = blockedOpens;
    return response;
}

} // namespace

HttpResponse HttpClient::send(const HttpRequest& request)
{
    return send(request, RetryVeto {});
}

HttpResponse HttpClient::send(const HttpRequest& request, const RetryVeto& retryVeto)
{
    return sendWithRetry(
        request,
        [&request] { return performRequest(request); },
        [](std::chrono::milliseconds delay) { std::this_thread::sleep_for(delay); },
        kMaxAttempts,
        kRetryBaseDelay,
        retryVeto);
}

} // namespace ai::http
