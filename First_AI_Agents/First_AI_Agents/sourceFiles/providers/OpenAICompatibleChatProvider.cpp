#include "ai/providers/OpenAICompatibleChatProvider.hpp"

#include "ai/http/HttpClient.hpp"
#include "ai/http/IHttpClient.hpp"
#include "ai/http/SlotGatedHttpClient.hpp"
#include "ai/providers/OpenAICompatibleChatResponseParser.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <exception>
#include <string>
#include <utility>

namespace ai::providers {

namespace {

constexpr std::chrono::milliseconds kConnectTimeout {3000};
constexpr std::size_t kMaxResponseBytes = 8u * 1024u * 1024u;

constexpr const char* kRequestFailed = "provider.request_failed";

// A failure without any text of the server, the prompt or the key.
OpenAICompatibleChatProvider::DetailedResult failure(
    const std::string& providerKind, const std::string& model, const char* code, const char* message)
{
    return {models::ModelResponse {{}, providerKind, model, {}, false, message}, code};
}

const char* roleName(models::MessageRole role) noexcept
{
    switch (role) {
    case models::MessageRole::System: return "system";
    case models::MessageRole::User: return "user";
    case models::MessageRole::Assistant: return "assistant";
    case models::MessageRole::Tool: break;
    }
    return nullptr;   // Tool and anything unknown: this adapter carries no tool messages
}

bool keyIsSendable(const std::string& key) noexcept
{
    if (key.empty()) return false;
    for (const unsigned char c : key) {
        if (c < 0x20 || c == 0x7F) return false;   // CR, LF, NUL and every other control character
    }
    return true;
}

// The code and the fixed sentence of a transport that ended without a usable response. Any transport error outranks a
// received status or body (an HTTP 200 can accompany one).
OpenAICompatibleChatProvider::DetailedResult transportFailure(
    const std::string& providerKind, const std::string& model, http::TransportFailure cause)
{
    switch (cause) {
    case http::TransportFailure::Cancelled:
        return failure(providerKind, model, "provider.cancelled", "The request was cancelled");
    case http::TransportFailure::TimedOut:
        return failure(providerKind, model, "provider.timeout", "The local model server did not answer in time");
    case http::TransportFailure::RefusedByPolicy:
        return failure(providerKind, model, "provider.address_policy_refused",
            "The connection was refused by the loopback-only address policy");
    case http::TransportFailure::ResponseTooLarge:
    case http::TransportFailure::BodyIncomplete:
        return failure(providerKind, model, "provider.invalid_response",
            "The local model server response was incomplete or too large");
    case http::TransportFailure::None:
    case http::TransportFailure::ConnectFailed:
    case http::TransportFailure::NameNotResolved:
    case http::TransportFailure::TlsFailed:
    case http::TransportFailure::Other:
    case http::TransportFailure::CallbackFailed:
        break;
    }
    return failure(providerKind, model, "provider.network_error", "The local model server could not be reached");
}

OpenAICompatibleChatProvider::DetailedResult statusFailure(
    const std::string& providerKind, const std::string& model, int status)
{
    if (status == 401 || status == 403) {
        return failure(providerKind, model, "provider.auth_failed", "The local model server refused the credentials");
    }
    if (status == 429) {
        return failure(providerKind, model, "provider.rate_limited", "The local model server is rate limiting requests");
    }
    if (status == 404) {
        return failure(providerKind, model, "provider.endpoint_or_model_not_found",
            "The chat endpoint or the model was not found on the local model server");
    }
    return failure(providerKind, model, kRequestFailed, "The local model server did not accept the request");
}

} // namespace

OpenAICompatibleChatProvider::OpenAICompatibleChatProvider(
    std::string providerKind, std::string chatCompletionsUrl, std::optional<std::string> apiKey)
    : providerKind_(std::move(providerKind)), url_(std::move(chatCompletionsUrl)), apiKey_(std::move(apiKey))
{
}

OpenAICompatibleChatProvider::OpenAICompatibleChatProvider(
    std::string providerKind, std::string chatCompletionsUrl, std::optional<std::string> apiKey,
    std::shared_ptr<http::RequestSlotRegistry> requestSlots, std::string resourceKey)
    : providerKind_(std::move(providerKind))
    , url_(std::move(chatCompletionsUrl))
    , apiKey_(std::move(apiKey))
    , requestSlots_(std::move(requestSlots))
    , resourceKey_(std::move(resourceKey))
{
}

std::string OpenAICompatibleChatProvider::name() const
{
    return providerKind_;
}

models::ModelResponse OpenAICompatibleChatProvider::generate(const models::ModelRequest& request)
{
    return generateDetailed(request).response;
}

OpenAICompatibleChatProvider::DetailedResult OpenAICompatibleChatProvider::generateDetailed(
    const models::ModelRequest& request) const
{
    http::HttpClient transport;   // owned for exactly this call
    return generateDetailed(request, transport);
}

OpenAICompatibleChatProvider::DetailedResult OpenAICompatibleChatProvider::generateDetailed(
    const models::ModelRequest& request, http::IHttpClient& transport) const
{
    // P2-1: the ONE place that applies the queue. The wrapper borrows `transport` and lives only for this synchronous call; the default
    // overload above reaches this one, so a request never takes two slots (N = 1 would deadlock) and never skips the queue.
    if (requestSlots_) {
        http::SlotGatedHttpClient gated(http::SlotGatedHttpClient::borrow(transport), requestSlots_, resourceKey_);
        return generateOver(request, gated);
    }
    return generateOver(request, transport);
}

OpenAICompatibleChatProvider::DetailedResult OpenAICompatibleChatProvider::generateOver(
    const models::ModelRequest& request, http::IHttpClient& transport) const
{
    const models::GenerationOptions& options = request.options;
    const std::string& model = options.model;

    try {
        // ---- everything that can be refused is refused before the transport exists ------------------------------------
        if (url_.empty() || model.empty() || request.messages.empty() || options.stream || options.maxOutputTokens == 0
            || !std::isfinite(options.temperature) || options.temperature < 0.0) {
            return failure(providerKind_, model, kRequestFailed, "The chat request is not valid and was not sent");
        }
        if (apiKey_.has_value() && !keyIsSendable(*apiKey_)) {
            return failure(providerKind_, model, "credential.invalid", "The stored credential cannot be sent");
        }

        nlohmann::json messages = nlohmann::json::array();
        for (const models::Message& message : request.messages) {
            const char* role = roleName(message.role);
            if (role == nullptr) {
                return failure(providerKind_, model, kRequestFailed, "The chat request is not valid and was not sent");
            }
            messages.push_back({{"role", role}, {"content", message.content}});
        }
        nlohmann::json body;
        body["model"] = model;
        body["messages"] = std::move(messages);
        body["stream"] = false;
        body["max_tokens"] = options.maxOutputTokens;
        body["temperature"] = options.temperature;

        http::HttpRequest httpRequest;
        httpRequest.url = url_;
        httpRequest.method = "POST";
        httpRequest.headers = {{"Content-Type", "application/json"}};
        if (apiKey_.has_value()) httpRequest.headers["Authorization"] = "Bearer " + *apiKey_;
        httpRequest.body = body.dump();   // throws on text that is not valid UTF-8: caught below, nothing is sent
        httpRequest.connectTimeout = kConnectTimeout;
        if (options.timeouts.disableTotalTimeout) {
            httpRequest.disableTotalTimeout = true;
        } else {
            httpRequest.totalTimeout = options.timeouts.totalTimeout;
        }
        httpRequest.cancellationRequested = options.cancellationRequested;
        httpRequest.connectPolicy = http::ConnectPolicy::LoopbackOnly;
        httpRequest.useEnvironmentProxy = false;
        httpRequest.allowRetry = false;
        httpRequest.maxResponseBytes = kMaxResponseBytes;

        if (options.cancellationRequested && options.cancellationRequested()) {
            return failure(providerKind_, model, "provider.cancelled", "The request was cancelled before it was sent");
        }

        // ---- the ONE send ----------------------------------------------------------------------------------------------
        const http::HttpResponse response = transport.send(httpRequest);

        if (response.hasTransportError()) {
            // P2-1: the request queue declined the request before any transport was entered
            if (response.provesNotDispatched() && response.transportFailure == http::TransportFailure::Other) {
                return failure(providerKind_, model, "provider.local_queue_unavailable", "The local request queue is not available; nothing was sent");
            }
            return transportFailure(providerKind_, model, response.transportFailure);
        }
        if (!response.isSuccess()) return statusFailure(providerKind_, model, response.statusCode);

        const chat_completions_detail::ChatCompletionReading reading =
            chat_completions_detail::readChatCompletionResponse(response.body);
        if (!reading.success()) {
            const std::string& code = reading.errorCode;
            const char* message = "The local model server response could not be used";
            if (code == "provider.usage_unavailable") {
                message = "The local model server did not report complete token usage; this adapter requires it";
            } else if (code == "provider.max_output_tokens") {
                message = "The answer was cut at the output token limit and was not used";
            } else if (code == "provider.tools_unsupported") {
                message = "The local model server asked for a tool call, which this chat does not support";
            }
            return failure(providerKind_, model, code.c_str(), message);
        }

        // Provider and model come from the trusted request, never from strings the server echoed.
        return {models::ModelResponse {reading.text, providerKind_, model, reading.usage, true, {}}, {}};
    } catch (const std::exception&) {
        return failure(providerKind_, model, kRequestFailed, "The chat request could not be completed");
    }
}

} // namespace ai::providers
