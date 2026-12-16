#pragma once

#include "ai/application/providers/ICredentialStore.hpp"
#include "ai/application/providers/IProviderClient.hpp"
#include "ai/application/catalog/IProviderRepository.hpp"

#include <memory>

namespace ai::http {
class RequestSlotRegistry;
}

namespace ai::backend {

/**
 * Real OpenAI/Anthropic-backed IProviderClientFactory. A thin adapter over
 * the existing, already-tested ai::providers::OpenAIProvider/
 * AnthropicProvider (CURL transport, in AIOrchestrator_Runtime) - this class
 * only translates between Application's provider-neutral
 * ProviderChatRequest/Response and ai::models::ModelRequest/ModelResponse,
 * and resolves the credential for a provider through ICredentialStore
 * (never returning the secret to any caller of clientFor() itself).
 *
 * This header/its .cpp are the one place in this Backend allowed to depend
 * on AIOrchestrator::Runtime (and therefore CURL): only compiled into
 * AIOrchestrator_BackendRuntime when AI_ORCHESTRATOR_BUILD_REAL_PROVIDERS is
 * enabled (see CMakeLists.txt), and that dependency is PRIVATE - it never
 * appears on BackendRuntime's public link interface or public headers.
 */
class RealProviderClientFactory final : public application::IProviderClientFactory {
public:
    RealProviderClientFactory(
        application::ICredentialStore& credentials,
        application::IProviderRepository& providers);

    // P2-1: with ONE shared request-slot registry (null = none, exactly the constructor above). The local / openai_compatible clients
    // then hold a slot of "loopback:<effective port>" for exactly one HTTP send per generation. openai / anthropic are never gated.
    RealProviderClientFactory(
        application::ICredentialStore& credentials,
        application::IProviderRepository& providers,
        std::shared_ptr<http::RequestSlotRegistry> requestSlots);

    common::Result<std::shared_ptr<application::IProviderClient>> clientFor(
        const application::ProviderId& providerId,
        const std::string& providerKind) override;

private:
    application::ICredentialStore& credentials_;
    application::IProviderRepository& providers_;
    std::shared_ptr<http::RequestSlotRegistry> requestSlots_;
    // A fresh shared client is returned per resolution. Calls already in
    // flight retain their credential snapshot; the next resolution observes
    // a rotated credential without invalidating another thread's client.
};

} // namespace ai::backend
