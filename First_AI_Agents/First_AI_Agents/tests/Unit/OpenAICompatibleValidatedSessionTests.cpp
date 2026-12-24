// L4-d: contract tests of the explicit schema policy CompatibleToolSchemaPolicy::ValidateInApplication of the OpenAI-compatible agent
// session and of the production RealProviderAgentSessionFactory, over a minimal COUNTING fake http::IHttpClient (literal bodies, no
// socket, no network, no file system, no database, no threads, no sleeps). The REAL product tool definitions (default ToolRegistry,
// propose_change_set, submit_task_verification, the Planner terminals, the draft schema) are only built in memory; their schemas are
// never copied or edited. Non-ASCII text, if any, is written as explicit byte escapes; the JSON escape character is spelled by value.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/application/agents/AgentToolTurnLoopRunner.hpp"
#include "ai/application/execution/ExecutionManifestDraftParser.hpp"
#include "ai/application/execution/ExecutionManifestPlanner.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/providers/ICredentialStore.hpp"
#include "ai/application/workspace/ToolRegistry.hpp"
#include "ai/http/IHttpClient.hpp"
#include "ai/providers/AnthropicAgentSession.hpp"
#include "ai/providers/CompatibleToolSchemaPolicy.hpp"
#include "ai/providers/OpenAIAgentSession.hpp"
#include "ai/providers/OpenAICompatibleAgentSession.hpp"
#include "ai/providers/RealProviderAgentSessionFactory.hpp"

#include <nlohmann/json.hpp>

#include <deque>
#include <exception>
#include <functional>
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
using providers::CompatibleToolSchemaPolicy;
using providers::NextTurnToolPolicy;
using providers::OpenAICompatibleAgentSession;
using providers::ProviderAgentFinishReason;
using providers::ProviderAgentSessionRequest;
using providers::ProviderAgentTurnResponse;
using TurnResult = common::Result<ProviderAgentTurnResponse>;

constexpr CompatibleToolSchemaPolicy kDefaultPolicy = CompatibleToolSchemaPolicy::PreserveStrictRequirements;
constexpr CompatibleToolSchemaPolicy kOptIn = CompatibleToolSchemaPolicy::ValidateInApplication;

const char* const kStrictRefused = "agent_session.strict_schema_unsupported";
const char* const kPolicyInvalid = "agent_session.schema_policy_invalid";
const char* const kSchemaInvalid = "agent_session.argument_schema_invalid";
const char* const kSchemaUnsupported = "agent_session.argument_schema_unsupported";
const char* const kBadJson = "agent_session.arguments_invalid_json";
const char* const kMismatch = "agent_session.arguments_schema_mismatch";
const char* const kLimit = "agent_session.argument_validation_limit_exceeded";
const char* const kTerminal = "agent_session.already_terminal";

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

std::string codeOf(const TurnResult& result) { return result.success() ? std::string {} : result.error()->code; }
std::string messageOf(const TurnResult& result) { return result.success() ? std::string {} : result.error()->message; }
bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

const std::string kBs(1, '\x5C');   // the JSON escape character, spelled by value

// ---- the counting scripted transport -----------------------------------------------------------------------------------------------
class ScriptedHttp final : public http::IHttpClient {
public:
    std::vector<http::HttpRequest> requests;
    std::deque<std::function<http::HttpResponse(const http::HttpRequest&)>> script;
    int unexpected {0};

    http::HttpResponse send(const http::HttpRequest& request) override
    {
        requests.push_back(request);
        if (script.empty()) {
            ++unexpected;
            http::HttpResponse refused;
            refused.errorMessage = "unexpected send";
            refused.transportFailure = http::TransportFailure::Other;
            return refused;
        }
        auto next = std::move(script.front());
        script.pop_front();
        return next(request);
    }
    void reply(const std::string& body)
    {
        script.push_back([body](const http::HttpRequest&) {
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = body;
            return response;
        });
    }
    // The answer arrives complete, but a stop was requested while the request was in flight.
    void replyThenStop(const std::string& body, std::stop_source& source)
    {
        script.push_back([body, &source](const http::HttpRequest&) {
            source.request_stop();
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = body;
            return response;
        });
    }
};

// ---- literal answers ---------------------------------------------------------------------------------------------------------------
const std::string kUsage = R"({"prompt_tokens":10,"completion_tokens":5,"total_tokens":15})";

std::string escapeForJson(const std::string& text)
{
    std::string out;
    for (const char c : text) {
        if (c == '"' || c == '\x5C') out += '\x5C';
        out += c;
    }
    return out;
}

std::string call(const std::string& id, const std::string& name, const std::string& arguments)
{
    return R"({"id":")" + id + R"(","type":"function","function":{"name":")" + name + R"(","arguments":")" + escapeForJson(arguments) + R"("}})";
}

std::string toolTurn(const std::string& calls, const std::string& usage = kUsage)
{
    return R"({"id":"x","model":"echo","choices":[{"index":0,"message":{"role":"assistant","content":null,"tool_calls":[)" + calls +
           R"(]},"finish_reason":"tool_calls"}])" + (usage.empty() ? std::string {} : ",\"usage\":" + usage) + "}";
}

std::string textTurn(const std::string& text)
{
    return R"({"choices":[{"index":0,"message":{"role":"assistant","content":")" + text + R"("},"finish_reason":"stop"}],"usage":)" + kUsage + "}";
}

// ---- real product definitions ------------------------------------------------------------------------------------------------------
AgentToolDefinition registryTool(const std::string& name)
{
    auto registry = application::ToolRegistry::createDefaultReadOnly();
    check(registry.success(), "the default registry builds");
    if (!registry.success()) return {};
    const auto found = registry.value().find(name);
    check(found.has_value(), "registry tool " + name);
    return found.value_or(AgentToolDefinition {});
}

AgentToolDefinition customTool(const std::string& name, const std::string& schema, bool strict = false)
{
    AgentToolDefinition definition;
    definition.name = name;
    definition.description = "test tool " + name;
    definition.inputSchemaJson = schema;
    definition.strictInputSchema = strict;
    return definition;
}

const std::string kCountSchema = R"({"type":"object","properties":{"n":{"type":"integer","minimum":1}},"required":["n"],"additionalProperties":false})";

