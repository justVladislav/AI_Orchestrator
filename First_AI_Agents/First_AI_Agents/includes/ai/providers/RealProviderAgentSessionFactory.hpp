#pragma once

#include "ai/providers/CompatibleToolSchemaPolicy.hpp"
#include "ai/providers/IProviderAgentSession.hpp"
#include "ai/application/providers/ICredentialStore.hpp"
#include "ai/application/catalog/IProviderRepository.hpp"

#include <memory>

namespace ai::http {
class RequestSlotRegistry;
}

namespace ai::providers {

// Real IProviderAgentSessionFactory backed by OpenAIAgentSession,
// AnthropicAgentSession and (L4-b) OpenAICompatibleAgentSession for the "local" and
// "openai_compatible" kinds. Mirrors RealProviderClientFactory's credential
// resolution pattern: the API key is loaded here and passed into the
// session constructor; callers never see it.
//
// L4-b, local / openai_compatible: the address comes only from parseProviderEndpoint + joinApiPath(chat/completions) of the stored
// record, the key is optional (no credential reference: the store is not read, no Authorization is sent). Each call returns a NEW
// session that owns copies of the address/key and its own HttpClient; nothing contacts the server here. Typed failures:
// provider.selection_missing, provider.config_changed (the record has another kind than asked), the address codes of
// parseProviderEndpoint, credential.missing / credential.invalid / the store's own error. Availability of this factory does NOT mean
// the whole Manifest/Planner/Propose chain works: strict-schema tools are refused by the session before any request.
//
// L4-d, tool schema policy of the local / openai_compatible sessions: the two-argument constructor (the one the production runtime uses)
// is exactly CompatibleToolSchemaPolicy::PreserveStrictRequirements. The three-argument constructor takes the policy as an EXPLICIT
// choice, stored by value for the lifetime of the factory (no setter, no global, no environment) and handed ONLY to sessions this factory
// creates for those two kinds; the openai / anthropic branches never read it. A value that is none of the two named policies makes every
// local / openai_compatible createSession() fail with agent_session.schema_policy_invalid BEFORE the provider repository or the
// credential store is touched (no working session is created); other kinds are unaffected. Choosing it is a decision of the composing
// code, not something this class infers from "local".
// Only compiled into AIOrchestrator_BackendRuntime when
// AI_ORCHESTRATOR_BUILD_REAL_AGENT_SESSIONS is ON (see CMakeLists.txt).
class RealProviderAgentSessionFactory final : public IProviderAgentSessionFactory {
public:
    RealProviderAgentSessionFactory(
        application::ICredentialStore& credentials,
        application::IProviderRepository& providers);

    RealProviderAgentSessionFactory(
        application::ICredentialStore& credentials,
        application::IProviderRepository& providers,
        CompatibleToolSchemaPolicy localPolicy);

    // P2-1: with ONE shared request-slot registry (null = none, exactly the constructors above). Each local / openai_compatible session
    // then gets a transport that holds a slot of the resource "loopback:<effective port>" for exactly one HTTP send per turn. The key is
    // taken from the same parseProviderEndpoint result the session address comes from. openai / anthropic are never gated.
    RealProviderAgentSessionFactory(
        application::ICredentialStore& credentials,
        application::IProviderRepository& providers,
        std::shared_ptr<http::RequestSlotRegistry> requestSlots);
    RealProviderAgentSessionFactory(
        application::ICredentialStore& credentials,
        application::IProviderRepository& providers,
        CompatibleToolSchemaPolicy localPolicy,
        std::shared_ptr<http::RequestSlotRegistry> requestSlots);

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(
        const application::ProviderId& providerId,
        const std::string& providerKind) override;

private:
    application::ICredentialStore& credentials_;
    application::IProviderRepository& providers_;
    CompatibleToolSchemaPolicy localPolicy_ {CompatibleToolSchemaPolicy::PreserveStrictRequirements};
    std::shared_ptr<http::RequestSlotRegistry> requestSlots_;
};

} // namespace ai::providers
