// L4-h A1: the per-model agent-tool admission as PURE policy (the exact bytes of token v1, every decision state, A->B->A) and the
// catalog service command on an HONEST in-memory catalog (it checks the provider through a real provider repository, exactly as SQLite
// does with its EXISTS).
//
// Application-only: no Qt, HTTP, SQLite, clock-dependent decision or file. Every expected token below was computed OUTSIDE the code under
// test (a Node crypto SHA-256 over the literal preimage bytes printed next to it), never by the functions being tested. A failing check
// or any setup/Result failure makes the process exit non-zero (the checks are not assert()s and stay active under NDEBUG).

#include "ai/application/catalog/AgentToolAdmission.hpp"
#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/providers/ProviderEndpoint.hpp"

#include <chrono>
#include <exception>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace ai::application;
namespace common = ai::common;

namespace {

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

// A setup step that must succeed: anything else is a broken test, reported as an exception (-> non-zero exit).
template <typename T>
T must(const common::Result<T>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code);
    return result.value();
}

void mustVoid(const common::Result<void>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code);
}

std::string codeOf(const common::Result<void>& result)
{
    return result.success() ? std::string("<ok>") : result.error()->code;
}

template <typename T>
std::string codeOf(const common::Result<T>& result)
{
    return result.success() ? std::string("<ok>") : result.error()->code;
}

// ---- the independently computed golden values ---------------------------------------------------------------------------------

// tuple: provider "prov-1", kind "local", endpoint "http://127.0.0.1:11434/v1", model "model-1", apiModelId "qwen3:8b"
const char* const kBasicPreimage =
    "ai-orchestrator.agent-tool-admission.app_validated.v1\n"
    "6:prov-1\n5:local\n25:http://127.0.0.1:11434/v1\n7:model-1\n8:qwen3:8b\n";
const char* const kBasicToken = "app_validated.v1:d78b9ce5dde780ceda375f2e0171c9a153c86e1b3c106e4ffb4f1c5214519a51";

// kind "openai_compatible", endpoint "http://localhost:8080/v1"
const char* const kCompatToken = "app_validated.v1:50ea1e991be89799759bfd4d368b73d865a0d6620ee216d69bcb14bf75e717c0";

// values that contain a colon, an LF and a NUL: the length prefix keeps them unambiguous
const char* const kNastyToken = "app_validated.v1:f821544a335ac07986b313c4d06084f0110627a4954925f64461cdada9049e6b";

// five empty fields
const char* const kEmptyToken = "app_validated.v1:c1553e295c0bb73e4b49fa321e50dd070601eb7a9ae43dfc697107f2af996287";

// "a","b","c","d","e": the same five strings ordered differently must not collide
const char* const kLettersToken = "app_validated.v1:4527d1714d29cc333274f393ff7b293b2c7396e43fdec3301ff562132923c301";

const std::chrono::system_clock::time_point kT0 {std::chrono::milliseconds(1000)};

Provider provider(std::string kind = "local", std::string baseUrl = "http://127.0.0.1:11434/v1")
{
    Provider value;
    value.id = "prov-1";
    value.name = "Local Ollama";
    value.kind = std::move(kind);
    value.baseUrl = std::move(baseUrl);
    value.enabled = true;
    value.createdAt = kT0;
    value.updatedAt = kT0;
    return value;
}

Model model(std::string apiModelId = "qwen3:8b")
{
    Model value;
    value.id = "model-1";
    value.providerId = "prov-1";
    value.apiModelId = std::move(apiModelId);
    value.displayName = "Qwen 3";
    value.contextWindowTokens = 32768;
    value.maxOutputTokens = 4096;
    value.enabled = true;
    value.createdAt = kT0;
    value.updatedAt = kT0;
    return value;
}

AgentToolAdmissionTuple basicTuple()
{
    return {"prov-1", "local", "http://127.0.0.1:11434/v1", "model-1", "qwen3:8b"};
}

Model admitted(const Provider& p, Model m)
{
    m.agentToolAdmission = must(buildAgentToolAdmissionToken(p, m), "build the token");
    return m;
}

// ---- token bytes ---------------------------------------------------------------------------------------------------------------

