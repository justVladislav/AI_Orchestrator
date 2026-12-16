// L4-b (F): the production RealProviderAgentSessionFactory for "local" and "openai_compatible" (and a creation/pre-cancel smoke of the
// old cloud kinds), WITHOUT any network: only requests that can never reach a server are sent (a stop before the request, a strict
// tool refused at admission). An in-memory provider repository and a call-counting fake credential store; no catalog, no SQLite, no
// OS credential store. What reaches the wire (address, key) is proven by LocalAgentTurnLoopLoopbackTests, not here.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/providers/ICredentialStore.hpp"
#include "ai/providers/IProviderAgentSession.hpp"
#include "ai/providers/OpenAICompatibleAgentSession.hpp"
#include "ai/providers/RealProviderAgentSessionFactory.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace ai;
using application::AgentToolDefinition;
using application::Provider;
using providers::IProviderAgentSession;
using providers::OpenAICompatibleAgentSession;
using providers::ProviderAgentFinishReason;
using providers::ProviderAgentSessionRequest;
using providers::RealProviderAgentSessionFactory;
using SessionResult = common::Result<std::unique_ptr<IProviderAgentSession>>;

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

std::string codeOf(const SessionResult& result)
{
    return result.success() ? std::string {} : result.error()->code;
}

// Counts every read; answers from a script and never returns a secret for another reference.
class RecordingCredentialStore final : public application::ICredentialStore {
public:
    std::string expectedReference;
    std::optional<std::string> secret;
    std::optional<common::Error> failure;
    mutable int loads {0};
    mutable std::string lastReference;

    common::Result<void> store(const std::string&, const std::string&) override { return common::Result<void>::ok(); }
    common::Result<std::optional<std::string>> load(const std::string& reference) const override
    {
        ++loads;
        lastReference = reference;
        if (failure.has_value()) return common::Result<std::optional<std::string>>::failure(*failure);
        return common::Result<std::optional<std::string>>::ok(reference == expectedReference ? secret : std::nullopt);
    }
    common::Result<void> remove(const std::string&) override { return common::Result<void>::ok(); }
};

Provider record(const std::string& id, const std::string& kind, const std::string& baseUrl, std::optional<std::string> reference = std::nullopt)
{
    Provider value;
    value.id = id;
    value.name = id;
    value.kind = kind;
    value.baseUrl = baseUrl;
    value.credentialReference = std::move(reference);
    return value;
}

AgentToolDefinition readTool()
{
    AgentToolDefinition tool;
    tool.name = "read_file";
    tool.description = "Read a file";
    tool.inputSchemaJson = R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})";
    return tool;
}

ProviderAgentSessionRequest request(std::vector<AgentToolDefinition> tools)
{
    ProviderAgentSessionRequest value;
    value.providerId = "p";
    value.modelId = "m";
    value.apiModelId = "model";
    value.systemPrompt = "SYS";
    value.userContent = "TASK";
    value.tools = std::move(tools);
    return value;
}

// A pre-cancelled begin never leaves the process: StopRequested and nothing else.
bool stopsBeforeTheRequest(IProviderAgentSession& session, std::vector<AgentToolDefinition> tools)
{
    std::stop_source stopped;
    stopped.request_stop();
    const auto turn = session.beginSession(request(std::move(tools)), stopped.get_token());
    return turn.success() && turn.value().finishReason == ProviderAgentFinishReason::StopRequested && turn.value().toolCalls.empty();
}

void localKindsCreateSessions()
{
    for (const std::string kind : {"local", "openai_compatible"}) {
        application::InMemoryProviderRepository providers;
        check(providers.insert(record("p-nokey", kind, "http://127.0.0.1:11999/v1")).success(), "F: seed without key");
        check(providers.insert(record("p-key", kind, "http://localhost:11999/prefix/v1", std::string("ref-1"))).success(), "F: seed with key");
        RecordingCredentialStore credentials;
        credentials.expectedReference = "ref-1";
        credentials.secret = "a-secret";
        RealProviderAgentSessionFactory factory(credentials, providers);

        auto anonymous = factory.createSession("p-nokey", kind);
        check(anonymous.success() && dynamic_cast<OpenAICompatibleAgentSession*>(anonymous.value().get()) != nullptr, kind + ": an OpenAICompatibleAgentSession without a key");
        check(credentials.loads == 0, kind + ": no credential reference means the store is not read");

        auto keyed = factory.createSession("p-key", kind);
        check(keyed.success() && dynamic_cast<OpenAICompatibleAgentSession*>(keyed.value().get()) != nullptr, kind + ": the keyed session");
        check(credentials.loads == 1 && credentials.lastReference == "ref-1", kind + ": exactly the stored reference, read once");
        auto second = factory.createSession("p-nokey", kind);
        check(anonymous.success() && second.success() && anonymous.value().get() != second.value().get(), kind + ": a NEW session per call (no cache)");

        // No network: a stop before the request, and a strict tool is refused at admission.
        check(anonymous.success() && stopsBeforeTheRequest(*anonymous.value(), {readTool()}), kind + ": a pre-request stop ends the session without a request");
        AgentToolDefinition strict = readTool();
        strict.strictInputSchema = true;
        check(second.success() && second.value()->beginSession(request({strict}), {}).error()->code == "agent_session.strict_schema_unsupported",
            kind + ": a strict tool is refused before any request");
    }
}