const std::string kProposeArgs =
    R"({"schemaVersion":"proposal-submission.v2","summary":"s","changes":[{"change_id":"c1","operation":"create","relative_path":"result.txt","source_path":null,"proposed_content":"hello"}]})";
const std::string kProposeBadOperation =
    R"({"schemaVersion":"proposal-submission.v2","summary":"s","changes":[{"change_id":"c1","operation":"copy","relative_path":"result.txt","source_path":null,"proposed_content":"hello"}]})";

ProviderAgentSessionRequest requestWith(std::vector<AgentToolDefinition> tools)
{
    ProviderAgentSessionRequest request;
    request.providerId = "p-1";
    request.modelId = "m-1";
    request.apiModelId = "local-model";
    request.systemPrompt = "SYS";
    request.userContent = "USER-TASK";
    request.tools = std::move(tools);
    request.turnTimeout = std::chrono::milliseconds {30000};
    request.maxOutputTokens = 512;
    request.temperature = 0.2;
    request.maxTurns = 8;
    request.maxTotalToolCalls = 8;
    request.maxToolCallsPerTurn = 4;
    return request;
}

const std::string kUrl = "http://127.0.0.1:8080/v1/chat/completions";

struct Rig {
    std::shared_ptr<ScriptedHttp> http {std::make_shared<ScriptedHttp>()};
    std::unique_ptr<OpenAICompatibleAgentSession> session;

    // `explicitPolicy` false builds the pre-existing four-argument session (the default path).
    explicit Rig(CompatibleToolSchemaPolicy policy, bool explicitPolicy = true)
        : session(explicitPolicy ? std::make_unique<OpenAICompatibleAgentSession>("local", kUrl, std::nullopt, http, policy)
                                 : std::make_unique<OpenAICompatibleAgentSession>("local", kUrl, std::nullopt, http))
    {
    }
    TurnResult begin(const ProviderAgentSessionRequest& request, std::stop_token stop = {}) { return session->beginSession(request, std::move(stop)); }
    TurnResult submit(std::vector<application::AgentToolResult> results, std::optional<NextTurnToolPolicy> policy = std::nullopt, std::stop_token stop = {})
    {
        return session->submitToolResults(std::move(results), std::move(stop), std::move(policy));
    }
    [[nodiscard]] std::size_t sends() const { return http->requests.size(); }
};

application::AgentToolResult okResult(const std::string& id, const std::string& name)
{
    application::AgentToolResult result;
    result.callId = id;
    result.toolName = name;
    result.success = true;
    result.contentJson = R"({"ok":true})";
    return result;
}

NextTurnToolPolicy only(const std::string& name)
{
    NextTurnToolPolicy policy;
    policy.allowedToolNames = {name};
    policy.disallowParallelToolCalls = true;
    return policy;
}

// ---- V1: default versus explicit opt-in on the real strict definitions -----------------------------------------------------------------
void policyTests()
{
    const AgentToolDefinition propose = application::proposeChangeSetToolDefinition();
    const AgentToolDefinition manifest = application::submitExecutionManifestToolDefinition();
    const AgentToolDefinition draft = application::submitExecutionManifestDraftToolDefinition();
    check(propose.strictInputSchema && manifest.strictInputSchema && draft.strictInputSchema, "V1: the real terminal definitions are strict");
    const std::string proposeSchemaBefore = propose.inputSchemaJson;

    for (const bool explicitDefault : {false, true}) {
        for (const AgentToolDefinition& strictTool : {propose, manifest, draft}) {
            Rig rig(kDefaultPolicy, explicitDefault);
            const auto turn = rig.begin(requestWith({registryTool("workspace_read_file"), strictTool}));
            check(codeOf(turn) == kStrictRefused && rig.sends() == 0,
                std::string("V1: the default policy (") + (explicitDefault ? "explicit" : "four-argument") + ") refuses " + strictTool.name + " with 0 sends, got " + codeOf(turn));
        }
    }

    {   // explicit opt-in accepts the SAME unchanged definition, sends the exact parameters and never a provider-strict marker
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "propose_change_set", kProposeArgs)));
        const auto request = requestWith({registryTool("workspace_read_file"), propose});
        const auto turn = rig.begin(request);
        check(turn.success() && rig.sends() == 1, "V1: the opt-in session accepts the real strict propose definition, got " + codeOf(turn));
        if (rig.sends() == 1) {
            const std::string& body = rig.http->requests[0].body;
            const auto root = nlohmann::json::parse(body, nullptr, false);
            check(!root.is_discarded() && root.contains("tools") && root["tools"].is_array() && root["tools"].size() == 2, "V1: the wire carries both tools");
            if (!root.is_discarded() && root.contains("tools") && root["tools"].size() == 2) {
                const auto& wire = root["tools"][1];
                check(wire["type"] == "function" && wire["function"]["name"] == "propose_change_set", "V1: the strict tool is an ordinary function entry");
                check(wire["function"]["parameters"] == nlohmann::json::parse(propose.inputSchemaJson),
                    "V1: the parameters are exactly the definition's schema (no trimming, no normalisation)");
                check(!wire["function"].contains("strict") && !wire.contains("strict"), "V1: no provider-side strict marker is claimed");
            }
            check(!has(body, "\"strict\""), "V1: the key \"strict\" is nowhere on the wire (neither true nor false)");
        }
        check(propose.strictInputSchema && propose.inputSchemaJson == proposeSchemaBefore && request.tools[1].strictInputSchema,
            "V1: the caller's definition and request were not edited or cleared");
    }

    {   // two sessions of different policy never influence each other
        Rig closed(kDefaultPolicy);
        Rig open(kOptIn);
        open.http->reply(toolTurn(call("c1", "propose_change_set", kProposeArgs)));
        check(open.begin(requestWith({propose})).success(), "V1: the opt-in session began");
        check(codeOf(closed.begin(requestWith({propose}))) == kStrictRefused && closed.sends() == 0, "V1: the default session stays closed after another object opted in");
    }

    {   // an unknown policy value is never an opt-in
        const auto unknown = static_cast<CompatibleToolSchemaPolicy>(7);
        Rig rig(unknown);
        const auto first = rig.begin(requestWith({registryTool("workspace_read_file")}));
        check(codeOf(first) == kPolicyInvalid && rig.sends() == 0, "V1: an unknown policy is refused with no send, got " + codeOf(first));
        const auto again = rig.begin(requestWith({propose}));
        check(codeOf(again) == kPolicyInvalid && rig.sends() == 0, "V1: the refusal leaves the session Idle (the same code again, never invalid_state)");
        check(!has(messageOf(first), "7"), "V1: the message names no value");
    }
}