void testGoldenPreimageAndToken()
{
    check(agentToolAdmissionPreimage(basicTuple()) == kBasicPreimage, "the preimage is exactly the documented bytes");
    check(agentToolAdmissionTokenForTuple(basicTuple()) == kBasicToken, "the token of the basic tuple equals the independently computed one");
    check(std::string(kBasicToken).size() == kAgentToolAdmissionTokenLength && kAgentToolAdmissionTokenLength == 81,
        "a token is 81 bytes");

    AgentToolAdmissionTuple compat = basicTuple();
    compat.providerKind = "openai_compatible";
    compat.canonicalEndpoint = "http://localhost:8080/v1";
    check(agentToolAdmissionTokenForTuple(compat) == kCompatToken, "the kind and the endpoint are part of the bytes");

    AgentToolAdmissionTuple nasty {"a:b", "local", "http://[::1]:11434", std::string("m\nx"), std::string("q\0w", 3)};
    check(agentToolAdmissionTokenForTuple(nasty) == kNastyToken, "a colon, an LF and a NUL inside values are length-prefixed, not parsed");
    check(agentToolAdmissionPreimage(nasty).find(std::string("3:q\0w\n", 6)) != std::string::npos, "the NUL really is in the preimage");

    check(agentToolAdmissionTokenForTuple(AgentToolAdmissionTuple {}) == kEmptyToken, "five empty fields have their own token");
    check(agentToolAdmissionTokenForTuple({"a", "b", "c", "d", "e"}) == kLettersToken, "the letters tuple equals the independent value");
    check(agentToolAdmissionTokenForTuple({"b", "a", "c", "d", "e"}) != kLettersToken, "swapping two fields changes the token");

    // The classic concatenation ambiguity is closed by the length prefix.
    check(agentToolAdmissionTokenForTuple({"ab", "c", "x", "m", "q"}) != agentToolAdmissionTokenForTuple({"a", "bc", "x", "m", "q"}),
        "moving a byte across the field border changes the token");
}

void testWellFormedShape()
{
    const std::string good = kBasicToken;
    check(isWellFormedAgentToolAdmissionToken(good), "the golden token is well formed");
    check(!isWellFormedAgentToolAdmissionToken(""), "empty is not a token");
    check(!isWellFormedAgentToolAdmissionToken(good.substr(0, 80)), "80 bytes");
    check(!isWellFormedAgentToolAdmissionToken(good + "0"), "82 bytes");
    std::string version = good;
    version[15] = '2';   // app_validated.v2:
    check(!isWellFormedAgentToolAdmissionToken(version), "another version");
    std::string upper = good;
    upper[20] = 'D';
    check(!isWellFormedAgentToolAdmissionToken(upper), "upper-case hex");
    std::string nonHex = good;
    nonHex[40] = 'g';
    check(!isWellFormedAgentToolAdmissionToken(nonHex), "a non-hex character");
    std::string nul = good;
    nul[30] = '\0';
    check(nul.size() == 81 && !isWellFormedAgentToolAdmissionToken(nul), "an embedded NUL at the right length");
    check(!isWellFormedAgentToolAdmissionToken(std::string(good.begin() + 1, good.end()) + "a"), "a shifted prefix");
    std::string spaced = good;
    spaced[16] = ' ';
    check(!isWellFormedAgentToolAdmissionToken(spaced), "a changed separator");
}

void testCanonicalEndpointParity()
{
    // The endpoint in the tuple is the existing canonicaliser's output, never a second one.
    const Provider spelled = provider("local", "HTTP://127.0.0.1:11434/v1/");
    const auto parsed = parseProviderEndpoint(spelled.kind, spelled.baseUrl);
    check(parsed.success() && parsed.value().endpoint.canonical() == "http://127.0.0.1:11434/v1", "the parser canonicalises the spelling");
    const auto built = agentToolAdmissionTuple(spelled, model());
    check(built.success() && built.value().canonicalEndpoint == parsed.value().endpoint.canonical(), "the tuple carries the parser's canonical text");
    check(buildAgentToolAdmissionToken(spelled, model()).success() && buildAgentToolAdmissionToken(spelled, model()).value() == kBasicToken,
        "a different spelling of the same address yields the golden token");
    check(buildAgentToolAdmissionToken(provider("local", "http://127.0.0.1:11434/v1"), model()).value() == kBasicToken,
        "the canonical spelling yields the same token");
    check(buildAgentToolAdmissionToken(provider("local", "http://localhost:11434/v1"), model()).value() != kBasicToken,
        "another host is another tuple (no resolution)");
    check(buildAgentToolAdmissionToken(provider("openai_compatible", "http://localhost:8080/v1"), model()).value() == kCompatToken,
        "openai_compatible with the golden address yields the independent token");
    // The tuple stores the kind exactly as stored; the same address with another kind is not the same permission.
    check(buildAgentToolAdmissionToken(provider("openai_compatible", "http://127.0.0.1:11434/v1"), model()).value() != kBasicToken,
        "the stored kind is part of the tuple");
}