void localKindsRefuse()
{
    application::InMemoryProviderRepository providers;
    check(providers.insert(record("p-local", "local", "http://127.0.0.1:11999/v1")).success(), "refuse: seed local");
    check(providers.insert(record("p-remote", "local", "http://example.invalid/v1")).success(), "refuse: seed remote");
    check(providers.insert(record("p-lan", "openai_compatible", "http://192.168.1.5:8080/v1")).success(), "refuse: seed lan");
    check(providers.insert(record("p-bad", "local", "not an address")).success(), "refuse: seed bad");
    check(providers.insert(record("p-missing", "local", "http://127.0.0.1:11999/v1", std::string("ref-gone"))).success(), "refuse: seed missing key");
    check(providers.insert(record("p-key", "local", "http://127.0.0.1:11999/v1", std::string("ref-key"))).success(), "refuse: seed key");
    RecordingCredentialStore credentials;
    credentials.expectedReference = "ref-key";
    RealProviderAgentSessionFactory factory(credentials, providers);

    check(codeOf(factory.createSession("nope", "local")) == "provider.selection_missing", "refuse: no such record");
    check(codeOf(factory.createSession("p-local", "openai_compatible")) == "provider.config_changed", "refuse: the record has another kind than asked");
    check(codeOf(factory.createSession("p-remote", "local")) == "provider.address_policy_refused", "refuse: a non-loopback address");
    check(codeOf(factory.createSession("p-lan", "openai_compatible")) == "provider.address_policy_refused", "refuse: a private-network address");
    check(codeOf(factory.createSession("p-bad", "local")) == "provider.address_invalid", "refuse: a malformed address");
    check(credentials.loads == 0, "refuse: an address problem is found before the store is read");
    check(codeOf(factory.createSession("p-local", "banana")) == "provider.unsupported_kind", "refuse: an unknown kind");

    check(codeOf(factory.createSession("p-missing", "local")) == "credential.missing" && credentials.loads == 1, "refuse: a reference without a stored secret is not anonymous");
    credentials.secret = std::string {};
    check(codeOf(factory.createSession("p-key", "local")) == "credential.missing", "refuse: an empty key is missing, not anonymous");
    for (const std::string& bad : {std::string("abc\r\nX-Evil: 1"), std::string("abc\ndef"), std::string("abc\0def", 7), std::string("a\tb"), std::string("abc\x7F" "def"), std::string("\x1F")}) {
        credentials.secret = bad;
        check(codeOf(factory.createSession("p-key", "local")) == "credential.invalid", "refuse: a key with a control byte (" + std::to_string(static_cast<int>(static_cast<unsigned char>(bad.back()))) + ") cannot be sent");
    }
    credentials.secret = std::string("fine-key");
    check(factory.createSession("p-key", "local").success(), "refuse: a plain key is accepted");
    credentials.failure = common::Error {"credential.unavailable", "The credential store is unavailable"};
    check(codeOf(factory.createSession("p-key", "local")) == "credential.unavailable", "refuse: a store failure is propagated, never an anonymous session");
}

void cloudKindsAreUnchanged()
{
    application::InMemoryProviderRepository providers;
    check(providers.insert(record("p-openai", "openai", "", std::string("ref-o"))).success(), "cloud: seed openai");
    check(providers.insert(record("p-anthropic", "anthropic", "", std::string("ref-a"))).success(), "cloud: seed anthropic");
    check(providers.insert(record("p-nokey", "openai", "")).success(), "cloud: seed openai without a reference");
    RecordingCredentialStore credentials;
    credentials.expectedReference = "ref-o";
    credentials.secret = "cloud-key";
    RealProviderAgentSessionFactory factory(credentials, providers);

    auto openai = factory.createSession("p-openai", "openai");
    check(openai.success() && dynamic_cast<OpenAICompatibleAgentSession*>(openai.value().get()) == nullptr, "cloud: openai still has its own session");
    check(openai.success() && stopsBeforeTheRequest(*openai.value(), {readTool()}), "cloud: the openai session stops before any request");
    credentials.expectedReference = "ref-a";
    auto anthropic = factory.createSession("p-anthropic", "anthropic");
    check(anthropic.success() && dynamic_cast<OpenAICompatibleAgentSession*>(anthropic.value().get()) == nullptr, "cloud: anthropic still has its own session");
    check(anthropic.success() && stopsBeforeTheRequest(*anthropic.value(), {readTool()}), "cloud: the anthropic session stops before any request");

    check(codeOf(factory.createSession("p-nokey", "openai")) == "credential.missing", "cloud: a cloud provider without a reference is still credential.missing");
    check(codeOf(factory.createSession("nope", "openai")) == "credential.missing", "cloud: an unknown cloud record keeps its historical code");
}

} // namespace

int main()
{
    try {
        localKindsCreateSessions();
        localKindsRefuse();
        cloudKindsAreUnchanged();
        std::cout << "checks=" << checks << " failures=" << failures << '\n';
        return failures == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    } catch (...) {
        std::cerr << "UNKNOWN EXCEPTION\n";
        return 3;
    }
}