// ---- V2: admission validates EVERY declared schema, strict or not, advertised or not --------------------------------------------------
void admissionTests()
{
    const AgentToolDefinition read = registryTool("workspace_read_file");
    const std::string nested63 = std::string(R"({"const":)") + std::string(63, '[') + "0" + std::string(63, ']') + "}";
    std::string oversize = R"({"type":"string"})";
    oversize.append(262145 - oversize.size(), ' ');

    const std::vector<std::pair<std::string, std::pair<std::string, const char*>>> bad = {
        {"unsupported keyword", {R"({"type":"object","properties":{"a":{"pattern":"^a"}}})", kSchemaUnsupported}},
        {"type number", {R"({"type":"number"})", kSchemaUnsupported}},
        {"invalid type", {R"({"type":5})", kSchemaInvalid}},
        {"duplicate key", {R"({"type":"object","type":"object"})", kSchemaInvalid}},
        {"depth", {nested63, kLimit}},
        {"size", {oversize, kLimit}},
    };
    for (const bool strict : {false, true}) {
        for (const auto& item : bad) {
            Rig rig(kOptIn);
            // the bad tool is declared but NOT in the first-turn allowed subset: it is still checked
            auto request = requestWith({read, customTool("bad_tool", item.second.first, strict)});
            NextTurnToolPolicy first;
            first.allowedToolNames = {"workspace_read_file"};
            request.firstTurnToolPolicy = first;
            const auto refused = rig.begin(request);
            const std::string label = std::string("V2: ") + item.first + (strict ? " (strict flag)" : " (non-strict)");
            check(codeOf(refused) == item.second.second && rig.sends() == 0, label + " is refused at admission with no send, got " + codeOf(refused));

            // the same object, a corrected request: it was left Idle
            rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})")));
            const auto fixed = rig.begin(requestWith({read, customTool("bad_tool", R"({"type":"object"})", strict)}));
            check(fixed.success() && rig.sends() == 1, label + ": the corrected request begins on the same object, got " + codeOf(fixed));
        }
    }
    {   // legacy control: the DEFAULT policy keeps the codec's own code for a non-object schema (the default order is unchanged)
        Rig rig(kDefaultPolicy, false);
        check(codeOf(rig.begin(requestWith({customTool("t", "[]")}))) == "agent_session.invalid_tool_definition" && rig.sends() == 0,
            "V2: the default non-strict [] keeps invalid_tool_definition");
    }
    {   // no tools at all remains a plain chat
        Rig rig(kOptIn);
        rig.http->reply(textTurn("hello"));
        const auto turn = rig.begin(requestWith({}));
        check(turn.success() && turn.value().finishReason == ProviderAgentFinishReason::Stop && rig.sends() == 1, "V2: an empty tool list is still a plain chat");
    }
    {   // a refused admission never sends a second "weaker" request
        Rig rig(kOptIn);
        const auto refused = rig.begin(requestWith({customTool("bad_tool", R"({"type":"number"})", true)}));
        check(!refused.success() && rig.sends() == 0 && rig.http->unexpected == 0, "V2: no retry without strict is ever attempted");
    }
}

// ---- V2b (L4-d R1): the bounded schema check comes BEFORE the codec's ordinary JSON parse ------------------------------------------------
void admissionOrderTests()
{
    const AgentToolDefinition read = registryTool("workspace_read_file");
    const std::string nestedDeep = std::string(R"({"const":)") + std::string(63, '[') + "0" + std::string(63, ']') + "}";   // depth 65
    const std::string nestedEdge = std::string(R"({"const":)") + std::string(62, '[') + "0" + std::string(62, ']') + "}";   // depth 64
    std::string oversizeInvalid = "{ this is not json";
    oversizeInvalid.append(262145 - oversizeInvalid.size(), ' ');
    std::string oversizeValid = R"({"type":"string"})";
    oversizeValid.append(262145 - oversizeValid.size(), ' ');

    struct Case {
        std::string label;
        std::string schema;
        const char* code;
    };
    const std::vector<Case> cases = {
        // a size violation wins over a syntax error that the ordinary parse would hit first
        {"oversize with invalid JSON", oversizeInvalid, kLimit},
        {"oversize valid JSON", oversizeValid, kLimit},
        // the depth limit is reached before a LATER syntax error
        {"depth 65 then a syntax error", nestedDeep + " !!!", kLimit},
        // a syntax error BEFORE the depth violation is a schema defect, not a limit
        {"syntax error then depth 65", R"({"a":!!!,)" + nestedDeep.substr(1), kSchemaInvalid},
        // roots of the pure checker's own classification
        {"root array", "[]", kSchemaInvalid},
        {"root true", "true", kSchemaUnsupported},
        {"root false", "false", kSchemaUnsupported},
        {"root number", "5", kSchemaInvalid},
        {"root null", "null", kSchemaInvalid},
        {"root string", R"("x")", kSchemaInvalid},
        {"malformed", "{ not json", kSchemaInvalid},
        {"truncated", R"({"type":"object")", kSchemaInvalid},
        {"empty text", "", kSchemaInvalid},
        {"duplicate key then valid rest", R"({"type":"object","type":"object"})", kSchemaInvalid},
    };
    for (const bool strict : {false, true}) {
        for (const Case& item : cases) {
            Rig rig(kOptIn);
            // the bad tool is declared but is NOT in the first-turn allowed subset
            auto request = requestWith({read, customTool("bad_tool", item.schema, strict)});
            NextTurnToolPolicy first;
            first.allowedToolNames = {"workspace_read_file"};
            request.firstTurnToolPolicy = first;
            const auto refused = rig.begin(request);
            const std::string label = std::string("V2b: ") + item.label + (strict ? " (strict flag)" : " (non-strict)");
            check(codeOf(refused) == item.code && rig.sends() == 0, label + ": exactly the pure checker's code with no send, got " + codeOf(refused));
            check(codeOf(rig.begin(request)) == item.code && rig.sends() == 0, label + ": the object is still Idle (the same refusal again, never invalid_state)");

            rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})")));
            const auto fixed = rig.begin(requestWith({read, customTool("bad_tool", R"({"type":"object"})", strict)}));
            check(fixed.success() && rig.sends() == 1, label + ": a corrected request begins on the same object, got " + codeOf(fixed));
        }
    }
    {   // the edge of the limits is accepted (the order change did not tighten anything)
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})")));
        check(rig.begin(requestWith({read, customTool("edge", nestedEdge)})).success() && rig.sends() == 1, "V2b: a schema of exactly depth 64 is admitted");
    }
    {   // the base request checks still come first: an invalid request is reported by its own code, before any schema code
        Rig rig(kOptIn);
        auto request = requestWith({read, customTool("bad_tool", "[]")});
        request.maxTurns = 0;
        check(codeOf(rig.begin(request)) == "agent_session.request.invalid_max_turns" && rig.sends() == 0, "V2b: the base request checks keep their place before the schema check");
        auto unnamed = requestWith({customTool("", "[]")});
        check(codeOf(rig.begin(unnamed)) == kSchemaInvalid && rig.sends() == 0, "V2b: a schema defect is reported before the codec's own empty-name check");
    }
    {   // the default order is untouched: a strict tool is still refused by the codec even with a broken schema
        Rig rig(kDefaultPolicy, false);
        check(codeOf(rig.begin(requestWith({read, customTool("bad_tool", "{ not json", true)}))) == kStrictRefused && rig.sends() == 0, "V2b: the default policy keeps its strict refusal first");
    }
}

