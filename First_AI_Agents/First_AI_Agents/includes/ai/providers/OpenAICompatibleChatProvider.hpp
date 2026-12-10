#pragma once

#include "ai/providers/IModelProvider.hpp"

#include <memory>
#include <optional>
#include <string>

namespace ai::http {
class IHttpClient;
class RequestSlotRegistry;
}

namespace ai::providers {

/**
 * @brief ONE non-streaming OpenAI-compatible Chat Completions request to a LOOPBACK server ("local" and
 * "openai_compatible" provider kinds).
 *
 * Ownership: the provider OWNS everything it uses for a call - the ready chat-completions URL (the caller builds it from the
 * stored address with parseProviderEndpoint/joinApiPath; this class never reads a catalog, a credential store or the
 * environment) and the optional bearer key. The production overload creates its own http::HttpClient for the duration of
 * the call, so no borrowed client can outlive its owner. The class holds no per-request state and is safe to call from
 * several threads.
 *
 * Wire contract: POST <url>, JSON {model, messages[{role,content}], stream:false, max_tokens, temperature}. Roles system /
 * user / assistant are sent with their exact content and order; no tools, no max_completion_tokens, no metadata overrides.
 * Authorization is added only when a key exists. The request is sent LoopbackOnly, without environment proxy, without retry,
 * with a 3 s connect timeout and a response body cap of 8 MiB. A request the provider cannot send faithfully (no model, no
 * messages, a tool or unknown role, max_tokens 0, a non-finite temperature, stream=true, a key with control characters, text
 * that is not valid UTF-8) is refused BEFORE any transport call.
 *
 * Failures are typed and fixed-text; neither the key, the prompt nor the server's own error text ever appears in them.
 */
class OpenAICompatibleChatProvider final : public IModelProvider {
public:
    /// `providerKind` ("local" / "openai_compatible") becomes name() and ModelResponse::provider. `chatCompletionsUrl` is the
    /// complete absolute URL. A nullopt `apiKey` means "send no Authorization header"; a key that IS present but empty or with control
    /// characters is refused (credential.invalid), never silently sent anonymously.
    OpenAICompatibleChatProvider(
        std::string providerKind, std::string chatCompletionsUrl, std::optional<std::string> apiKey);

    /// P2-1: the same, with ONE shared request-slot registry and the resource key of this server. Every generateDetailed() call - the
    /// default one and the explicit-transport one - then holds a slot of that key for exactly its one HTTP send (never twice). A null
    /// registry is exactly the constructor above.
    OpenAICompatibleChatProvider(
        std::string providerKind, std::string chatCompletionsUrl, std::optional<std::string> apiKey,
        std::shared_ptr<http::RequestSlotRegistry> requestSlots, std::string resourceKey);

    [[nodiscard]] std::string name() const override;

    /// A thin view of generateDetailed(): the same single call, the error code dropped.
    models::ModelResponse generate(const models::ModelRequest& request) override;

    /// The response together with the stable failure code. `errorCode` is empty on success; EVERY failure of this provider
    /// has a non-empty code (this class has no text-only failure).
    struct DetailedResult {
        models::ModelResponse response;
        std::string errorCode;
    };

    /// Performs the single request over the real transport (a private http::HttpClient created for this call).
    [[nodiscard]] DetailedResult generateDetailed(const models::ModelRequest& request) const;

    /// The same, over an explicit transport (the seam for deterministic tests; production passes the real client). With a request-slot
    /// registry configured, this transport is ALSO gated: an explicit transport is no way around the queue.
    [[nodiscard]] DetailedResult generateDetailed(
        const models::ModelRequest& request, http::IHttpClient& transport) const;

private:
    [[nodiscard]] DetailedResult generateOver(const models::ModelRequest& request, http::IHttpClient& transport) const;

    std::string providerKind_;
    std::string url_;
    std::optional<std::string> apiKey_;
    std::shared_ptr<http::RequestSlotRegistry> requestSlots_;
    std::string resourceKey_;
};

} // namespace ai::providers
