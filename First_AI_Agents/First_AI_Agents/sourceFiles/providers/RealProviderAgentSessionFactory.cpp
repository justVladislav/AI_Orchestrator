#include "ai/providers/RealProviderAgentSessionFactory.hpp"
#include "ai/providers/AnthropicAgentSession.hpp"
#include "ai/providers/OpenAIAgentSession.hpp"
#include "ai/providers/OpenAICompatibleAgentSession.hpp"
#include "ai/application/providers/LocalRequestLimit.hpp"
#include "ai/application/providers/ProviderEndpoint.hpp"
#include "ai/http/HttpClient.hpp"
#include "ai/http/RequestSlotRegistry.hpp"
#include "ai/http/SlotGatedHttpClient.hpp"

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace ai::providers {

namespace {

// A secret that cannot be a header value: any control character (CR, LF, NUL and the rest below 0x20) or DEL.
bool secretCannotBeSent(const std::string& secret) noexcept
{
    for (const unsigned char c : secret) {
        if (c < 0x20 || c == 0x7F) return true;
    }
    return false;
}

// L4-b: "local" and "openai_compatible". The session is a SNAPSHOT of the stored record, the address and the key at this call;
// it owns its copies and its own HttpClient and never looks at the record again, so a later edit is seen by the NEXT createSession().
// Nothing here contacts the server. The address comes only from parseProviderEndpoint + joinApiPath (no "/v1" is invented), the key
// only from the stored credential reference (no reference: the store is not read and no Authorization is sent; no anonymous or
// environment fallback when a reference exists).
common::Result<std::unique_ptr<IProviderAgentSession>> createChatCompletionsSession(
    application::ICredentialStore& credentials,
    application::IProviderRepository& providers,
    const application::ProviderId& providerId,
    const std::string& providerKind,
    CompatibleToolSchemaPolicy localPolicy,
    const std::shared_ptr<http::RequestSlotRegistry>& requestSlots)
{
    using Result = common::Result<std::unique_ptr<IProviderAgentSession>>;

    // An unknown policy is never read as an opt-in: refused first, before the repository or the credential store is touched.
    if (!isKnownCompatibleToolSchemaPolicy(localPolicy)) {
        return Result::failure({"agent_session.schema_policy_invalid", "The tool schema policy is not a known guarantee"});
    }
    const auto found = providers.findById(providerId);
    if (!found.success()) return Result::failure(*found.error());
    if (!found.value().has_value()) {
        return Result::failure({"provider.selection_missing", "The selected provider no longer exists"});
    }
    const application::Provider& stored = *found.value();
    if (stored.kind != providerKind) {
        return Result::failure({"provider.config_changed", "The provider configuration changed"});
    }

    const auto parsed = application::parseProviderEndpoint(providerKind, stored.baseUrl);
    if (!parsed.success()) return Result::failure(*parsed.error());
    const auto url = application::joinApiPath(parsed.value().endpoint, "chat/completions");
    if (!url.success()) return Result::failure(*url.error());

    std::optional<std::string> apiKey;
    if (stored.credentialReference.has_value()) {
        const auto loaded = credentials.load(*stored.credentialReference);
        if (!loaded.success()) return Result::failure(*loaded.error());
        if (!loaded.value().has_value() || loaded.value()->empty()) {
            return Result::failure({"credential.missing", "No credential is configured for this provider"});
        }
        if (secretCannotBeSent(*loaded.value())) {
            return Result::failure({"credential.invalid", "The stored credential cannot be sent"});
        }
        apiKey = *loaded.value();
    }

    // P2-1: with a shared registry the session's own HttpClient is wrapped so that each turn holds one slot of this server's resource for
    // exactly its one send. The key comes from the SAME endpoint the address came from; no second parser.
    std::shared_ptr<http::IHttpClient> transport = std::make_shared<http::HttpClient>();
    if (requestSlots) {
        const auto resourceKey = application::localResourceKeyFor(parsed.value().endpoint);
        if (!resourceKey.success()) return Result::failure(*resourceKey.error());
        transport = std::make_shared<http::SlotGatedHttpClient>(std::move(transport), requestSlots, resourceKey.value());
    }
    return Result::ok(std::make_unique<OpenAICompatibleAgentSession>(
        providerKind, url.value(), std::move(apiKey), std::move(transport), localPolicy));
}

} // namespace

RealProviderAgentSessionFactory::RealProviderAgentSessionFactory(
    application::ICredentialStore& credentials,
    application::IProviderRepository& providers)
    : credentials_(credentials)
    , providers_(providers)
{
}

RealProviderAgentSessionFactory::RealProviderAgentSessionFactory(
    application::ICredentialStore& credentials,
    application::IProviderRepository& providers,
    CompatibleToolSchemaPolicy localPolicy)
    : credentials_(credentials)
    , providers_(providers)
    , localPolicy_(localPolicy)
{
}

RealProviderAgentSessionFactory::RealProviderAgentSessionFactory(
    application::ICredentialStore& credentials,
    application::IProviderRepository& providers,
    std::shared_ptr<http::RequestSlotRegistry> requestSlots)
    : credentials_(credentials)
    , providers_(providers)
    , requestSlots_(std::move(requestSlots))
{
}

RealProviderAgentSessionFactory::RealProviderAgentSessionFactory(
    application::ICredentialStore& credentials,
    application::IProviderRepository& providers,
    CompatibleToolSchemaPolicy localPolicy,
    std::shared_ptr<http::RequestSlotRegistry> requestSlots)
    : credentials_(credentials)
    , providers_(providers)
    , localPolicy_(localPolicy)
    , requestSlots_(std::move(requestSlots))
{
}

common::Result<std::unique_ptr<IProviderAgentSession>>
RealProviderAgentSessionFactory::createSession(
    const application::ProviderId& providerId,
    const std::string& providerKind)
{
    using Result = common::Result<std::unique_ptr<IProviderAgentSession>>;

    if (providerKind == "local" || providerKind == "openai_compatible")
        return createChatCompletionsSession(credentials_, providers_, providerId, providerKind, localPolicy_, requestSlots_);

    if (providerKind != "openai" && providerKind != "anthropic")
        return Result::failure(
            {"provider.unsupported_kind",
             "No agent session adapter exists for this provider kind"});

    const auto found = providers_.findById(providerId);
    if (!found.success())
        return Result::failure(*found.error());
    if (!found.value().has_value() || !found.value()->credentialReference.has_value())
        return Result::failure(
            {"credential.missing",
             "No credential is configured for this provider"});

    const auto loaded = credentials_.load(*found.value()->credentialReference);
    if (!loaded.success())
        return Result::failure(*loaded.error());
    if (!loaded.value().has_value())
        return Result::failure(
            {"credential.missing",
             "No credential is configured for this provider"});

    const std::string& apiKey = *loaded.value();
    if (providerKind == "openai") {
        // The production OpenAI transport (durable quota refusals are never re-sent) is built by this constructor.
        return Result::ok(std::make_unique<OpenAIAgentSession>(apiKey, OpenAIAgentSession::kDefaultEndpoint));
    }

    return Result::ok(std::make_unique<AnthropicAgentSession>(
        apiKey, AnthropicAgentSession::kDefaultEndpoint, std::make_shared<http::HttpClient>()));
}

} // namespace ai::providers