// ---- V3: valid read -> result -> valid strict terminal: everything exact ----------------------------------------------------------------------
void validFlowTests()
{
    const AgentToolDefinition read = registryTool("workspace_read_file");
    const AgentToolDefinition propose = application::proposeChangeSetToolDefinition();
    const std::string readArgs = R"({"path": "sample.txt"})";   // the spacing must survive untouched
    Rig rig(kOptIn);
    rig.http->reply(toolTurn(call("c1", "workspace_read_file", readArgs), R"({"prompt_tokens":100,"completion_tokens":7,"total_tokens":107})"));
    rig.http->reply(toolTurn(call("c2", "propose_change_set", kProposeArgs), R"({"prompt_tokens":200,"completion_tokens":9,"total_tokens":209})"));
    const auto first = rig.begin(requestWith({read, propose}));
    check(first.success() && first.value().finishReason == ProviderAgentFinishReason::ToolUse && first.value().toolCalls.size() == 1, "V3: the first turn is a tool use");
    if (first.success() && first.value().toolCalls.size() == 1) {
        check(first.value().toolCalls[0].callId == "c1" && first.value().toolCalls[0].toolName == "workspace_read_file" && first.value().toolCalls[0].argumentsJson == readArgs,
            "V3: the call id, name and EXACT argument text are published");
        check(first.value().usage.inputTokens == 100 && first.value().usage.outputTokens == 7, "V3: usage of the first turn");
    }
    const auto second = rig.submit({okResult("c1", "workspace_read_file")}, only("propose_change_set"));
    check(second.success() && second.value().toolCalls.size() == 1 && second.value().toolCalls[0].callId == "c2" && second.value().toolCalls[0].argumentsJson == kProposeArgs,
        "V3: the strict terminal is published with its exact arguments");
    check(second.success() && second.value().usage.inputTokens == 200, "V3: usage of the second turn");
    check(rig.sends() == 2, "V3: exactly two requests");
    if (rig.sends() == 2) {
        const auto body = nlohmann::json::parse(rig.http->requests[1].body, nullptr, false);
        check(!body.is_discarded() && body["tools"].size() == 1 && body["tools"][0]["function"]["name"] == "propose_change_set", "V3: the second request advertises only the terminal");
        check(body["tool_choice"]["function"]["name"] == "propose_change_set" && body["parallel_tool_calls"] == false, "V3: the second request names the terminal and forbids parallel calls");
        const auto& messages = body["messages"];
        bool historyOk = messages.size() == 4 && messages[2]["tool_calls"][0]["id"] == "c1" && messages[2]["tool_calls"][0]["function"]["arguments"] == readArgs
            && messages[3]["role"] == "tool" && messages[3]["tool_call_id"] == "c1";
        check(historyOk, "V3: the history holds system, user, the assistant call with its exact argument text and the tool result");
        check(!has(rig.http->requests[1].body, "\"strict\""), "V3: still no provider-side strict marker");
    }
}

// ---- V4: refusals of the arguments, as a whole batch ----------------------------------------------------------------------------------------
std::string nestedArgument(std::size_t depth)
{
    return R"({"path":"a","z":)" + std::string(depth, '[') + "0" + std::string(depth, ']') + "}";
}

