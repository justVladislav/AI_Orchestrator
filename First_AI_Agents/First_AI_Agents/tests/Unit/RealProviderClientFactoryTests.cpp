#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/backend/ProviderClientTranslation.hpp"
#include "ai/backend/RealProviderClientFactory.hpp"

#include <iostream>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>

namespace {

using namespace ai::application;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

class FixedCredentialStore final : public ICredentialStore {
public:
    ai::common::Result<void> store(const std::string&, const std::string&) override
    {
        return ai::common::Result<void>::ok();
    }

    ai::common::Result<std::optional<std::string>> load(const std::string&) const override
    {
        return ai::common::Result<std::optional<std::string>>::ok(std::string {"unused-test-key"});
    }

    ai::common::Result<void> remove(const std::string&) override
    {
        return ai::common::Result<void>::ok();
    }
};

// Counts every read and answers from a script, so a test can say "the store was not touched" or "touched once, for this
// reference". It never returns a secret for a reference it was not told about.
class RecordingCredentialStore final : public ICredentialStore {
public:
    std::string expectedReference;
    std::optional<std::string> secret;
    std::optional<ai::common::Error> failure;
    mutable int loads {0};
    mutable std::string lastReference;

    ai::common::Result<void> store(const std::string&, const std::string&) override { return ai::common::Result<void>::ok(); }
    ai::common::Result<std::optional<std::string>> load(const std::string& reference) const override
    {
        ++loads;
        lastReference = reference;
        if (failure.has_value()) return ai::common::Result<std::optional<std::string>>::failure(*failure);
        return ai::common::Result<std::optional<std::string>>::ok(reference == expectedReference ? secret : std::nullopt);
    }
    ai::common::Result<void> remove(const std::string&) override { return ai::common::Result<void>::ok(); }
};

Provider provider(std::string id, std::string kind)
{
    Provider value;
    value.id = std::move(id);
    value.name = value.id;
    value.kind = std::move(kind);
    value.credentialReference = value.id + "-credential";
    return value;
}

ProviderChatRequest request(ai::models::PromptCacheMode mode)
{
    ProviderChatRequest value;
    value.apiModelId = "test-model";
    value.systemPrompt = "stable prefix";
    value.userContent = "moving request";
    value.maxOutputTokens = 16;
    value.promptCache.mode = mode;
    return value;
}

std::string codeOf(const ai::common::Result<ProviderChatResponse>& result)
{
    return result.success() ? std::string {} : result.error()->code;
}

void testProductionAdaptersValidateThePolicyBeforeAnyNetworkCall()
{
    InMemoryProviderRepository providers;
    require(providers.insert(provider("openai-provider", "openai")).success(),
        "factory: OpenAI provider seed failed");
    require(providers.insert(provider("anthropic-provider", "anthropic")).success(),
        "factory: Anthropic provider seed failed");
    FixedCredentialStore credentials;
    ai::backend::RealProviderClientFactory factory(credentials, providers);

    const auto openai = factory.clientFor("openai-provider", "openai");
    const auto anthropic = factory.clientFor("anthropic-provider", "anthropic");
    require(openai.success() && anthropic.success(),
        "factory: production clients were not created");

    std::stop_source stopped;
    stopped.request_stop();
    const auto oneHour = request(ai::models::PromptCacheMode::EphemeralOneHour);
    require(codeOf(openai.value()->send(oneHour, stopped.get_token()))
            == "provider.prompt_cache_unsupported",
        "factory: OpenAI adapter did not reject caching before the provider call");

    const auto unknown = request(static_cast<ai::models::PromptCacheMode>(99));
    require(codeOf(anthropic.value()->send(unknown, stopped.get_token()))
            == "provider.invalid_prompt_cache_policy",
        "factory: Anthropic adapter did not reject an unknown policy before the provider call");

    require(codeOf(anthropic.value()->send(oneHour, stopped.get_token()))
            == "provider.cancelled",
        "factory: Anthropic adapter did not admit the supported one-hour policy");
    require(codeOf(openai.value()->send(
                request(ai::models::PromptCacheMode::Disabled), stopped.get_token()))
            == "provider.cancelled",
        "factory: disabled compatibility path did not reach the normal provider-call boundary");
}

// C2-B/S2a: the factory builds BOTH real provider kinds as the ONE common client whose observed/legacy behaviour is proven in
// ProviderClientTranslation_tests (with a fake Generate), and its virtual observed call is reachable through the real factory.
// Only requests that never reach a provider are sent here (a typed refusal or a stop before the request): no network, no dummy
// key against a real URL.
void testTheFactoryBuildsTheCommonObservedClientForBothKinds()
{
    using ai::backend::provider_client_detail::GenerateProviderClient;
    InMemoryProviderRepository providers;
    require(providers.insert(provider("openai-provider", "openai")).success(), "wiring: OpenAI provider seed failed");
    require(providers.insert(provider("anthropic-provider", "anthropic")).success(), "wiring: Anthropic provider seed failed");
    FixedCredentialStore credentials;
    ai::backend::RealProviderClientFactory factory(credentials, providers);
    const auto openai = factory.clientFor("openai-provider", "openai");
    const auto anthropic = factory.clientFor("anthropic-provider", "anthropic");
    require(openai.success() && anthropic.success(), "wiring: production clients were not created");
    require(dynamic_cast<GenerateProviderClient*>(openai.value().get()) != nullptr,
        "wiring: the OpenAI client is the common observed client");
    require(dynamic_cast<GenerateProviderClient*>(anthropic.value().get()) != nullptr,
        "wiring: the Anthropic client is the common observed client");
    require(openai.value().get() != anthropic.value().get(), "wiring: two kinds, two clients");

    std::stop_source stopped;
    stopped.request_stop();
    for (const auto& client : {openai.value(), anthropic.value()}) {
        const auto observed = client->sendObserved(request(ai::models::PromptCacheMode::Disabled), stopped.get_token());
        require(!observed.result.success() && observed.result.error()->code == "provider.cancelled"
                && !observed.discardedResponse.has_value(),
            "wiring: a stop before the request is a payload-free cancellation through the real observed call");
    }
    const auto refused = openai.value()->sendObserved(
        request(ai::models::PromptCacheMode::EphemeralOneHour), stopped.get_token());
    require(!refused.result.success() && refused.result.error()->code == "provider.prompt_cache_unsupported"
            && !refused.discardedResponse.has_value(),
        "wiring: the policy refusal outranks the stop through the real observed call");
}

// L3-a RED case: a local provider WITHOUT a credential reference must now produce a client (it used to be refused as
// provider.unsupported_kind). Only the creation is checked here; nothing is sent.
void testALocalProviderWithoutAKeyCreatesAClient()
{
    InMemoryProviderRepository providers;
    Provider local;
    local.id = "local-provider";
    local.name = "Local";
    local.kind = "local";
    local.baseUrl = "http://127.0.0.1:11999/v1";
    require(providers.insert(local).success(), "local: provider seed failed");
    FixedCredentialStore credentials;
    ai::backend::RealProviderClientFactory factory(credentials, providers);
    const auto created = factory.clientFor("local-provider", "local");
    require(created.success(), "local: a client was not created without a key: "
        + (created.success() ? std::string {} : created.error()->code));
}

Provider localProvider(const std::string& id, const std::string& kind, const std::string& baseUrl,
    std::optional<std::string> credentialReference = std::nullopt)
{
    Provider value;
    value.id = id;
    value.name = id;
    value.kind = kind;
    value.baseUrl = baseUrl;
    value.credentialReference = std::move(credentialReference);
    return value;
}

std::string failureCode(const ai::common::Result<std::shared_ptr<IProviderClient>>& created)
{
    return created.success() ? std::string {} : created.error()->code;
}

// L3-a: both new kinds resolve to the ONE common observed client, with their own address and key rules. Only requests that never
// reach a server are sent here (a stop before the request, a policy refusal): no socket is opened.
void testTheLocalKindsAndTheirAddressAndKeyRules()
{
    using ai::backend::provider_client_detail::GenerateProviderClient;
    std::stop_source stopped;
    stopped.request_stop();

    for (const std::string kind : {"local", "openai_compatible"}) {
        InMemoryProviderRepository providers;
        require(providers.insert(localProvider("p-nokey", kind, "http://127.0.0.1:11999/v1")).success(), "kinds: seed without key");
        require(providers.insert(localProvider("p-key", kind, "http://localhost:11999/prefix/v1", std::string("ref-1"))).success(), "kinds: seed with key");
        RecordingCredentialStore credentials;
        credentials.expectedReference = "ref-1";
        credentials.secret = "a-secret";
        ai::backend::RealProviderClientFactory factory(credentials, providers);

        const auto anonymous = factory.clientFor("p-nokey", kind);
        require(anonymous.success() && dynamic_cast<GenerateProviderClient*>(anonymous.value().get()) != nullptr,
            kind + ": the common observed client without a key");
        require(credentials.loads == 0, kind + ": no credential reference means the store is not read");

        const auto keyed = factory.clientFor("p-key", kind);
        require(keyed.success() && dynamic_cast<GenerateProviderClient*>(keyed.value().get()) != nullptr, kind + ": the keyed client");
        require(credentials.loads == 1 && credentials.lastReference == "ref-1", kind + ": exactly the stored reference was read, once");
        require(anonymous.value().get() != keyed.value().get(), kind + ": a fresh client per resolution");

        // The observed call reaches the policy gate and the cancellation point without any network.
        const auto stoppedBefore = anonymous.value()->sendObserved(request(ai::models::PromptCacheMode::Disabled), stopped.get_token());
        require(!stoppedBefore.result.success() && stoppedBefore.result.error()->code == "provider.cancelled" && !stoppedBefore.discardedResponse.has_value(),
            kind + ": a stop before the request is a payload-free cancellation");
        const auto cache = anonymous.value()->sendObserved(request(ai::models::PromptCacheMode::EphemeralOneHour), stopped.get_token());
        require(!cache.result.success() && cache.result.error()->code == "provider.prompt_cache_unsupported",
            kind + ": prompt caching is refused for a local kind, before any call");
    }
}

void testTheLocalKindsRefuseWhatTheyMust()
{
    InMemoryProviderRepository providers;
    require(providers.insert(localProvider("p-local", "local", "http://127.0.0.1:11999/v1")).success(), "refuse: seed local");
    require(providers.insert(localProvider("p-remote", "local", "http://example.invalid/v1")).success(), "refuse: seed remote");
    require(providers.insert(localProvider("p-lan", "openai_compatible", "http://192.168.1.5:8080/v1")).success(), "refuse: seed lan");
    require(providers.insert(localProvider("p-bad", "local", "not an address")).success(), "refuse: seed bad");
    require(providers.insert(localProvider("p-missing", "local", "http://127.0.0.1:11999/v1", std::string("ref-gone"))).success(), "refuse: seed missing key");
    require(providers.insert(localProvider("p-crlf", "local", "http://127.0.0.1:11999/v1", std::string("ref-crlf"))).success(), "refuse: seed crlf key");
    require(providers.insert(localProvider("p-empty", "local", "http://127.0.0.1:11999/v1", std::string("ref-empty"))).success(), "refuse: seed empty key");
    RecordingCredentialStore credentials;
    credentials.expectedReference = "ref-crlf";
    credentials.secret = "abc\r\nX-Evil: 1";
    ai::backend::RealProviderClientFactory factory(credentials, providers);

    require(failureCode(factory.clientFor("nope", "local")) == "provider.selection_missing", "refuse: no such record");
    require(failureCode(factory.clientFor("p-local", "openai_compatible")) == "provider.config_changed", "refuse: the record has another kind than asked");
    require(failureCode(factory.clientFor("p-remote", "local")) == "provider.address_policy_refused", "refuse: a non-loopback address");
    require(failureCode(factory.clientFor("p-lan", "openai_compatible")) == "provider.address_policy_refused", "refuse: a private-network address");
    require(failureCode(factory.clientFor("p-bad", "local")) == "provider.address_invalid", "refuse: a malformed address");
    require(credentials.loads == 0, "refuse: an address problem is found before the store is read");

    require(failureCode(factory.clientFor("p-missing", "local")) == "credential.missing", "refuse: a reference without a stored secret is not anonymous");
    require(credentials.loads == 1, "refuse: the missing key was looked up once");
    require(failureCode(factory.clientFor("p-crlf", "local")) == "credential.invalid", "refuse: a key with CR/LF cannot be sent");
    credentials.expectedReference = "ref-empty";
    credentials.secret = std::string {};
    require(failureCode(factory.clientFor("p-empty", "local")) == "credential.missing", "refuse: an empty key is missing, not anonymous");
    credentials.failure = ai::common::Error {"credential.unavailable", "The credential store is unavailable"};
    require(failureCode(factory.clientFor("p-crlf", "local")) == "credential.unavailable", "refuse: a store failure is propagated, never an anonymous client");

    // The fixed endpoints of the old kinds and the unknown-kind refusal are unchanged by the new branch.
    require(failureCode(factory.clientFor("p-local", "banana")) == "provider.unsupported_kind", "refuse: an unknown kind");
}

} // namespace

int main()
{
    try {
        testALocalProviderWithoutAKeyCreatesAClient();
        testTheLocalKindsAndTheirAddressAndKeyRules();
        testTheLocalKindsRefuseWhatTheyMust();
        testProductionAdaptersValidateThePolicyBeforeAnyNetworkCall();
        testTheFactoryBuildsTheCommonObservedClientForBothKinds();
        std::cout << "RealProviderClientFactoryTests: OK\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "RealProviderClientFactoryTests: " << error.what() << '\n';
        return 1;
    }
}
