#include "ai/backend/RealProviderClientFactory.hpp"
#include "ai/backend/ProviderClientTranslation.hpp"

#include "ai/application/providers/ProviderEndpoint.hpp"

#include "ai/models/Message.hpp"
#include "ai/models/ModelRequest.hpp"
#include "ai/models/ModelResponse.hpp"
#include "ai/providers/AnthropicProvider.hpp"
#include "ai/application/providers/LocalRequestLimit.hpp"
#include "ai/http/RequestSlotRegistry.hpp"
#include "ai/providers/OpenAICompatibleChatProvider.hpp"
#include "ai/providers/OpenAIProvider.hpp"

#include <algorithm>
#include <cctype>
#include <memory>
#include <optional>
#include <utility>

namespace ai::backend {

namespace {

common::Error error(std::string code, std::string message)
{
    return {std::move(code), std::move(message)};
}

// Both provider kinds are served by ONE client, provider_client_detail::GenerateProviderClient (ProviderClientTranslation.hpp):
// the policy gate, the cancellation points, the cancelled-response capture and the send() view are shared and tested there
// with a fake callable. Only the callable below differs; it OWNS its provider (shared, so the client can never hold a dangling
// reference to it) and performs the one blocking legacy call.
provider_client_detail::GenerateFn openAIGenerate(std::string apiKey)
{
    auto provider = std::make_shared<providers::OpenAIProvider>(std::move(apiKey), providers::ModelTypeUnknown);
    return [provider](const models::ModelRequest& modelRequest) {
        auto detailed = provider->generateDetailed(modelRequest);
        return std::make_pair(std::move(detailed.response), std::move(detailed.errorCode));
    };
}

provider_client_detail::GenerateFn anthropicGenerate(std::string apiKey)
{
    auto provider = std::make_shared<providers::AnthropicProvider>(std::move(apiKey), providers::ModelTypeUnknown);
    return [provider](const models::ModelRequest& modelRequest) {
        // Anthropic supplies no structured code: the empty code selects the text fallback.
        return std::make_pair(provider->generate(modelRequest), std::string {});
    };
}

// L3-a: "local" and "openai_compatible" talk Chat Completions to a loopback server. The callable OWNS its provider (shared, so the
// client can never hold a dangling reference) and performs the one blocking call; the provider already owns the ready URL and the
// optional key, so nothing here reads the catalog, the credential store or the environment at send time.
provider_client_detail::GenerateFn chatCompletionsGenerate(
    std::string kind, std::string url, std::optional<std::string> apiKey,
    std::shared_ptr<http::RequestSlotRegistry> requestSlots, std::string resourceKey)
{
    auto provider = std::make_shared<providers::OpenAICompatibleChatProvider>(
        std::move(kind), std::move(url), std::move(apiKey), std::move(requestSlots), std::move(resourceKey));
    return [provider](const models::ModelRequest& modelRequest) {
        auto detailed = provider->generateDetailed(modelRequest);
        return std::make_pair(std::move(detailed.response), std::move(detailed.errorCode));
    };
}

bool hasForbiddenSecretCharacter(const std::string& secret) noexcept
{
    return secret.find_first_of(std::string("\r\n\0", 3)) != std::string::npos;
}

// The resolved client is a SNAPSHOT of the record, the address and the key at this moment; a later edit is seen by the NEXT
// clientFor() call, not by a client already handed out. The stored record must still be of the kind the caller asks for.
common::Result<std::shared_ptr<application::IProviderClient>> resolveChatCompletionsClient(
    application::ICredentialStore& credentials,
    application::IProviderRepository& providers,
    const application::ProviderId& providerId,
    const std::string& providerKind,
    const std::shared_ptr<http::RequestSlotRegistry>& requestSlots)
{
    using ClientResult = common::Result<std::shared_ptr<application::IProviderClient>>;

    const auto found = providers.findById(providerId);
    if (!found.success()) return ClientResult::failure(*found.error());
    if (!found.value().has_value()) {
        return ClientResult::failure(error("provider.selection_missing", "The selected provider no longer exists"));
    }
    const application::Provider& stored = *found.value();
    if (stored.kind != providerKind) {
        return ClientResult::failure(error("provider.config_changed", "The provider configuration changed"));
    }

    // The ONLY address logic: parse/policy of the stored text, then the one protocol path. No "/v1" is appended, no other
    // path (/responses, /api/chat) is tried.
    const auto parsed = application::parseProviderEndpoint(providerKind, stored.baseUrl);
    if (!parsed.success()) return ClientResult::failure(*parsed.error());
    const auto url = application::joinApiPath(parsed.value().endpoint, "chat/completions");
    if (!url.success()) return ClientResult::failure(*url.error());

    // No reference: the store is not read and no Authorization is sent. A reference: exactly that credential or a refusal -
    // never an anonymous fallback, never an environment key.
    std::optional<std::string> apiKey;
    if (stored.credentialReference.has_value()) {
        const auto loaded = credentials.load(*stored.credentialReference);
        if (!loaded.success()) return ClientResult::failure(*loaded.error());
        if (!loaded.value().has_value() || loaded.value()->empty()) {
            return ClientResult::failure(error("credential.missing", "No credential is configured for this provider"));
        }
        if (hasForbiddenSecretCharacter(*loaded.value())) {
            return ClientResult::failure(error("credential.invalid", "The stored credential cannot be sent"));
        }
        apiKey = *loaded.value();
    }

    // P2-1: the resource key comes from the SAME endpoint the address came from (no second parser); without a registry nothing is gated.
    std::string resourceKey;
    if (requestSlots) {
        const auto key = application::localResourceKeyFor(parsed.value().endpoint);
        if (!key.success()) return ClientResult::failure(*key.error());
        resourceKey = key.value();
    }
    std::shared_ptr<application::IProviderClient> client = std::make_shared<provider_client_detail::GenerateProviderClient>(
        providerKind, chatCompletionsGenerate(providerKind, url.value(), std::move(apiKey), requestSlots, std::move(resourceKey)));
    return ClientResult::ok(std::move(client));
}

} // namespace

RealProviderClientFactory::RealProviderClientFactory(
    application::ICredentialStore& credentials,
    application::IProviderRepository& providers)
    : credentials_(credentials)
    , providers_(providers)
{
}

RealProviderClientFactory::RealProviderClientFactory(
    application::ICredentialStore& credentials,
    application::IProviderRepository& providers,
    std::shared_ptr<http::RequestSlotRegistry> requestSlots)
    : credentials_(credentials)
    , providers_(providers)
    , requestSlots_(std::move(requestSlots))
{
}

common::Result<std::shared_ptr<application::IProviderClient>> RealProviderClientFactory::clientFor(
    const application::ProviderId& providerId,
    const std::string& providerKind)
{
    using ClientResult = common::Result<std::shared_ptr<application::IProviderClient>>;
    if (providerKind == "local" || providerKind == "openai_compatible") {
        return resolveChatCompletionsClient(credentials_, providers_, providerId, providerKind, requestSlots_);
    }
    if (providerKind != "openai" && providerKind != "anthropic") {
        // An unknown kind is never guessed into one of the real adapters.
        return ClientResult::failure(
            error("provider.unsupported_kind", "No real client adapter exists for this provider kind"));
    }

    const auto found = providers_.findById(providerId);
    if (!found.success()) {
        return common::Result<std::shared_ptr<application::IProviderClient>>::failure(*found.error());
    }
    if (!found.value().has_value() || !found.value()->credentialReference.has_value()) {
        return common::Result<std::shared_ptr<application::IProviderClient>>::failure(
            error("credential.missing", "No credential is configured for this provider"));
    }

    const auto loaded = credentials_.load(*found.value()->credentialReference);
    if (!loaded.success()) {
        return common::Result<std::shared_ptr<application::IProviderClient>>::failure(*loaded.error());
    }
    if (!loaded.value().has_value()) {
        return common::Result<std::shared_ptr<application::IProviderClient>>::failure(
            error("credential.missing", "No credential is configured for this provider"));
    }

    std::shared_ptr<application::IProviderClient> client;
    if (providerKind == "openai") {
        client = std::make_shared<provider_client_detail::GenerateProviderClient>(
            "openai", openAIGenerate(*loaded.value()));
    } else {
        client = std::make_shared<provider_client_detail::GenerateProviderClient>(
            "anthropic", anthropicGenerate(*loaded.value()));
    }

    return common::Result<std::shared_ptr<application::IProviderClient>>::ok(std::move(client));
}

} // namespace ai::backend