void argumentRefusalTests()
{
    const AgentToolDefinition read = registryTool("workspace_read_file");
    const AgentToolDefinition counter = customTool("count_items", kCountSchema);
    const AgentToolDefinition propose = application::proposeChangeSetToolDefinition();
    const std::vector<AgentToolDefinition> tools = {read, counter, propose};

    struct Bad {
        std::string label;
        std::string tool;
        std::string arguments;
        const char* code;
    };
    const std::vector<Bad> bad = {
        {"missing required", "workspace_read_file", "{}", kMismatch},
        {"wrong type", "workspace_read_file", R"({"path":1})", kMismatch},
        {"extra property", "workspace_read_file", R"({"path":"a","x":1})", kMismatch},
        {"duplicate key", "workspace_read_file", R"({"path":"a","path":"b"})", kBadJson},
        {"depth 66", "workspace_read_file", nestedArgument(64), kLimit},
        {"fraction against a bound", "count_items", R"({"n":2.5})", kMismatch},
        {"exponent against a bound", "count_items", R"({"n":1e0})", kMismatch},
        {"below the bound", "count_items", R"({"n":0})", kMismatch},
        {"strict terminal, operation outside the enum", "propose_change_set", kProposeBadOperation, kMismatch},
    };
    for (const Bad& item : bad) {
        {   // on the first turn
            Rig rig(kOptIn);
            rig.http->reply(toolTurn(call("c1", item.tool, item.arguments)));
            const auto turn = rig.begin(requestWith(tools));
            check(codeOf(turn) == item.code && rig.sends() == 1, "V4: first turn, " + item.label + ", got " + codeOf(turn));
            check(codeOf(rig.submit({okResult("c1", item.tool)})) == kTerminal && codeOf(rig.begin(requestWith(tools))) == kTerminal && rig.sends() == 1,
                "V4: first turn, " + item.label + ": nothing was published, the session is terminal, no second request");
        }
        {   // on a later turn
            Rig rig(kOptIn);
            rig.http->reply(toolTurn(call("c0", "workspace_read_file", R"({"path":"ok"})")));
            rig.http->reply(toolTurn(call("c1", item.tool, item.arguments)));
            check(rig.begin(requestWith(tools)).success(), "V4: the valid first turn of " + item.label);
            const auto turn = rig.submit({okResult("c0", "workspace_read_file")});
            check(codeOf(turn) == item.code && rig.sends() == 2, "V4: second turn, " + item.label + ", got " + codeOf(turn));
            check(codeOf(rig.submit({okResult("c0", "workspace_read_file")})) == kTerminal && rig.sends() == 2, "V4: second turn, " + item.label + ": terminal afterwards");
        }
    }

    {   // the whole batch: a valid call followed by an invalid LAST one, then the reverse
        for (const bool invalidLast : {true, false}) {
            const std::string good = call("a1", "workspace_read_file", R"({"path":"a"})");
            const std::string wrong = call("a2", "workspace_read_file", R"({"path":2})");
            Rig rig(kOptIn);
            rig.http->reply(toolTurn(invalidLast ? good + "," + wrong : wrong + "," + good));
            const auto turn = rig.begin(requestWith(tools));
            check(codeOf(turn) == kMismatch && rig.sends() == 1, std::string("V4: a batch with the invalid call ") + (invalidLast ? "last" : "first") + " is refused as a whole");
            check(codeOf(rig.submit({okResult("a1", "workspace_read_file")})) == kTerminal, "V4: the valid call of the refused batch was never published");
        }
        Rig later(kOptIn);   // the same on a later turn
        later.http->reply(toolTurn(call("b0", "workspace_read_file", R"({"path":"a"})")));
        later.http->reply(toolTurn(call("b1", "workspace_read_file", R"({"path":"a"})") + "," + call("b2", "count_items", R"({"n":"x"})")));
        check(later.begin(requestWith(tools)).success(), "V4: the first turn before the refused batch");
        check(codeOf(later.submit({okResult("b0", "workspace_read_file")})) == kMismatch && later.sends() == 2, "V4: a refused batch on the second turn");
    }

    {   // the default path gets NO new semantics: a non-strict tool's bad arguments are still published
        Rig rig(kDefaultPolicy, false);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":1,"extra":true})")));
        const auto turn = rig.begin(requestWith({read}));
        check(turn.success() && turn.value().toolCalls.size() == 1 && turn.value().toolCalls[0].argumentsJson == R"({"path":1,"extra":true})", "V4: the default policy still publishes unchecked arguments of a non-strict tool");
    }
}

// ---- V9 (L4-h B1): a refused batch keeps what was paid for ----------------------------------------------------------------------------------
// ValidateInApplication refuses the WHOLE answer when one call's arguments fail their schema. The answer was complete and its usage strictly
// valid, so the adapter keeps that usage as a failed-turn fact (and never any call or text); the refusal code, the single send and the terminal
// state are exactly those of V4.
void refusedBatchUsageTests()
{
    const AgentToolDefinition read = registryTool("workspace_read_file");
    const AgentToolDefinition counter = customTool("count_items", kCountSchema);
    const std::vector<AgentToolDefinition> tools = {read, counter};
    const std::string usage = R"({"prompt_tokens":123,"completion_tokens":45,"total_tokens":168})";
    {   // first turn, a schema mismatch
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":1})"), usage));
        const auto turn = rig.begin(requestWith(tools));
        check(codeOf(turn) == kMismatch && rig.sends() == 1, "V9: the refused first answer keeps its code and one send");
        const auto facts = rig.session->takeFailedTurnFacts();
        check(facts.dispatch == providers::TurnDispatch::MaybeSent && facts.reportedUsage.has_value() && facts.reportedUsage->inputTokens == 123 && facts.reportedUsage->outputTokens == 45,
            "V9: the usage 123/45 of the refused answer is kept, MaybeSent");
        check(rig.session->takeFailedTurnFacts().dispatch == providers::TurnDispatch::Unspecified, "V9: consume-once");
    }
    {   // a refusal on a later turn: that turn's own usage
        Rig second(kOptIn);
        second.http->reply(toolTurn(call("b0", "workspace_read_file", R"({"path":"a"})")));
        second.http->reply(toolTurn(call("b1", "workspace_read_file", R"({"path":"a"})") + "," + call("b2", "count_items", R"({"n":"x"})"), usage));
        check(second.begin(requestWith(tools)).success(), "V9: the valid first turn");
        check(codeOf(second.submit({okResult("b0", "workspace_read_file")})) == kMismatch && second.sends() == 2, "V9: the second turn's batch is refused as a whole");
        const auto facts = second.session->takeFailedTurnFacts();
        check(facts.dispatch == providers::TurnDispatch::MaybeSent && facts.reportedUsage.has_value() && facts.reportedUsage->inputTokens == 123 && facts.reportedUsage->outputTokens == 45,
            "V9: the refused second answer's own usage 123/45, not the first turn's");
    }
    {   // a refusal whose usage is an explicit zero: a known zero, not an absent usage
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":1})"), R"({"prompt_tokens":0,"completion_tokens":0})"));
        check(codeOf(rig.begin(requestWith(tools))) == kMismatch, "V9: the refusal with an explicit zero usage");
        const auto facts = rig.session->takeFailedTurnFacts();
        check(facts.reportedUsage.has_value() && facts.reportedUsage->inputTokens == 0 && facts.reportedUsage->outputTokens == 0, "V9: 0/0 is present and zero");
    }
    {   // the refusal that comes from the limit code keeps the same fact
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", nestedArgument(64)), usage));
        check(codeOf(rig.begin(requestWith(tools))) == kLimit, "V9: the limit refusal");
        check(rig.session->takeFailedTurnFacts().reportedUsage.has_value(), "V9: ...also keeps the reported usage");
    }
}