void testBuildFailures()
{
    check(codeOf(buildAgentToolAdmissionToken(provider("openai", "https://api.openai.com"), model())) == "agent_admission.not_applicable", "openai: not applicable");
    check(codeOf(buildAgentToolAdmissionToken(provider("anthropic", "not even an address"), model())) == "agent_admission.not_applicable",
        "anthropic: not applicable (the address is not looked at)");
    check(codeOf(buildAgentToolAdmissionToken(provider("quantum"), model())) == "agent_admission.identity_invalid", "an unknown kind is invalid");
    check(codeOf(buildAgentToolAdmissionToken(provider(""), model())) == "agent_admission.identity_invalid", "an empty kind is invalid");
    check(codeOf(buildAgentToolAdmissionToken(provider("local", "http://example.com/v1"), model())) == "agent_admission.identity_invalid",
        "an address the parser refuses (not on this computer) is invalid");
    check(codeOf(buildAgentToolAdmissionToken(provider("local", ""), model())) == "agent_admission.identity_invalid", "an empty address");
    check(codeOf(buildAgentToolAdmissionToken(provider("local", "127.0.0.1:11434"), model())) == "agent_admission.identity_invalid", "an address without a scheme");
    Provider noId = provider();
    noId.id.clear();
    Model onNoId = model();
    onNoId.providerId.clear();
    check(codeOf(buildAgentToolAdmissionToken(noId, onNoId)) == "agent_admission.identity_invalid", "an empty provider id");
    Model noModelId = model();
    noModelId.id.clear();
    check(codeOf(buildAgentToolAdmissionToken(provider(), noModelId)) == "agent_admission.identity_invalid", "an empty model id");
    check(codeOf(buildAgentToolAdmissionToken(provider(), model(""))) == "agent_admission.identity_invalid", "an empty apiModelId");
    Model foreign = model();
    foreign.providerId = "prov-2";
    check(codeOf(buildAgentToolAdmissionToken(provider(), foreign)) == "agent_admission.identity_invalid", "a model of another provider");
}

// ---- decisions -----------------------------------------------------------------------------------------------------------------

void testDecisionStates()
{
    const Provider local = provider();
    const auto empty = evaluateAgentToolAdmission(local, model());
    check(empty.state == AgentToolAdmissionState::NotAdmitted && !empty.allowed && empty.code == "agent_admission.not_admitted",
        "the default (empty) value is NotAdmitted");
    check(empty.message == "This model is not allowed to run agent tools. Allow it on the Providers page, then start the Run again.",
        "the exact not-admitted text");

    Model granted = model();
    granted.agentToolAdmission = kBasicToken;
    const auto ok = evaluateAgentToolAdmission(local, granted);
    check(ok.state == AgentToolAdmissionState::Admitted && ok.allowed && ok.code.empty() && ok.message.empty(), "the matching token is Admitted");

    // a well-formed token for ANOTHER tuple
    Model other = model();
    other.agentToolAdmission = kCompatToken;
    const auto stale = evaluateAgentToolAdmission(local, other);
    check(stale.state == AgentToolAdmissionState::BindingChanged && !stale.allowed && stale.code == "agent_admission.binding_changed",
        "a token of another tuple is BindingChanged");
    check(stale.message == "This model changed after agent tools were allowed. Allow it again on the Providers page.", "the exact binding-changed text");

    // malformed / foreign values
    const std::string malformed[] = {"x", std::string(kBasicToken).substr(0, 80), std::string(kBasicToken) + "0", "APP_VALIDATED.V1:abc",
        std::string("app_validated.v2:") + std::string(kBasicToken).substr(17), std::string(81, 'a')};
    for (const std::string& value : malformed) {
        Model m = model();
        m.agentToolAdmission = value;
        const auto decision = evaluateAgentToolAdmission(local, m);
        check(decision.state == AgentToolAdmissionState::Unrecognized && !decision.allowed && decision.code == "agent_admission.unrecognized",
            "a value that is not a v1 token is Unrecognized: " + value.substr(0, 12));
    }
    std::string withNul = kBasicToken;
    withNul[40] = '\0';
    Model nulModel = model();
    nulModel.agentToolAdmission = withNul;
    check(evaluateAgentToolAdmission(local, nulModel).state == AgentToolAdmissionState::Unrecognized, "an 81-byte value with an embedded NUL is Unrecognized");
    std::string prefixPlus = std::string(kBasicToken) + std::string("\0z", 2);
    Model plusModel = model();
    plusModel.agentToolAdmission = prefixPlus;
    check(evaluateAgentToolAdmission(local, plusModel).state == AgentToolAdmissionState::Unrecognized,
        "a valid token followed by NUL and more is NOT read as the valid prefix");
    check(evaluateAgentToolAdmission(local, nulModel).message
            == "The saved agent setting for this model is not recognized. Turn it on again on the Providers page.",
        "the exact unrecognized text");

    // known cloud kinds need nothing, whatever the value
    for (const char* kind : {"openai", "anthropic"}) {
        const auto none = evaluateAgentToolAdmission(provider(kind, "https://x"), model());
        check(none.state == AgentToolAdmissionState::NotRequired && none.allowed && none.code.empty(), std::string(kind) + " is NotRequired");
        Model garbage = model();
        garbage.agentToolAdmission = "garbage";
        check(evaluateAgentToolAdmission(provider(kind, "https://x"), garbage).state == AgentToolAdmissionState::NotRequired,
            std::string(kind) + " stays NotRequired even with a stale value");
    }

    // an unknown kind is never allowed and never NotRequired
    const auto unknownEmpty = evaluateAgentToolAdmission(provider("quantum"), model());
    check(unknownEmpty.state == AgentToolAdmissionState::NotAdmitted && !unknownEmpty.allowed, "an unknown kind without a value: not allowed");
    const auto unknownToken = evaluateAgentToolAdmission(provider("quantum"), granted);
    check(unknownToken.state == AgentToolAdmissionState::Unrecognized && !unknownToken.allowed, "an unknown kind with a token: not allowed");
    check(!evaluateAgentToolAdmission(provider(""), granted).allowed, "an empty kind is not allowed");
    check(!evaluateAgentToolAdmission(provider("LOCAL"), granted).allowed, "a differently spelled kind is not 'local'");

    // a token whose address can no longer be built is BindingChanged (not a crash, not allowed)
    const auto legacyAddress = evaluateAgentToolAdmission(provider("local", "http://example.com/v1"), granted);
    check(legacyAddress.state == AgentToolAdmissionState::BindingChanged && !legacyAddress.allowed, "a legacy/non-loopback address: BindingChanged");
    Model foreign = granted;
    foreign.providerId = "prov-2";
    check(evaluateAgentToolAdmission(local, foreign).state == AgentToolAdmissionState::BindingChanged, "a model of another provider: BindingChanged");

    // the messages never contain the token, an address or an id
    for (const auto& decision : {empty, stale, unknownToken, legacyAddress, evaluateAgentToolAdmission(local, nulModel)}) {
        check(decision.message.find("app_validated") == std::string::npos && decision.message.find("127.0.0.1") == std::string::npos
                && decision.message.find("prov-1") == std::string::npos && decision.message.find("qwen3") == std::string::npos,
            "a refusal text carries no token, address or id");
    }
}

void testWhatIsAndIsNotInTheBinding()
{
    const Provider base = provider();
    Model granted = model();
    granted.agentToolAdmission = kBasicToken;
    check(evaluateAgentToolAdmission(base, granted).state == AgentToolAdmissionState::Admitted, "baseline: admitted");

    // NOT part of the binding: nothing below may change the decision
    Model m = granted;
    m.displayName = "Another name";
    m.inputPriceMicrosPerMillionTokens = 5;
    m.outputPriceMicrosPerMillionTokens = 7;
    m.cacheWritePriceMicrosPerMillionTokens = 9;
    m.cacheReadPriceMicrosPerMillionTokens = 11;
    m.cacheWriteOneHourPriceMicrosPerMillionTokens = 13;
    m.longContextPricing.thresholdInputTokens = 1000;
    m.longContextPricing.inputPriceMicrosPerMillionTokens = 3;
    m.contextWindowTokens = 8192;
    m.maxOutputTokens = 99;
    m.enabled = false;
    m.isDefault = true;
    m.createdAt = kT0 + std::chrono::hours(5);
    m.updatedAt = kT0 + std::chrono::hours(9);
    check(evaluateAgentToolAdmission(base, m).state == AgentToolAdmissionState::Admitted, "price, name, limits, enabled, default and times do not change the binding");

    Provider p = base;
    p.name = "Renamed";
    p.enabled = false;
    p.credentialReference = "ref-1";
    p.createdAt = kT0 + std::chrono::hours(1);
    p.updatedAt = kT0 + std::chrono::hours(2);
    check(evaluateAgentToolAdmission(p, granted).state == AgentToolAdmissionState::Admitted, "provider name, enabled, credential reference and times do not change the binding");
    p.baseUrl = "http://127.0.0.1:11434/v1/";
    check(evaluateAgentToolAdmission(p, granted).state == AgentToolAdmissionState::Admitted, "another spelling of the same address does not change the binding");

    // each value that IS in the binding changes the decision
    Provider otherId = base;
    otherId.id = "prov-2";
    Model otherIdModel = granted;
    otherIdModel.providerId = "prov-2";
    check(evaluateAgentToolAdmission(otherId, otherIdModel).state == AgentToolAdmissionState::BindingChanged, "the provider id");
    check(evaluateAgentToolAdmission(provider("openai_compatible"), granted).state == AgentToolAdmissionState::BindingChanged, "the kind");
    check(evaluateAgentToolAdmission(provider("local", "http://127.0.0.1:11435/v1"), granted).state == AgentToolAdmissionState::BindingChanged, "the port");
    check(evaluateAgentToolAdmission(provider("local", "http://127.0.0.1:11434/v2"), granted).state == AgentToolAdmissionState::BindingChanged, "the path");
    check(evaluateAgentToolAdmission(provider("local", "https://127.0.0.1:11434/v1"), granted).state == AgentToolAdmissionState::BindingChanged, "the scheme");
    check(evaluateAgentToolAdmission(provider("local", "http://localhost:11434/v1"), granted).state == AgentToolAdmissionState::BindingChanged, "the host");
    Model otherModelId = granted;
    otherModelId.id = "model-2";
    check(evaluateAgentToolAdmission(base, otherModelId).state == AgentToolAdmissionState::BindingChanged, "the model id");
    Model otherApi = granted;
    otherApi.apiModelId = "qwen3:8B";
    check(evaluateAgentToolAdmission(base, otherApi).state == AgentToolAdmissionState::BindingChanged, "the apiModelId (case-sensitive)");
    otherApi.apiModelId = "qwen3:8b ";
    check(evaluateAgentToolAdmission(base, otherApi).state == AgentToolAdmissionState::BindingChanged, "the apiModelId (exact bytes)");
}