// ---- V9b (R1-B): where and how a refused turn went wrong, as safe facts -------------------------------------------------------------------------
// The adapter reports the zero-based turn that failed, whether it answered a tool result, and - for an argument-schema refusal only - the
// DECLARED tool name, the violation kind and the schema path. Nothing the model chose (an unexpected key, a value) is ever in these facts, and
// the refusal itself (code, one send, no call published) is unchanged.
void failedTurnDiagnosticTests()
{
    using providers::ToolArgumentViolationKind;
    const AgentToolDefinition read = registryTool("workspace_read_file");
    const AgentToolDefinition counter = customTool("count_items", kCountSchema);
    const std::vector<AgentToolDefinition> tools = {read, counter};
    {   // first reply, wrong type at a declared property
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "count_items", R"({"n":"x"})")));
        check(codeOf(rig.begin(requestWith(tools))) == kMismatch && rig.sends() == 1, "V9b: the refusal keeps its code and its one send");
        const auto facts = rig.session->takeFailedTurnFacts();
        const auto& diagnostic = facts.diagnostic;
        check(diagnostic.available && diagnostic.turnIndex == 0 && !diagnostic.afterToolResult, "V9b: the first reply is turn 0, not after a tool result");
        check(diagnostic.toolName == "count_items" && diagnostic.violation == ToolArgumentViolationKind::WrongType && diagnostic.fieldPath == "$/n",
            "V9b: the declared tool, wrong_type, the schema path '$/n' (got '" + diagnostic.toolName + "' / '" + diagnostic.fieldPath + "')");
        check(!rig.session->takeFailedTurnFacts().diagnostic.available, "V9b: consume-once");
    }
    {   // a key the model chose is never recorded: the parent path and the kind only
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "count_items", R"({"n":1,"zz_model_key":true})")));
        check(codeOf(rig.begin(requestWith(tools))) == kMismatch, "V9b: an unexpected property is refused");
        const auto diagnostic = rig.session->takeFailedTurnFacts().diagnostic;
        check(diagnostic.violation == ToolArgumentViolationKind::UnexpectedProperty && diagnostic.fieldPath == "$", "V9b: the parent path '$' and unexpected_property");
        check(!has(diagnostic.toolName + diagnostic.fieldPath, "zz_model_key"), "V9b: the model's own key is nowhere in the facts");
    }
    {   // the real product tool
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":1})")));
        check(codeOf(rig.begin(requestWith(tools))) == kMismatch, "V9b: the real tool's refusal");
        const auto diagnostic = rig.session->takeFailedTurnFacts().diagnostic;
        check(diagnostic.toolName == "workspace_read_file" && diagnostic.violation == ToolArgumentViolationKind::WrongType && diagnostic.fieldPath == "$/path",
            "V9b: the real tool is named by its own definition, path '$/path'");
    }
    {   // a missing required property
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "count_items", "{}")));
        check(codeOf(rig.begin(requestWith(tools))) == kMismatch, "V9b: a missing property is refused");
        const auto diagnostic = rig.session->takeFailedTurnFacts().diagnostic;
        check(diagnostic.violation == ToolArgumentViolationKind::MissingRequired && diagnostic.fieldPath == "$/n", "V9b: missing_required names '$/n'");
    }
    {   // the second call of a batch is the offending one: its tool is named, and no call of the batch is published
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})") + "," + call("c2", "count_items", R"({"n":0})")));
        const auto turn = rig.begin(requestWith(tools));
        check(codeOf(turn) == kMismatch && !turn.success(), "V9b: the whole batch is refused");
        const auto diagnostic = rig.session->takeFailedTurnFacts().diagnostic;
        check(diagnostic.toolName == "count_items" && diagnostic.violation == ToolArgumentViolationKind::NumberRange && diagnostic.fieldPath == "$/n",
            "V9b: the offending second call is named, number_range at '$/n'");
    }
    {   // the same refusal AFTER a tool result: turn 1 and afterToolResult
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})")));
        rig.http->reply(toolTurn(call("c2", "count_items", R"({"n":"x"})")));
        check(rig.begin(requestWith(tools)).success(), "V9b: the valid first turn");
        check(!rig.session->takeFailedTurnFacts().diagnostic.available, "V9b: a successful turn leaves no failed-turn facts");
        check(codeOf(rig.submit({okResult("c1", "workspace_read_file")})) == kMismatch, "V9b: the second turn is refused");
        const auto diagnostic = rig.session->takeFailedTurnFacts().diagnostic;
        check(diagnostic.available && diagnostic.turnIndex == 1 && diagnostic.afterToolResult, "V9b: the refusal is turn 1, after a tool result");
        check(diagnostic.toolName == "count_items" && diagnostic.fieldPath == "$/n", "V9b: ...with its own tool and path");
    }
    {   // prose instead of a required tool call: the place is known, no tool or violation is invented
        Rig first(kOptIn);
        first.http->reply(textTurn("an answer in prose"));
        check(codeOf(first.begin(requestWith(tools))) == "agent_session.tool_policy_violation", "V9b: prose at the first reply is a policy violation");
        const auto firstDiagnostic = first.session->takeFailedTurnFacts().diagnostic;
        check(firstDiagnostic.available && firstDiagnostic.turnIndex == 0 && !firstDiagnostic.afterToolResult && firstDiagnostic.toolName.empty()
                  && firstDiagnostic.violation == ToolArgumentViolationKind::None && firstDiagnostic.fieldPath.empty(),
            "V9b: first-reply prose: turn 0, no tool, no violation");

        Rig later(kOptIn);
        later.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})")));
        later.http->reply(textTurn("an answer in prose"));
        check(later.begin(requestWith(tools)).success(), "V9b: the valid first turn before the prose");
        check(codeOf(later.submit({okResult("c1", "workspace_read_file")})) == "agent_session.tool_policy_violation", "V9b: prose after a tool result is a policy violation");
        const auto laterDiagnostic = later.session->takeFailedTurnFacts().diagnostic;
        check(laterDiagnostic.available && laterDiagnostic.turnIndex == 1 && laterDiagnostic.afterToolResult && laterDiagnostic.toolName.empty()
                  && laterDiagnostic.violation == ToolArgumentViolationKind::None,
            "V9b: prose after a result: turn 1, afterToolResult, no tool, no violation");
    }
    {   // a refusal that is NOT a schema mismatch leaves the violation fields empty even when the answer reached the decode
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", nestedArgument(64))));
        check(codeOf(rig.begin(requestWith(tools))) == kLimit, "V9b: the limit refusal");
        const auto diagnostic = rig.session->takeFailedTurnFacts().diagnostic;
        check(diagnostic.available && diagnostic.violation == ToolArgumentViolationKind::None && diagnostic.toolName.empty() && diagnostic.fieldPath.empty(),
            "V9b: a limit refusal carries the place but no violation");
    }
    {   // a transport failure before any answer: the turn is known, nothing else
        Rig rig(kOptIn);
        rig.http->script.push_back([](const http::HttpRequest&) {
            http::HttpResponse response;
            response.errorMessage = "transport text that must never be shown";
            response.transportFailure = http::TransportFailure::Other;
            return response;
        });
        check(!rig.begin(requestWith(tools)).success(), "V9b: a transport failure");
        const auto diagnostic = rig.session->takeFailedTurnFacts().diagnostic;
        check(diagnostic.available && diagnostic.turnIndex == 0 && !diagnostic.afterToolResult && diagnostic.violation == ToolArgumentViolationKind::None,
            "V9b: a transport failure at the first turn is reported as turn 0 without a violation");
    }
}