void testAToBToA()
{
    const Provider base = provider();
    Model m = model();
    m.agentToolAdmission = must(buildAgentToolAdmissionToken(base, m), "token at A");
    check(evaluateAgentToolAdmission(base, m).allowed, "A: allowed");
    m.apiModelId = "qwen3:14b";
    check(evaluateAgentToolAdmission(base, m).state == AgentToolAdmissionState::BindingChanged, "B: the same stored token is stale");
    m.apiModelId = "qwen3:8b";
    check(evaluateAgentToolAdmission(base, m).state == AgentToolAdmissionState::Admitted, "A again: the earlier permission applies again");
    m.agentToolAdmission.clear();   // an explicit revoke
    check(evaluateAgentToolAdmission(base, m).state == AgentToolAdmissionState::NotAdmitted, "revoked: not admitted");
    m.apiModelId = "qwen3:14b";
    m.apiModelId = "qwen3:8b";
    check(evaluateAgentToolAdmission(base, m).state == AgentToolAdmissionState::NotAdmitted, "nothing restores a revoked permission");
}

// ---- the catalog service on an honest in-memory catalog -----------------------------------------------------------------------

struct Catalog {
    InMemoryProviderRepository providers;
    InMemoryModelRepository models {providers};
    ProviderCatalogService service {providers, models};
    ProviderId providerId;
    ModelId modelId;

    explicit Catalog(const std::string& kind = "local", const std::string& baseUrl = "http://127.0.0.1:11434/v1")
    {
        providerId = must(service.createProvider({"Local", kind, baseUrl, true, std::nullopt}), "create provider");
        CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = "qwen3:8b";
        request.displayName = "Qwen 3";
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        modelId = must(service.createModel(request), "create model");
    }

    [[nodiscard]] Model stored() const
    {
        const auto found = must(models.findById(modelId), "read the model");
        if (!found.has_value()) throw std::runtime_error("the model vanished");
        return *found;
    }
    [[nodiscard]] Provider storedProvider() const
    {
        const auto found = must(providers.findById(providerId), "read the provider");
        if (!found.has_value()) throw std::runtime_error("the provider vanished");
        return *found;
    }
    [[nodiscard]] AgentToolAdmissionState state() const { return evaluateAgentToolAdmission(storedProvider(), stored()).state; }
};

UpdateModelRequest updateOf(const Model& m)
{
    UpdateModelRequest request;
    request.id = m.id;
    request.apiModelId = m.apiModelId;
    request.displayName = m.displayName;
    request.contextWindowTokens = m.contextWindowTokens;
    request.maxOutputTokens = m.maxOutputTokens;
    request.inputPriceMicrosPerMillionTokens = m.inputPriceMicrosPerMillionTokens;
    request.outputPriceMicrosPerMillionTokens = m.outputPriceMicrosPerMillionTokens;
    return request;
}