// ---- V5: the earlier refusals keep their order and codes ----------------------------------------------------------------------------------
void orderTests()
{
    const AgentToolDefinition read = registryTool("workspace_read_file");
    const AgentToolDefinition counter = customTool("count_items", kCountSchema);
    const std::string invalid = R"({"n":"x"})";
    {   // a forced single tool: the server calls another tool with invalid arguments -> the policy refusal, not a schema code
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "count_items", invalid)));
        auto request = requestWith({read, counter});
        request.firstTurnToolPolicy = only("workspace_read_file");
        const auto turn = rig.begin(request);
        check(codeOf(turn) == "agent_session.tool_policy_violation", "V5: a policy violation comes before schema matching, got " + codeOf(turn));
    }
    {   // parallel calls disabled, the second one invalid
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})") + "," + call("c2", "count_items", invalid)));
        auto request = requestWith({read, counter});
        request.disallowParallelToolCalls = true;
        check(codeOf(rig.begin(request)) == "agent_session.tool_policy_violation", "V5: the parallel-call refusal comes first");
    }
    {   // the total-call allowance
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})") + "," + call("c2", "count_items", invalid)));
        auto request = requestWith({read, counter});
        request.maxTotalToolCalls = 1;
        request.maxToolCallsPerTurn = 1;
        check(codeOf(rig.begin(request)) == "agent_session.response.per_turn_limit_exceeded", "V5: the per-turn limit comes first");
    }
    {   // the total allowance across turns
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})")));
        rig.http->reply(toolTurn(call("c2", "count_items", invalid)));
        auto request = requestWith({read, counter});
        request.maxTotalToolCalls = 1;
        request.maxToolCallsPerTurn = 1;
        check(rig.begin(request).success(), "V5: the first call uses the whole allowance");
        check(codeOf(rig.submit({okResult("c1", "workspace_read_file")})) == "agent_session.response.total_limit_exceeded", "V5: the total limit comes first");
    }
    {   // a reused call id
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})")));
        rig.http->reply(toolTurn(call("c1", "count_items", invalid)));
        check(rig.begin(requestWith({read, counter})).success(), "V5: the first call");
        check(codeOf(rig.submit({okResult("c1", "workspace_read_file")})) == "provider.invalid_response", "V5: a reused id comes first");
    }
    {   // usage missing: valid and invalid arguments alike
        for (const bool valid : {true, false}) {
            Rig rig(kOptIn);
            rig.http->reply(toolTurn(call("c1", "workspace_read_file", valid ? R"({"path":"a"})" : R"({"path":2})"), ""));
            check(codeOf(rig.begin(requestWith({read}))) == "provider.usage_unavailable", std::string("V5: missing usage is reported first (") + (valid ? "valid" : "invalid") + " arguments)");
        }
    }
}

// ---- V6: a stop that arrives with a complete answer -----------------------------------------------------------------------------------------
void lateStopTests()
{
    const AgentToolDefinition read = registryTool("workspace_read_file");
    {
        std::stop_source source;
        Rig rig(kOptIn);
        rig.http->replyThenStop(toolTurn(call("c1", "workspace_read_file", R"({"path":"a"})")), source);
        const auto turn = rig.begin(requestWith({read}), source.get_token());
        check(turn.success() && turn.value().finishReason == ProviderAgentFinishReason::StopRequested && turn.value().toolCalls.empty() && turn.value().usage.inputTokens == 10 && turn.value().usage.outputTokens == 5,
            "V6: a late stop with a schema-valid answer keeps its usage and releases no call, got " + codeOf(turn));
    }
    {
        std::stop_source source;
        Rig rig(kOptIn);
        rig.http->replyThenStop(toolTurn(call("c1", "workspace_read_file", R"({"path":2})")), source);
        const auto turn = rig.begin(requestWith({read}), source.get_token());
        check(codeOf(turn) == kMismatch, "V6: a late stop does not hide a schema-invalid answer, got " + codeOf(turn));
    }
}

// ---- V7: nothing of the input in a message; nothing edited -------------------------------------------------------------------------------------
void secretTests()
{
    const std::string secret = "CANARY-SECRET-7Q9";
    const AgentToolDefinition secretTool = customTool("secret_tool",
        R"({"type":"object","properties":{")" + secret + R"(":{"type":"string"}},"required":[")" + secret + R"("],"additionalProperties":false})");
    {
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "secret_tool", R"({")" + secret + R"(":1})")));
        const auto turn = rig.begin(requestWith({secretTool}));
        check(codeOf(turn) == kMismatch && !has(messageOf(turn), secret) && !has(codeOf(turn), secret), "V7: a mismatch message carries nothing of the schema or the arguments");
    }
    {
        Rig rig(kOptIn);
        const auto turn = rig.begin(requestWith({customTool("secret_tool", R"({"properties":{")" + secret + R"(":{"pattern":")" + secret + R"("}}})")}));
        check(codeOf(turn) == kSchemaUnsupported && !has(messageOf(turn), secret), "V7: an admission refusal carries nothing of the schema");
    }
    {   // the caller's request is not modified by an accepted begin
        Rig rig(kOptIn);
        rig.http->reply(toolTurn(call("c1", "secret_tool", R"({")" + secret + R"(":"v"})")));
        const auto request = requestWith({secretTool, application::proposeChangeSetToolDefinition()});
        const auto copy = request;
        check(rig.begin(request).success(), "V7: the begin with a strict and a custom tool");
        bool same = request.tools.size() == copy.tools.size() && request.systemPrompt == copy.systemPrompt && request.userContent == copy.userContent;
        for (std::size_t i = 0; same && i < request.tools.size(); ++i) {
            same = request.tools[i].name == copy.tools[i].name && request.tools[i].inputSchemaJson == copy.tools[i].inputSchemaJson
                && request.tools[i].strictInputSchema == copy.tools[i].strictInputSchema && request.tools[i].description == copy.tools[i].description;
        }
        check(same, "V7: the caller's tools (schemas, strict flags) and texts are unchanged");
    }
}