void testServiceGrantAndRevoke()
{
    Catalog catalog;
    check(catalog.stored().agentToolAdmission.empty() && catalog.state() == AgentToolAdmissionState::NotAdmitted, "a new model is not allowed");

    mustVoid(catalog.service.setModelAgentToolAdmission(catalog.modelId, true), "grant");
    const std::string expected = must(buildAgentToolAdmissionToken(catalog.storedProvider(), catalog.stored()), "expected token");
    check(catalog.stored().agentToolAdmission == expected && catalog.state() == AgentToolAdmissionState::Admitted, "the stored value is the token of the STORED values");
    check(catalog.stored().enabled && !catalog.stored().isDefault && catalog.stored().displayName == "Qwen 3" && catalog.stored().apiModelId == "qwen3:8b",
        "granting changed nothing else");

    check(catalog.service.setModelAgentToolAdmission(catalog.modelId, true).success(), "granting the same tuple again succeeds");
    check(catalog.stored().agentToolAdmission == expected, "...and stores the same token");

    // ordinary edits keep the permission; the identifier edit makes it stale; changing it back restores it (A->B->A)
    Model before = catalog.stored();
    UpdateModelRequest price = updateOf(before);
    price.inputPriceMicrosPerMillionTokens = 100;
    price.displayName = "Renamed";
    mustVoid(catalog.service.updateModel(price), "price edit");
    check(catalog.stored().agentToolAdmission == expected && catalog.state() == AgentToolAdmissionState::Admitted, "a price/name edit keeps the permission");
    UpdateModelRequest toB = updateOf(catalog.stored());
    toB.apiModelId = "qwen3:14b";
    mustVoid(catalog.service.updateModel(toB), "identifier edit");
    check(catalog.stored().agentToolAdmission == expected && catalog.state() == AgentToolAdmissionState::BindingChanged,
        "an identifier edit leaves the stored token and makes it stale");
    UpdateModelRequest backToA = updateOf(catalog.stored());
    backToA.apiModelId = "qwen3:8b";
    mustVoid(catalog.service.updateModel(backToA), "change it back");
    check(catalog.state() == AgentToolAdmissionState::Admitted, "changing it back applies the earlier permission again");

    // enable/disable/default do not touch it
    mustVoid(catalog.service.setModelEnabled(catalog.modelId, false), "disable");
    check(catalog.stored().agentToolAdmission == expected, "disabling keeps the permission");
    mustVoid(catalog.service.setModelEnabled(catalog.modelId, true), "enable");
    mustVoid(catalog.service.setDefaultModel(catalog.providerId, catalog.modelId), "default");
    check(catalog.stored().agentToolAdmission == expected && catalog.stored().isDefault, "making it the default keeps the permission");

    // revoke
    mustVoid(catalog.service.setModelAgentToolAdmission(catalog.modelId, false), "revoke");
    check(catalog.stored().agentToolAdmission.empty() && catalog.state() == AgentToolAdmissionState::NotAdmitted, "revoke clears it");
    check(catalog.service.setModelAgentToolAdmission(catalog.modelId, false).success(), "revoking an empty value succeeds");
}

void testServiceDoesNotOpenTheGateAndIsExact()
{
    Catalog catalog;
    const GateState before = catalog.service.configGate().read(catalog.providerId);
    mustVoid(catalog.service.setModelAgentToolAdmission(catalog.modelId, true), "grant");
    mustVoid(catalog.service.setModelAgentToolAdmission(catalog.modelId, false), "revoke");
    check(catalog.service.configGate().read(catalog.providerId) == before, "a model-only permission change opens no provider configuration scope");
}

void testServiceFailures()
{
    {
        Catalog catalog;
        check(codeOf(catalog.service.setModelAgentToolAdmission("missing", true)) == "model.not_found", "grant: no such model");
        check(codeOf(catalog.service.setModelAgentToolAdmission("missing", false)) == "model.not_found", "revoke: no such model");
    }
    {   // a cloud model: nothing to allow, nothing written; revoke still works
        Catalog catalog("openai", "https://api.openai.com");
        check(codeOf(catalog.service.setModelAgentToolAdmission(catalog.modelId, true)) == "agent_admission.not_applicable", "cloud grant is not applicable");
        check(catalog.stored().agentToolAdmission.empty(), "...and writes nothing");
        check(catalog.service.setModelAgentToolAdmission(catalog.modelId, false).success(), "revoke works on a cloud model");
        check(catalog.state() == AgentToolAdmissionState::NotRequired, "a cloud model is NotRequired");
    }
    {   // a stored legacy address the parser refuses (written around the service, as old data would be)
        InMemoryProviderRepository providers;
        InMemoryModelRepository models {providers};
        ProviderCatalogService service {providers, models};
        must(providers.insert(provider("local", "http://example.com/v1")), "insert the legacy provider");
        must(models.insert(model()), "insert the model");
        check(codeOf(service.setModelAgentToolAdmission("model-1", true)) == "agent_admission.identity_invalid", "grant with an unusable address is refused");
        check(models.findById("model-1").value()->agentToolAdmission.empty(), "...and writes nothing");
    }
    {   // a malformed/stale value can always be cleared, even when the provider is unusable: revoke does not look at the provider
        Catalog catalog;
        mustVoid(catalog.service.setModelAgentToolAdmission(catalog.modelId, true), "grant");
        Provider moved = catalog.storedProvider();
        moved.baseUrl = "http://example.com/v1";   // an address no longer acceptable
        must(catalog.providers.update(moved), "break the provider address");
        check(catalog.state() == AgentToolAdmissionState::BindingChanged, "the old token is now stale");
        check(catalog.service.setModelAgentToolAdmission(catalog.modelId, false).success(), "revoke needs no valid provider");
        check(catalog.stored().agentToolAdmission.empty(), "...and clears the value");
    }
    {   // the default in-memory model repository has no provider to check against: grant is unsupported, revoke works
        InMemoryProviderRepository providers;
        InMemoryModelRepository models;
        ProviderCatalogService service {providers, models};
        const auto providerId = must(service.createProvider({"Local", "local", "http://127.0.0.1:11434/v1", true, std::nullopt}), "provider");
        CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = "qwen3:8b";
        const auto modelId = must(service.createModel(request), "model");
        check(codeOf(service.setModelAgentToolAdmission(modelId, true)) == "agent_admission.unsupported", "without a provider repository grant is unsupported");
        check(models.findById(modelId).value()->agentToolAdmission.empty(), "...and writes nothing");
        check(service.setModelAgentToolAdmission(modelId, false).success(), "revoke needs no provider");
    }
}