// ---- V8: the production factory -------------------------------------------------------------------------------------------------------------
class CountingCredentialStore final : public application::ICredentialStore {
public:
    mutable int loads {0};
    common::Result<void> store(const std::string&, const std::string&) override { return common::Result<void>::ok(); }
    common::Result<std::optional<std::string>> load(const std::string&) const override
    {
        ++loads;
        return common::Result<std::optional<std::string>>::ok(std::string("fake-key-not-an-os-secret"));
    }
    common::Result<void> remove(const std::string&) override { return common::Result<void>::ok(); }
};

application::Provider providerRecord(const std::string& id, const std::string& kind, const std::string& baseUrl, std::optional<std::string> reference = std::nullopt)
{
    application::Provider value;
    value.id = id;
    value.name = id;
    value.kind = kind;
    value.baseUrl = baseUrl;
    value.credentialReference = std::move(reference);
    return value;
}

void factoryTests()
{
    application::InMemoryProviderRepository repository;
    CountingCredentialStore credentials;
    check(repository.insert(providerRecord("local-1", "local", "http://127.0.0.1:9/v1")).success()
              && repository.insert(providerRecord("compat-1", "openai_compatible", "http://127.0.0.1:9/v1", std::string("ref-c"))).success()
              && repository.insert(providerRecord("openai-1", "openai", "http://127.0.0.1:9/v1", std::string("ref-o"))).success()
              && repository.insert(providerRecord("anthropic-1", "anthropic", "http://127.0.0.1:9/v1", std::string("ref-a"))).success(),
        "V8: the provider records");
    // A strict tool with an UNSUPPORTED schema: the default policy refuses it as strict, the opt-in policy as an unsupported schema. Both
    // before any request, so the real HttpClient inside the sessions is never used.
    const AgentToolDefinition strictUnsupported = customTool("strict_unsupported", R"({"type":"number"})", true);

    {   // the production constructor (two arguments) is the default policy
        providers::RealProviderAgentSessionFactory factory(credentials, repository);
        for (const char* kind : {"local", "openai_compatible"}) {
            const std::string id = std::string(kind) == "local" ? "local-1" : "compat-1";
            auto session = factory.createSession(id, kind);
            check(session.success() && dynamic_cast<OpenAICompatibleAgentSession*>(session.value().get()) != nullptr, std::string("V8: the standard factory creates the compatible session for ") + kind);
            if (session.success()) {
                const auto turn = session.value()->beginSession(requestWith({strictUnsupported}), {});
                check(codeOf(turn) == kStrictRefused, std::string("V8: the standard factory stays closed for strict tools (") + kind + "), got " + codeOf(turn));
            }
        }
    }
    {   // the explicit default
        providers::RealProviderAgentSessionFactory factory(credentials, repository, kDefaultPolicy);
        auto session = factory.createSession("local-1", "local");
        check(session.success(), "V8: the explicit default factory creates a session");
        if (session.success()) check(codeOf(session.value()->beginSession(requestWith({strictUnsupported}), {})) == kStrictRefused, "V8: the explicit default policy stays closed");
    }
    {   // the opt-in reaches local and openai_compatible sessions only
        providers::RealProviderAgentSessionFactory factory(credentials, repository, kOptIn);
        for (const char* kind : {"local", "openai_compatible"}) {
            const std::string id = std::string(kind) == "local" ? "local-1" : "compat-1";
            auto session = factory.createSession(id, kind);
            check(session.success(), std::string("V8: the opt-in factory creates a session for ") + kind);
            if (session.success()) {
                const auto turn = session.value()->beginSession(requestWith({strictUnsupported}), {});
                check(codeOf(turn) == kSchemaUnsupported, std::string("V8: the opt-in session validates the schema instead of refusing strict (") + kind + "), got " + codeOf(turn));
            }
        }
        auto openai = factory.createSession("openai-1", "openai");
        auto anthropic = factory.createSession("anthropic-1", "anthropic");
        check(openai.success() && dynamic_cast<providers::OpenAIAgentSession*>(openai.value().get()) != nullptr, "V8: the cloud openai session is the old one");
        check(anthropic.success() && dynamic_cast<providers::AnthropicAgentSession*>(anthropic.value().get()) != nullptr, "V8: the cloud anthropic session is the old one");
    }
    {   // an unknown policy: local/compatible creation fails first, before any store is read; cloud kinds do not read the value
        const int loadsBefore = credentials.loads;
        providers::RealProviderAgentSessionFactory factory(credentials, repository, static_cast<CompatibleToolSchemaPolicy>(9));
        for (const char* kind : {"local", "openai_compatible"}) {
            const std::string id = std::string(kind) == "local" ? "local-1" : "compat-1";
            const auto session = factory.createSession(id, kind);
            check(!session.success() && session.error()->code == kPolicyInvalid, std::string("V8: an unknown policy fails creation for ") + kind);
        }
        check(credentials.loads == loadsBefore, "V8: the credential store was not read for the refused creations");
        auto openai = factory.createSession("openai-1", "openai");
        check(openai.success(), "V8: a cloud kind does not look at the local policy");
    }
}

} // namespace

int main()
{
    try {
        policyTests();
        admissionTests();
        admissionOrderTests();
        validFlowTests();
        argumentRefusalTests();
        refusedBatchUsageTests();
        failedTurnDiagnosticTests();
        orderTests();
        lateStopTests();
        secretTests();
        factoryTests();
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