struct PortWithoutAdmission final : IModelRepository {
    common::Result<Model> insert(Model m) override { return common::Result<Model>::ok(std::move(m)); }
    common::Result<Model> update(Model m) override { return common::Result<Model>::ok(std::move(m)); }
    [[nodiscard]] common::Result<std::optional<Model>> findById(const ModelId&) const override { return common::Result<std::optional<Model>>::ok(std::nullopt); }
    [[nodiscard]] common::Result<std::vector<Model>> listAll(const std::optional<ProviderId>&) const override { return common::Result<std::vector<Model>>::ok({}); }
    common::Result<void> setDefaultModel(const ProviderId&, const ModelId&) override { return common::Result<void>::ok(); }
    common::Result<void> remove(const ModelId&) override { return common::Result<void>::ok(); }
};

void testPortDefaultsAreUnsupported()
{
    PortWithoutAdmission port;
    AgentToolAdmissionGrant grant {"m", "p", "a", "local", "http://127.0.0.1:1", kBasicToken};
    check(codeOf(port.grantAgentToolAdmission(grant)) == "agent_admission.unsupported", "a repository that does not know grant answers unsupported");
    check(codeOf(port.revokeAgentToolAdmission("m")) == "agent_admission.unsupported", "a repository that does not know revoke answers unsupported");
}

// ---- the repository contract on the in-memory adapter (the same interleavings the SQLite suite runs) ----------------------------

void testInMemoryRepositoryContract()
{
    Catalog catalog;
    const Provider p = catalog.storedProvider();
    const Model m = catalog.stored();
    AgentToolAdmissionGrant good {m.id, p.id, m.apiModelId, p.kind, p.baseUrl, must(buildAgentToolAdmissionToken(p, m), "token")};

    // insert never stores an admission and returns what is stored
    {
        Model seeded = model();
        seeded.id = "seeded";
        seeded.apiModelId = "other";
        seeded.providerId = p.id;
        seeded.agentToolAdmission = kBasicToken;
        const auto inserted = catalog.models.insert(seeded);
        check(inserted.success() && inserted.value().agentToolAdmission.empty(), "insert returns an empty admission");
        check(catalog.models.findById("seeded").value()->agentToolAdmission.empty(), "insert stored no admission");
    }
    // update cannot grant, and returns the stored value
    {
        Model attempt = catalog.stored();
        attempt.agentToolAdmission = kBasicToken;
        const auto updated = catalog.models.update(attempt);
        check(updated.success() && updated.value().agentToolAdmission.empty(), "update cannot give itself a permission, and says so");
        check(catalog.stored().agentToolAdmission.empty(), "...and stores none");
    }
    // grant: ill-formed token, incomplete identity
    {
        AgentToolAdmissionGrant bad = good;
        bad.token = "x";
        check(codeOf(catalog.models.grantAgentToolAdmission(bad)) == "agent_admission.unrecognized", "an ill-formed token is refused");
        bad = good;
        bad.expectedApiModelId.clear();
        check(codeOf(catalog.models.grantAgentToolAdmission(bad)) == "agent_admission.identity_invalid", "an empty identity is refused");
        check(catalog.stored().agentToolAdmission.empty(), "nothing was written");
        AgentToolAdmissionGrant missing = good;
        missing.modelId = "nope";
        check(codeOf(catalog.models.grantAgentToolAdmission(missing)) == "model.not_found", "no such model");
    }
    // stale read -> revoke -> update: the revoke is never undone, the returned Model says so
    mustVoid(catalog.models.grantAgentToolAdmission(good), "grant");
    {
        Model stale = catalog.stored();
        check(stale.agentToolAdmission == good.token, "the grant is stored");
        mustVoid(catalog.models.revokeAgentToolAdmission(m.id), "revoke");
        stale.displayName = "Edited from a stale copy";
        const auto updated = catalog.models.update(stale);
        check(updated.success() && updated.value().agentToolAdmission.empty(), "a stale update returns the REVOKED (empty) value");
        check(catalog.stored().agentToolAdmission.empty() && catalog.stored().displayName == "Edited from a stale copy", "...stores it, and the edit still lands");
    }
    // a stale copy WITHOUT the permission cannot drop a later grant either
    {
        const Model stale = catalog.stored();
        mustVoid(catalog.models.grantAgentToolAdmission(good), "grant again");
        const auto updated = catalog.models.update(stale);
        check(updated.success() && updated.value().agentToolAdmission == good.token && catalog.stored().agentToolAdmission == good.token,
            "an update from an older copy keeps the granted permission and reports it");
    }
    mustVoid(catalog.models.revokeAgentToolAdmission(m.id), "clear");

    // grant read -> apiModelId edit -> grant write
    {
        Model edited = catalog.stored();
        edited.apiModelId = "qwen3:14b";
        must(catalog.models.update(edited), "edit the identifier");
        check(codeOf(catalog.models.grantAgentToolAdmission(good)) == "agent_admission.conflict", "an identifier edit between read and write is a conflict");
        check(catalog.stored().agentToolAdmission.empty() && catalog.stored().apiModelId == "qwen3:14b", "...nothing written, the edit kept");
        edited.apiModelId = "qwen3:8b";
        must(catalog.models.update(edited), "restore");
    }
    // grant read -> price edit -> grant write
    {
        Model edited = catalog.stored();
        edited.inputPriceMicrosPerMillionTokens = 4242;
        must(catalog.models.update(edited), "price edit");
        mustVoid(catalog.models.grantAgentToolAdmission(good), "grant after a price edit");
        check(catalog.stored().agentToolAdmission == good.token && catalog.stored().inputPriceMicrosPerMillionTokens == 4242,
            "a price edit between read and write neither blocks the grant nor is rolled back");
        mustVoid(catalog.models.revokeAgentToolAdmission(m.id), "clear");
    }
    // grant read -> provider address / kind edit -> grant write
    {
        Provider moved = catalog.storedProvider();
        moved.baseUrl = "http://127.0.0.1:11999/v1";
        must(catalog.providers.update(moved), "provider address edit");
        check(codeOf(catalog.models.grantAgentToolAdmission(good)) == "agent_admission.conflict", "a provider address edit between read and write is a conflict");
        Provider kind = catalog.storedProvider();
        kind.baseUrl = p.baseUrl;
        kind.kind = "openai_compatible";
        must(catalog.providers.update(kind), "provider kind edit");
        check(codeOf(catalog.models.grantAgentToolAdmission(good)) == "agent_admission.conflict", "a provider kind edit is a conflict");
        check(catalog.stored().agentToolAdmission.empty(), "nothing was written by a conflict");
        Provider back = catalog.storedProvider();
        back.kind = p.kind;
        must(catalog.providers.update(back), "restore the provider");
        mustVoid(catalog.models.grantAgentToolAdmission(good), "the same grant now holds again");
    }
    // a missing provider is a conflict, never a success
    {
        InMemoryProviderRepository providers;
        InMemoryModelRepository models {providers};
        Model orphan = model();
        must(models.insert(orphan), "insert an orphan model");
        AgentToolAdmissionGrant g {orphan.id, "prov-1", orphan.apiModelId, "local", "http://127.0.0.1:11434/v1", kBasicToken};
        check(codeOf(models.grantAgentToolAdmission(g)) == "agent_admission.conflict", "a model whose provider does not exist is a conflict");
    }
    // the granted value, then another grant (a different tuple) replaces it
    {
        AgentToolAdmissionGrant replacement = good;
        replacement.token = kCompatToken;
        mustVoid(catalog.models.grantAgentToolAdmission(replacement), "regrant");
        check(catalog.stored().agentToolAdmission == kCompatToken, "a later grant replaces the stored value");
    }
}

} // namespace

int main()
{
    try {
        testGoldenPreimageAndToken();
        testWellFormedShape();
        testCanonicalEndpointParity();
        testBuildFailures();
        testDecisionStates();
        testWhatIsAndIsNotInTheBinding();
        testAToBToA();
        testServiceGrantAndRevoke();
        testServiceDoesNotOpenTheGateAndIsExact();
        testServiceFailures();
        testPortDefaultsAreUnsupported();
        testInMemoryRepositoryContract();
    } catch (const std::exception& failure) {
        std::cerr << "FATAL: " << failure.what() << '\n';
        return 2;
    }
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
