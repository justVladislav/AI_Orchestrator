// L4-a: contract tests of the OpenAI-compatible (Chat Completions) agent session over a SCRIPTED fake http::IHttpClient. No socket,
// no network, no Qt, no SQLite, no threads and no sleeps: the fake changes the stop_source directly inside send(). Expected request
// bytes and response bodies are LITERAL text written here, never produced by the codec under test. Non-ASCII text is written as
// explicit UTF-8 byte escapes so the source does not depend on the compiler's source charset.
//
// The groups follow the L4 design section 7 (G1..G8); the report maps every contract to the scenario function below.
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/http/IHttpClient.hpp"
#include "ai/providers/OpenAICompatibleAgentSession.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace ai;
using providers::NextTurnToolPolicy;
using providers::OpenAICompatibleAgentSession;
using providers::ProviderAgentFinishReason;
using providers::ProviderAgentSessionRequest;
using providers::ProviderAgentTurnResponse;
using Finish = ProviderAgentFinishReason;
using TurnResult = common::Result<ProviderAgentTurnResponse>;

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

std::string codeOf(const TurnResult& result)
{
    return result.success() ? std::string {} : result.error()->code;
}

const std::string kBs(1, '\x5C');   // the JSON escape character, spelled by value
const std::string kCyr = "\xD0\x9F\xD1\x80\xD0\xB8";   // three Cyrillic letters, UTF-8

// ---- the scripted transport -----------------------------------------------------------------------------------------------------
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

    void reply(const std::string& body, int status = 200)
    {
        script.push_back([body, status](const http::HttpRequest&) {
            http::HttpResponse response;
            response.statusCode = status;
            response.body = body;
            return response;
        });
    }
    void replyTransport(http::TransportFailure cause)
    {
        script.push_back([cause](const http::HttpRequest&) {
            http::HttpResponse response;
            response.errorMessage = "transport text that must never be shown TOP-SECRET-KEY";
            response.transportFailure = cause;
            return response;
        });
    }
};

// ---- literal bodies ---------------------------------------------------------------------------------------------------------------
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

// One tool_call element; `arguments` is the argument JSON TEXT (it is placed in a JSON string, escaped).
std::string call(const std::string& id, const std::string& name, const std::string& arguments)
{
    return R"({"id":")" + id + R"(","type":"function","function":{"name":")" + name + R"(","arguments":")" + escapeForJson(arguments) + R"("}})";
}

std::string toolTurn(const std::string& calls, const std::string& usage = kUsage, const std::string& finish = "tool_calls",
    const std::string& extraMessage = "", const std::string& content = "null")
{
    return R"({"id":"x","model":"echo","choices":[{"index":0,"message":{"role":"assistant","content":)" + content + extraMessage +
           R"(,"tool_calls":[)" + calls + R"(]},"finish_reason":")" + finish + R"("}])" +
           (usage.empty() ? std::string {} : ",\"usage\":" + usage) + "}";
}

std::string textTurn(const std::string& text, const std::string& usage = kUsage, const std::string& finish = "stop")
{
    return R"({"choices":[{"index":0,"message":{"role":"assistant","content":")" + text + R"("},"finish_reason":")" + finish + R"("}])" +
           (usage.empty() ? std::string {} : ",\"usage\":" + usage) + "}";
}

// ---- requests ----------------------------------------------------------------------------------------------------------------------
application::AgentToolDefinition tool(const std::string& name, const std::string& description, const std::string& schema =
    R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})")
{
    application::AgentToolDefinition definition;
    definition.name = name;
    definition.description = description;
    definition.inputSchemaJson = schema;
    return definition;
}

ProviderAgentSessionRequest baseRequest()
{
    ProviderAgentSessionRequest request;
    request.providerId = "p-1";
    request.modelId = "m-1";
    request.apiModelId = "local-model";
    request.systemPrompt = "SYS";
    request.userContent = "USER-TASK";
    request.tools = {tool("read_file", "Read a file"), tool("list_dir", "List a folder"),
        tool("submit_result", "Submit the result", R"({"type":"object","properties":{"summary":{"type":"string"}},"required":["summary"]})")};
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

    explicit Rig(std::optional<std::string> key = std::nullopt, const std::string& kind = "local")
        : session(std::make_unique<OpenAICompatibleAgentSession>(kind, kUrl, std::move(key), http))
    {
    }
    TurnResult begin(const ProviderAgentSessionRequest& request = baseRequest(), std::stop_token stop = {})
    {
        return session->beginSession(request, std::move(stop));
    }
    TurnResult submit(std::vector<application::AgentToolResult> results, std::stop_token stop = {},
        std::optional<NextTurnToolPolicy> policy = std::nullopt)
    {
        return session->submitToolResults(std::move(results), std::move(stop), std::move(policy));
    }
    [[nodiscard]] std::size_t sends() const { return http->requests.size(); }
};

application::AgentToolResult okResult(const std::string& id, const std::string& name, const std::string& content = "{\"ok\":true}")
{
    application::AgentToolResult result;
    result.callId = id;
    result.toolName = name;
    result.success = true;
    result.contentJson = content;
    return result;
}

std::string messagesOf(const std::string& body)
{
    const auto a = body.find("\"messages\":");
    const auto b = body.find(",\"model\":");
    return (a == std::string::npos || b == std::string::npos || b < a) ? std::string {} : body.substr(a + 11, b - (a + 11));
}

bool has(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

// The advertised tools of a request body (the last member in the alphabetical key order): the history may name tools too.
std::string toolsOf(const std::string& body)
{
    const auto at = body.find("\"tools\":");
    return at == std::string::npos ? std::string {} : body.substr(at);
}

// ---- G1: literal request / response, key, no retry/proxy, typed errors ---------------------------------------------------------------
void g1RequestAndResponseTests()
{
    {   // one tool, literal bytes
        Rig rig;
        auto request = baseRequest();
        request.tools = {tool("read_file", "Read a file")};
        rig.http->reply(toolTurn(call("call_1", "read_file", R"({"path":"a.txt"})")));
        const auto turn = rig.begin(request);
        check(rig.sends() == 1, "G1: exactly one send");
        if (rig.sends() != 1) return;
        const auto& sent = rig.http->requests[0];
        check(sent.body == R"({"max_tokens":512,"messages":[{"content":"SYS","role":"system"},{"content":"USER-TASK","role":"user"}],"model":"local-model","stream":false,"temperature":0.2,"tool_choice":"required","tools":[{"function":{"description":"Read a file","name":"read_file","parameters":{"properties":{"path":{"type":"string"}},"required":["path"],"type":"object"}},"type":"function"}]})",
            "G1: the literal request body, got " + sent.body);
        check(sent.url == kUrl && sent.method == "POST", "G1: URL and POST");
        check(sent.headers.size() == 1 && sent.headers.at("Content-Type") == "application/json", "G1: no key, no Authorization");
        check(sent.connectPolicy == http::ConnectPolicy::LoopbackOnly && !sent.useEnvironmentProxy && !sent.allowRetry, "G1: LoopbackOnly, no proxy, no retry");
        check(sent.connectTimeout == std::optional<std::chrono::milliseconds>(std::chrono::milliseconds {3000})
                  && sent.totalTimeout == std::optional<std::chrono::milliseconds>(std::chrono::milliseconds {30000}) && !sent.disableTotalTimeout,
            "G1: connect 3 s, total = the turn timeout");
        check(sent.maxResponseBytes == std::optional<std::size_t>(8u * 1024u * 1024u), "G1: 8 MiB response cap");
        check(sent.cancellationRequested && !sent.cancellationRequested(), "G1: the stop token is the cancellation probe");
        check(turn.success() && turn.value().finishReason == Finish::ToolUse && turn.value().turnIndex == 0 && turn.value().toolCalls.size() == 1
                  && turn.value().toolCalls[0].callId == "call_1" && turn.value().toolCalls[0].toolName == "read_file"
                  && turn.value().toolCalls[0].argumentsJson == R"({"path":"a.txt"})" && turn.value().toolCalls[0].turnIndex == 0
                  && turn.value().toolCalls[0].ordinal == 0 && turn.value().usage.inputTokens == 10 && turn.value().usage.outputTokens == 5
                  && turn.value().assistantText.empty(),
            "G1: the normalized ToolUse turn");
    }
    {   // the connect timeout never exceeds a shorter turn timeout; a key is sent exactly
        Rig rig(std::string("k-123 abc"));
        auto request = baseRequest();
        request.turnTimeout = std::chrono::milliseconds {1000};
        rig.http->reply(toolTurn(call("c1", "read_file", "{}")));
        (void)rig.begin(request);
        check(rig.sends() == 1 && rig.http->requests[0].connectTimeout == std::optional<std::chrono::milliseconds>(std::chrono::milliseconds {1000})
                  && rig.http->requests[0].headers.at("Authorization") == "Bearer k-123 abc" && rig.http->requests[0].headers.size() == 2,
            "G1: connect = min(3 s, turn timeout) and the exact Authorization header");
    }
    {   // no tools: a plain Stop, no tools/tool_choice on the wire; non-ASCII text and escapes
        Rig rig;
        auto request = baseRequest();
        request.tools.clear();
        request.userContent = kCyr + " \"q\"\n" + kBs + " end";
        rig.http->reply(textTurn("All done"));
        const auto turn = rig.begin(request);
        check(rig.sends() == 1 && rig.http->requests[0].body == std::string(R"({"max_tokens":512,"messages":[{"content":"SYS","role":"system"},{"content":")")
                  + kCyr + " " + kBs + "\"q" + kBs + "\"" + kBs + "n" + kBs + kBs + R"( end","role":"user"}],"model":"local-model","stream":false,"temperature":0.2})",
            "G1: without tools there is no tools/tool_choice and the text is escaped literally");
        check(turn.success() && turn.value().finishReason == Finish::Stop && turn.value().assistantText == "All done" && turn.value().toolCalls.empty()
                  && turn.value().usage.inputTokens == 10,
            "G1: a Stop turn with text");
        check(codeOf(rig.submit({okResult("c", "read_file")})) == "agent_session.already_terminal" && rig.sends() == 1, "G1: Terminal after Stop");
    }
    {   // the system prompt is omitted only when empty; requested limit is reported as a diagnostic
        Rig rig;
        auto request = baseRequest();
        request.systemPrompt.clear();
        request.tools.resize(1);
        rig.http->reply(toolTurn(call("c1", "read_file", "{}")));
        const auto turn = rig.begin(request);
        check(rig.sends() == 1 && messagesOf(rig.http->requests[0].body) == R"([{"content":"USER-TASK","role":"user"}])", "G1: no empty system message");
        check(turn.success() && turn.value().diagnostics.requestedMaxOutputTokens == std::optional<std::uint64_t>(512), "G1: the requested limit is a diagnostic");
    }
    {   // typed transport / HTTP errors, fixed text, nothing secret, one send, Terminal
        struct Row { int status; http::TransportFailure cause; const char* code; };
        const std::vector<Row> rows = {
            {401, http::TransportFailure::None, "provider.auth_failed"}, {403, http::TransportFailure::None, "provider.auth_failed"},
            {404, http::TransportFailure::None, "provider.endpoint_or_model_not_found"}, {429, http::TransportFailure::None, "provider.rate_limited"},
            {500, http::TransportFailure::None, "provider.request_failed"}, {302, http::TransportFailure::None, "provider.request_failed"},
            {0, http::TransportFailure::TimedOut, "provider.timeout"}, {0, http::TransportFailure::ConnectFailed, "provider.network_error"},
            {0, http::TransportFailure::RefusedByPolicy, "provider.address_policy_refused"},
            {0, http::TransportFailure::ResponseTooLarge, "provider.invalid_response"}, {0, http::TransportFailure::BodyIncomplete, "provider.invalid_response"},
            {0, http::TransportFailure::Cancelled, "provider.cancelled"},   // not requested by the caller: a failure, not a stop
        };
        for (const Row& row : rows) {
            Rig rig(std::string("TOP-SECRET-KEY"));
            if (row.cause == http::TransportFailure::None) rig.http->reply(R"({"error":"SERVER-BODY-LEAK TOP-SECRET-KEY USER-TASK"})", row.status);
            else rig.http->replyTransport(row.cause);
            const auto turn = rig.begin();
            const std::string label = "G1: " + std::string(row.code) + " (" + std::to_string(row.status) + ")";
            check(!turn.success() && codeOf(turn) == row.code, label + ", got " + codeOf(turn));
            const std::string message = turn.success() ? std::string {} : turn.error()->message;
            check(!message.empty() && !has(message, "TOP-SECRET-KEY") && !has(message, "SERVER-BODY-LEAK") && !has(message, "USER-TASK") && !has(message, "transport text"),
                label + ": a fixed message without the key, the prompt or server text");
            check(rig.sends() == 1 && codeOf(rig.submit({okResult("c", "read_file")})) == "agent_session.already_terminal" && rig.sends() == 1,
                label + ": one send, then Terminal");
        }
    }
}

// ---- G2: the normal three-turn chain ---------------------------------------------------------------------------------------------------
void g2ChainTests()
{
    Rig rig;
    auto request = baseRequest();
    request.tools.pop_back();   // read_file, list_dir
    request.tools.push_back(tool("submit_result", "Submit the result", R"({"type":"object","properties":{"summary":{"type":"string"}},"required":["summary"]})"));
    rig.http->reply(toolTurn(call("call_1", "read_file", R"({"path":"a.txt"})"), kUsage, "tool_calls", R"(,"reasoning_content":"R1","reasoning":"R2","refusal":null)"));
    const auto first = rig.begin(request);
    check(first.success() && first.value().finishReason == Finish::ToolUse && first.value().turnIndex == 0 && first.value().toolCalls.size() == 1, "G2: turn 0 is a ToolUse");
    check(first.success() && first.value().assistantText.empty(), "G2: reasoning never becomes assistant text");

    const std::string a1 = R"({"content":"","reasoning":"R2","reasoning_content":"R1","role":"assistant","tool_calls":[{"function":{"arguments":"{\"path\":\"a.txt\"}","name":"read_file"},"id":"call_1","type":"function"}]})";
    const std::string t1 = R"({"content":"{\"text\":\"A\"}","role":"tool","tool_call_id":"call_1"})";
    const std::string head = R"({"content":"SYS","role":"system"},{"content":"USER-TASK","role":"user"})";

    rig.http->reply(toolTurn(call("call_2", "read_file", R"({"path":"b.txt"})"), R"({"prompt_tokens":30,"completion_tokens":6,"total_tokens":36})"));
    const auto second = rig.submit({okResult("call_1", "read_file", R"({"text":"A"})")});
    check(rig.sends() == 2, "G2: the second POST");
    if (rig.sends() >= 2) {
        check(messagesOf(rig.http->requests[1].body) == "[" + head + "," + a1 + "," + t1 + "]",
            "G2: POST 2 carries the unchanged instructions, the assistant tool_calls (exact arguments, reasoning kept) and the tool result, in order; got " +
                messagesOf(rig.http->requests[1].body));
        check(has(rig.http->requests[1].body, R"("tool_choice":"required")"), "G2: the default policy is required");
    }
    check(second.success() && second.value().turnIndex == 1 && second.value().toolCalls.size() == 1 && second.value().toolCalls[0].callId == "call_2"
              && second.value().toolCalls[0].turnIndex == 1 && second.value().usage.inputTokens == 30,
        "G2: turn 1 and its calls");

    const std::string a2 = R"({"content":"","role":"assistant","tool_calls":[{"function":{"arguments":"{\"path\":\"b.txt\"}","name":"read_file"},"id":"call_2","type":"function"}]})";
    const std::string t2 = R"({"content":"error: tool.denied\n{\"allowed\":[\"a.txt\"]}","role":"tool","tool_call_id":"call_2"})";
    application::AgentToolResult denied;
    denied.callId = "call_2";
    denied.toolName = "read_file";
    denied.success = false;
    denied.errorCode = "tool.denied";
    denied.contentJson = R"({"allowed":["a.txt"]})";
    rig.http->reply(toolTurn(call("call_3", "submit_result", R"({"summary":"done"})")));
    const auto third = rig.submit({denied});
    check(rig.sends() == 3, "G2: the third POST");
    if (rig.sends() == 3) {
        check(messagesOf(rig.http->requests[2].body) == "[" + head + "," + a1 + "," + t1 + "," + a2 + "," + t2 + "]",
            "G2: POST 3 carries BOTH earlier assistant/tool pairs in order; a failed result keeps its error code and its explanation; got " +
                messagesOf(rig.http->requests[2].body));
    }
    check(third.success() && third.value().finishReason == Finish::ToolUse && third.value().turnIndex == 2 && third.value().toolCalls.size() == 1
              && third.value().toolCalls[0].toolName == "submit_result" && third.value().toolCalls[0].argumentsJson == R"({"summary":"done"})",
        "G2: the terminal tool call is returned for the caller to execute; the adapter executes nothing");
    check(rig.http->unexpected == 0 && rig.sends() == 3, "G2: three sends in total, none unexpected");
}

// ---- G3: two pending calls, canonical order, rejected submissions ------------------------------------------------------------------------
void g3CorrelationTests()
{
    Rig rig;
    rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})") + "," + call("c2", "list_dir", R"({"path":"."})")));
    const auto first = rig.begin();
    check(first.success() && first.value().toolCalls.size() == 2 && first.value().toolCalls[0].callId == "c1" && first.value().toolCalls[0].ordinal == 0
              && first.value().toolCalls[1].callId == "c2" && first.value().toolCalls[1].ordinal == 1,
        "G3: two pending calls with ordinals");

    application::AgentToolResult mismatch = okResult("c1", "list_dir");
    const std::vector<std::pair<std::string, std::vector<application::AgentToolResult>>> bad = {
        {"agent_session.empty_tool_results", {}},
        {"agent_session.missing_tool_result", {okResult("c1", "read_file")}},
        {"agent_session.unknown_tool_result", {okResult("c1", "read_file"), okResult("c9", "list_dir")}},
        {"agent_session.duplicate_tool_result", {okResult("c1", "read_file"), okResult("c1", "read_file"), okResult("c2", "list_dir")}},
        {"agent_session.tool_name_mismatch", {mismatch, okResult("c2", "list_dir")}},
        {"agent_session.unknown_tool_result", {okResult("", "read_file"), okResult("c2", "list_dir")}},
    };
    for (const auto& row : bad) {
        const auto turn = rig.submit(row.second);
        check(codeOf(turn) == row.first, "G3: " + row.first + ", got " + codeOf(turn));
    }
    check(rig.sends() == 1, "G3: no rejected submission sent anything");

    // The corrected submission continues; the wire order is the order of the pending calls, whatever the input order was.
    rig.http->reply(textTurn("unused"));   // a Stop here would be a policy violation: tools are declared
    const auto next = rig.submit({okResult("c2", "list_dir", R"({"e":2})"), okResult("c1", "read_file", R"({"e":1})")});
    check(rig.sends() == 2, "G3: exactly one more send after the corrected submission");
    if (rig.sends() == 2) {
        const std::string assistant = R"({"content":"","role":"assistant","tool_calls":[{"function":{"arguments":"{\"path\":\"a\"}","name":"read_file"},"id":"c1","type":"function"},{"function":{"arguments":"{\"path\":\".\"}","name":"list_dir"},"id":"c2","type":"function"}]})";
        check(messagesOf(rig.http->requests[1].body) ==
                  R"([{"content":"SYS","role":"system"},{"content":"USER-TASK","role":"user"},)" + assistant +
                      R"(,{"content":"{\"e\":1}","role":"tool","tool_call_id":"c1"},{"content":"{\"e\":2}","role":"tool","tool_call_id":"c2"}])",
            "G3: canonical result order, and the rejected attempts did not duplicate any history; got " + messagesOf(rig.http->requests[1].body));
    }
    check(codeOf(next) == "agent_session.tool_policy_violation", "G3: the scripted text answer is refused because a tool call was required");
}

// ---- G4: policies ----------------------------------------------------------------------------------------------------------------------------
void g4PolicyTests()
{
    {   // first-turn policy: one name -> named choice and one tool; two names -> required over the subset
        Rig rig;
        auto request = baseRequest();
        request.firstTurnToolPolicy = NextTurnToolPolicy {{"submit_result"}, false};
        rig.http->reply(toolTurn(call("c1", "submit_result", R"({"summary":"s"})")));
        const auto turn = rig.begin(request);
        check(rig.sends() == 1 && has(rig.http->requests[0].body, R"("tool_choice":{"function":{"name":"submit_result"},"type":"function"})")
                  && has(rig.http->requests[0].body, R"("name":"submit_result")") && !has(rig.http->requests[0].body, R"("name":"read_file")"),
            "G4: a one-name first-turn policy is a named choice over one tool");
        check(turn.success() && turn.value().finishReason == Finish::ToolUse, "G4: and the named answer is accepted");
    }
    {
        Rig rig;
        auto request = baseRequest();
        request.firstTurnToolPolicy = NextTurnToolPolicy {{"read_file", "list_dir"}, false};
        rig.http->reply(toolTurn(call("c1", "list_dir", R"({"path":"."})")));
        const auto turn = rig.begin(request);
        check(rig.sends() == 1 && has(rig.http->requests[0].body, R"("tool_choice":"required")") && has(rig.http->requests[0].body, R"("name":"list_dir")")
                  && !has(rig.http->requests[0].body, R"("name":"submit_result")"),
            "G4: a two-name policy is required over exactly those tools");
        check(turn.success(), "G4: an allowed tool is accepted");
    }
    {   // next-turn policy applies to one turn only; the following turn returns to the full set
        Rig rig;
        rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})")));
        (void)rig.begin();
        rig.http->reply(toolTurn(call("c2", "submit_result", R"({"summary":"s"})")));
        const auto second = rig.submit({okResult("c1", "read_file")}, {}, NextTurnToolPolicy {{"submit_result"}, true});
        rig.http->reply(toolTurn(call("c3", "read_file", R"({"path":"b"})")));
        const auto third = rig.submit({okResult("c2", "submit_result")});
        check(rig.sends() == 3, "G4: three sends");
        if (rig.sends() == 3) {
            const auto& two = rig.http->requests[1].body;
            const auto& three = rig.http->requests[2].body;
            check(has(two, R"("tool_choice":{"function":{"name":"submit_result"},"type":"function"})") && has(two, R"("parallel_tool_calls":false)")
                      && !has(toolsOf(two), R"("name":"read_file")"),
                "G4: the next-turn policy names the tool, disables parallel calls and filters the set for ITS turn");
            check(has(three, R"("tool_choice":"required")") && !has(three, "parallel_tool_calls") && has(toolsOf(three), R"("name":"read_file")") && has(toolsOf(three), R"("name":"list_dir")"),
                "G4: the following turn is back to the full set, required, parallel allowed");
        }
        check(second.success() && third.success(), "G4: both answers accepted");
    }
    {   // session-wide parallel switch: on every turn; the answer is checked
        Rig rig;
        auto request = baseRequest();
        request.disallowParallelToolCalls = true;
        rig.http->reply(toolTurn(call("c1", "read_file", "{}") + "," + call("c2", "list_dir", "{}")));
        const auto turn = rig.begin(request);
        check(rig.sends() == 1 && has(rig.http->requests[0].body, R"("parallel_tool_calls":false)"), "G4: parallel_tool_calls=false is sent");
        check(codeOf(turn) == "agent_session.tool_policy_violation", "G4: two calls despite the switch: a violation, got " + codeOf(turn));
        check(codeOf(rig.submit({okResult("c1", "read_file"), okResult("c2", "list_dir")})) == "agent_session.already_terminal" && rig.sends() == 1,
            "G4: Terminal: no call was released and nothing is sent again");
    }
    {   // the server ignores required / the subset / the named choice
        struct Row { std::string name; std::string body; std::optional<NextTurnToolPolicy> policy; };
        const std::vector<Row> rows = {
            {"text instead of a tool call", textTurn("I will just answer"), std::nullopt},
            {"empty text instead of a tool call", textTurn(""), std::nullopt},
            {"a tool outside the allowed subset", toolTurn(call("c2", "read_file", "{}")), NextTurnToolPolicy {{"list_dir", "submit_result"}, false}},
            {"another tool than the named one", toolTurn(call("c2", "list_dir", "{}")), NextTurnToolPolicy {{"submit_result"}, false}},
            {"two calls under a one-turn parallel switch", toolTurn(call("c2", "read_file", "{}") + "," + call("c3", "list_dir", "{}")), NextTurnToolPolicy {{}, true}},
        };
        for (const Row& row : rows) {
            Rig rig;
            rig.http->reply(toolTurn(call("c1", "read_file", "{}")));
            (void)rig.begin();
            rig.http->reply(row.body);
            const auto turn = rig.submit({okResult("c1", "read_file")}, {}, row.policy);
            check(codeOf(turn) == "agent_session.tool_policy_violation", "G4: " + row.name + ": a violation, got " + codeOf(turn));
            check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.already_terminal" && rig.sends() == 2, "G4: " + row.name + ": Terminal, no second send");
        }
    }
    {   // refused before any HTTP: unknown / repeated names, strict schemas, bad definitions
        {
            Rig rig;
            rig.http->reply(toolTurn(call("c1", "read_file", "{}")));
            (void)rig.begin();
            check(codeOf(rig.submit({okResult("c1", "read_file")}, {}, NextTurnToolPolicy {{"nope"}, false})) == "agent_session.invalid_next_turn_policy", "G4: an unknown next-turn name");
            check(codeOf(rig.submit({okResult("c1", "read_file")}, {}, NextTurnToolPolicy {{"read_file", "read_file"}, false})) == "agent_session.invalid_next_turn_policy", "G4: a repeated next-turn name");
            check(rig.sends() == 1, "G4: neither sent anything, the session still waits");
            rig.http->reply(toolTurn(call("c2", "read_file", "{}")));
            check(rig.submit({okResult("c1", "read_file")}).success() && rig.sends() == 2, "G4: and the corrected submission continues");
        }
        {
            Rig rig;
            auto request = baseRequest();
            request.firstTurnToolPolicy = NextTurnToolPolicy {{"nope"}, false};
            check(codeOf(rig.begin(request)) == "agent_session.invalid_first_turn_policy" && rig.sends() == 0, "G4: an unknown first-turn name: 0 sends");
            request.firstTurnToolPolicy = NextTurnToolPolicy {{"list_dir", "list_dir"}, false};
            check(codeOf(rig.begin(request)) == "agent_session.invalid_first_turn_policy" && rig.sends() == 0, "G4: a repeated first-turn name: 0 sends");
            rig.http->reply(toolTurn(call("c1", "read_file", "{}")));
            check(rig.begin().success() && rig.sends() == 1, "G4: the session stayed Idle: a valid begin works");
        }
        struct Bad { std::string name; std::function<void(ProviderAgentSessionRequest&)> mutate; const char* code; };
        const std::vector<Bad> bad = {
            {"strict schema", [](ProviderAgentSessionRequest& r) { r.tools[0].strictInputSchema = true; }, "agent_session.strict_schema_unsupported"},
            {"schema not JSON", [](ProviderAgentSessionRequest& r) { r.tools[1].inputSchemaJson = "{bad"; }, "agent_session.invalid_tool_definition"},
            {"schema not an object", [](ProviderAgentSessionRequest& r) { r.tools[1].inputSchemaJson = "[1]"; }, "agent_session.invalid_tool_definition"},
            {"schema empty", [](ProviderAgentSessionRequest& r) { r.tools[1].inputSchemaJson.clear(); }, "agent_session.invalid_tool_definition"},
            {"empty tool name", [](ProviderAgentSessionRequest& r) { r.tools[1].name.clear(); }, "agent_session.invalid_tool_definition"},
            {"duplicate tool names", [](ProviderAgentSessionRequest& r) { r.tools[1].name = r.tools[0].name; }, "agent_session.request.duplicate_tool_name"},
            {"a write tool", [](ProviderAgentSessionRequest& r) { r.tools[1].readOnly = false; }, "agent_session.request.write_tool"},
        };
        for (const Bad& row : bad) {
            Rig rig;
            auto request = baseRequest();
            row.mutate(request);
            check(codeOf(rig.begin(request)) == row.code && rig.sends() == 0, "G4: " + row.name + ": " + row.code + " before any HTTP");
            rig.http->reply(toolTurn(call("c1", "read_file", "{}")));
            check(rig.begin().success(), "G4: " + row.name + ": the session stayed Idle");
        }
    }
}

// ---- G5: invalid responses, usage, length ---------------------------------------------------------------------------------------------------------
void g5ResponseTests()
{
    const std::string ok1 = call("c1", "read_file", R"({"path":"a"})");
    struct Row { std::string name; std::string body; std::string code; };
    const auto msg = [](const std::string& message, const std::string& finish = "tool_calls") {
        return R"({"choices":[{"message":)" + message + R"(,"finish_reason":")" + finish + R"("}],"usage":)" + kUsage + "}";
    };
    const std::vector<Row> rows = {
        {"broken JSON", "{\"choices\":[", "provider.invalid_response"},
        {"array root", "[]", "provider.invalid_response"},
        {"no choices", R"({"usage":)" + kUsage + "}", "provider.invalid_response"},
        {"two choices", R"({"choices":[{"message":{"role":"assistant","content":"a"},"finish_reason":"stop"},{"message":{"role":"assistant","content":"b"},"finish_reason":"stop"}],"usage":)" + kUsage + "}", "provider.invalid_response"},
        {"role user", msg(R"({"role":"user","content":"x"})", "stop"), "provider.invalid_response"},
        {"finish unknown", textTurn("x", kUsage, "content_filter"), "provider.invalid_response"},
        {"finish function_call", textTurn("x", kUsage, "function_call"), "provider.invalid_response"},
        {"legacy function_call field", msg(R"({"role":"assistant","content":null,"function_call":{"name":"read_file","arguments":"{}"}})"), "provider.invalid_response"},
        {"content an array", msg(R"({"role":"assistant","content":[{"type":"text","text":"x"}],"tool_calls":[)" + ok1 + "]}"), "provider.invalid_response"},
        {"tool_calls not an array", msg(R"({"role":"assistant","content":null,"tool_calls":{"id":"c1"}})"), "provider.invalid_response"},
        {"tool_call not an object", msg(R"({"role":"assistant","content":null,"tool_calls":[1]})"), "provider.invalid_response"},
        {"type not function", msg(R"({"role":"assistant","content":null,"tool_calls":[{"id":"c1","type":"custom","function":{"name":"read_file","arguments":"{}"}}]})"), "provider.invalid_response"},
        {"id missing", msg(R"({"role":"assistant","content":null,"tool_calls":[{"type":"function","function":{"name":"read_file","arguments":"{}"}}]})"), "provider.invalid_response"},
        {"id empty", msg(R"({"role":"assistant","content":null,"tool_calls":[{"id":"","type":"function","function":{"name":"read_file","arguments":"{}"}}]})"), "provider.invalid_response"},
        {"name empty", toolTurn(R"({"id":"c1","type":"function","function":{"name":"","arguments":"{}"}})"), "provider.invalid_response"},
        {"arguments missing", toolTurn(R"({"id":"c1","type":"function","function":{"name":"read_file"}})"), "provider.invalid_response"},
        {"arguments an object", toolTurn(R"({"id":"c1","type":"function","function":{"name":"read_file","arguments":{"path":"a"}}})"), "provider.invalid_response"},
        {"arguments invalid JSON", toolTurn(call("c1", "read_file", "{bad")), "provider.invalid_response"},
        {"arguments a JSON array", toolTurn(call("c1", "read_file", "[1]")), "provider.invalid_response"},
        {"arguments empty text", toolTurn(call("c1", "read_file", "")), "provider.invalid_response"},
        {"unknown tool name", toolTurn(call("c1", "delete_everything", "{}")), "provider.invalid_response"},
        {"duplicate id in a batch", toolTurn(call("c1", "read_file", "{}") + "," + call("c1", "list_dir", "{}")), "provider.invalid_response"},
        {"one bad call refuses the whole batch", toolTurn(call("c1", "read_file", "{}") + "," + call("c2", "read_file", "{bad")), "provider.invalid_response"},
        {"finish tool_calls without calls", textTurn("x", kUsage, "tool_calls"), "provider.invalid_response"},
        {"malformed arguments outrank missing usage", toolTurn(call("c1", "read_file", "{bad"), ""), "provider.invalid_response"},
        {"missing usage outranks the policy (text with tools)", textTurn("x", ""), "provider.usage_unavailable"},
        {"text with tools declared is a policy violation", textTurn("I am done"), "agent_session.tool_policy_violation"},
        // usage
        {"usage absent", toolTurn(ok1, ""), "provider.usage_unavailable"},
        {"usage null", toolTurn(ok1, "null"), "provider.usage_unavailable"},
        {"usage empty object", toolTurn(ok1, "{}"), "provider.usage_unavailable"},
        {"only prompt_tokens", toolTurn(ok1, R"({"prompt_tokens":5})"), "provider.usage_unavailable"},
        {"only completion_tokens", toolTurn(ok1, R"({"completion_tokens":5})"), "provider.usage_unavailable"},
        {"prompt negative", toolTurn(ok1, R"({"prompt_tokens":-1,"completion_tokens":5})"), "provider.usage_unavailable"},
        {"prompt a fraction", toolTurn(ok1, R"({"prompt_tokens":5.5,"completion_tokens":5})"), "provider.usage_unavailable"},
        {"prompt a string", toolTurn(ok1, R"({"prompt_tokens":"5","completion_tokens":5})"), "provider.usage_unavailable"},
        {"prompt a boolean", toolTurn(ok1, R"({"prompt_tokens":true,"completion_tokens":5})"), "provider.usage_unavailable"},
        {"prompt null", toolTurn(ok1, R"({"prompt_tokens":null,"completion_tokens":5})"), "provider.usage_unavailable"},
        {"prompt above uint64", toolTurn(ok1, R"({"prompt_tokens":18446744073709551616,"completion_tokens":5})"), "provider.usage_unavailable"},
        {"total mismatch", toolTurn(ok1, R"({"prompt_tokens":10,"completion_tokens":5,"total_tokens":16})"), "provider.usage_unavailable"},
        {"total a string", toolTurn(ok1, R"({"prompt_tokens":10,"completion_tokens":5,"total_tokens":"15"})"), "provider.usage_unavailable"},
        {"total overflow", toolTurn(ok1, R"({"prompt_tokens":18446744073709551615,"completion_tokens":1,"total_tokens":0})"), "provider.usage_unavailable"},
        // accepted
        {"explicit zero usage is a value", toolTurn(ok1, R"({"prompt_tokens":0,"completion_tokens":0,"total_tokens":0})"), ""},
        {"uint64 maximum", toolTurn(ok1, R"({"prompt_tokens":18446744073709551615,"completion_tokens":0,"total_tokens":18446744073709551615})"), ""},
        {"tool_calls beside finish stop make a ToolUse", toolTurn(ok1, kUsage, "stop"), ""},
        {"content text beside the calls is kept", toolTurn(ok1, kUsage, "tool_calls", "", "\"thinking out loud\""), ""},
    };
    for (const Row& row : rows) {
        Rig rig;
        rig.http->reply(row.body);
        const auto turn = rig.begin();
        check(codeOf(turn) == row.code, "G5: " + row.name + ": code '" + codeOf(turn) + "' expected '" + row.code + "'");
        check(rig.sends() == 1, "G5: " + row.name + ": one send, never a repair");
        if (!row.code.empty()) {
            check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.already_terminal" && rig.sends() == 1, "G5: " + row.name + ": Terminal, nothing released");
        }
    }
    {   // the exact numbers of the accepted rows
        Rig rig;
        rig.http->reply(toolTurn(ok1, R"({"prompt_tokens":18446744073709551615,"completion_tokens":0,"total_tokens":18446744073709551615})"));
        const auto turn = rig.begin();
        check(turn.success() && turn.value().usage.inputTokens == 18446744073709551615ULL && turn.value().usage.outputTokens == 0
                  && turn.value().usage.cacheReadInputTokens == 0 && turn.value().usage.longContext.empty() && turn.value().usage.accountingTrusted,
            "G5: the exact counters, nothing backend-derived is filled");
    }
    {   // length: nothing is executed, even when the server began a tool call; usage is still required
        Rig rig;
        rig.http->reply(toolTurn(ok1, kUsage, "length", "", "\"partial\""));
        const auto turn = rig.begin();
        check(turn.success() && turn.value().finishReason == Finish::MaxOutputTokens && turn.value().toolCalls.empty() && turn.value().usage.outputTokens == 5
                  && turn.value().diagnostics.incompleteReason == "max_output_tokens" && turn.value().turnIndex == 0,
            "G5: length is MaxOutputTokens with no executable call");
        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.already_terminal" && rig.sends() == 1, "G5: Terminal after length");
        Rig noUsage;
        noUsage.http->reply(toolTurn(ok1, "", "length"));
        check(codeOf(noUsage.begin()) == "provider.usage_unavailable", "G5: a length turn without usage is refused, not accepted for free");
    }
}

// ---- G6: the state machine and the caller's limits -----------------------------------------------------------------------------------------------------------
void g6StateAndLimitTests()
{
    {
        Rig rig;
        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.not_started" && rig.sends() == 0, "G6: submit before begin");
        auto bad = baseRequest();
        bad.maxTurns = 0;
        check(codeOf(rig.begin(bad)) == "agent_session.request.invalid_max_turns" && rig.sends() == 0, "G6: an invalid begin sends nothing");
        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.not_started", "G6: and the session is still Idle");
        rig.http->reply(toolTurn(call("c1", "read_file", "{}")));
        check(rig.begin().success(), "G6: a valid begin after the refusal");
        check(codeOf(rig.begin()) == "agent_session.invalid_state" && rig.sends() == 1, "G6: a second begin while waiting");
    }
    {   // Terminal after Stop / error / cancel / length / MaxTurns: every entry is refused without a send
        const auto terminalAfter = [](const std::string& name, const std::function<void(Rig&)>& drive) {
            Rig rig;
            drive(rig);
            const std::size_t before = rig.sends();
            check(codeOf(rig.begin()) == "agent_session.already_terminal", "G6: begin after " + name);
            check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.already_terminal", "G6: submit after " + name);
            check(rig.sends() == before, "G6: no send after " + name);
        };
        terminalAfter("Stop", [](Rig& r) { auto q = baseRequest(); q.tools.clear(); r.http->reply(textTurn("done")); (void)r.begin(q); });
        terminalAfter("an HTTP error", [](Rig& r) { r.http->reply("{}", 500); (void)r.begin(); });
        terminalAfter("a pre-cancel", [](Rig& r) { std::stop_source s; s.request_stop(); (void)r.begin(baseRequest(), s.get_token()); });
        terminalAfter("length", [](Rig& r) { r.http->reply(toolTurn(call("c1", "read_file", "{}"), kUsage, "length")); (void)r.begin(); });
    }
    {   // maxTurns = number of permitted HTTP turns
        Rig one;
        auto request = baseRequest();
        request.maxTurns = 1;
        one.http->reply(toolTurn(call("c1", "read_file", "{}")));
        check(one.begin(request).success(), "G6: maxTurns=1 permits the begin turn");
        const auto stopped = one.submit({okResult("c1", "read_file")});
        check(stopped.success() && stopped.value().finishReason == Finish::MaxTurns && stopped.value().turnIndex == 1 && stopped.value().toolCalls.empty() && one.sends() == 1,
            "G6: maxTurns=1: the next turn is MaxTurns with index 1 and no send");
        check(codeOf(one.submit({okResult("c1", "read_file")})) == "agent_session.already_terminal", "G6: Terminal after MaxTurns");

        Rig two;
        request.maxTurns = 2;
        two.http->reply(toolTurn(call("c1", "read_file", "{}")));
        two.http->reply(toolTurn(call("c2", "read_file", "{}")));
        (void)two.begin(request);
        check(two.submit({okResult("c1", "read_file")}).success() && two.sends() == 2, "G6: maxTurns=2 permits the second HTTP turn");
        const auto last = two.submit({okResult("c2", "read_file")});
        check(last.success() && last.value().finishReason == Finish::MaxTurns && last.value().turnIndex == 2 && two.sends() == 2, "G6: and refuses the third with index 2");
    }
    {   // per-turn and total call limits, without wrap
        Rig perTurn;
        auto request = baseRequest();
        request.maxToolCallsPerTurn = 1;
        perTurn.http->reply(toolTurn(call("c1", "read_file", "{}") + "," + call("c2", "list_dir", "{}")));
        check(codeOf(perTurn.begin(request)) == "agent_session.response.per_turn_limit_exceeded", "G6: more calls than maxToolCallsPerTurn: refused");
        Rig total;
        request = baseRequest();
        request.maxTotalToolCalls = 2;
        request.maxToolCallsPerTurn = 2;
        total.http->reply(toolTurn(call("c1", "read_file", "{}") + "," + call("c2", "list_dir", "{}")));
        total.http->reply(toolTurn(call("c3", "read_file", "{}")));
        (void)total.begin(request);
        check(codeOf(total.submit({okResult("c1", "read_file"), okResult("c2", "list_dir")})) == "agent_session.response.total_limit_exceeded", "G6: a batch above the remaining total: refused whole");
        check(codeOf(total.submit({okResult("c3", "read_file")})) == "agent_session.already_terminal", "G6: Terminal, the refused call is not pending");
        Rig exact;
        request.maxTotalToolCalls = 3;
        exact.http->reply(toolTurn(call("c1", "read_file", "{}") + "," + call("c2", "list_dir", "{}")));
        exact.http->reply(toolTurn(call("c3", "read_file", "{}")));
        (void)exact.begin(request);
        check(exact.submit({okResult("c1", "read_file"), okResult("c2", "list_dir")}).success(), "G6: exactly the remaining total is accepted");
    }
    {   // an id is never reused between turns
        Rig rig;
        rig.http->reply(toolTurn(call("c1", "read_file", "{}")));
        rig.http->reply(toolTurn(call("c1", "list_dir", "{}")));
        (void)rig.begin();
        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "provider.invalid_response" && codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.already_terminal",
            "G6: a reused call id is refused and ends the session");
    }
    {   // admission failures: Idle, 0 sends
        struct Bad { std::string name; std::function<void(ProviderAgentSessionRequest&)> mutate; const char* code; };
        const std::vector<Bad> bad = {
            {"empty api model", [](ProviderAgentSessionRequest& r) { r.apiModelId.clear(); }, "agent_session.request.empty_api_model_id"},
            {"timeout zero", [](ProviderAgentSessionRequest& r) { r.turnTimeout = std::chrono::milliseconds {0}; }, "agent_session.request.invalid_turn_timeout"},
            {"temperature NaN", [](ProviderAgentSessionRequest& r) { r.temperature = std::nan(""); }, "agent_session.request.invalid_temperature"},
            {"temperature negative", [](ProviderAgentSessionRequest& r) { r.temperature = -1.0; }, "agent_session.request.invalid_temperature"},
            {"user text not UTF-8", [](ProviderAgentSessionRequest& r) { r.userContent = "bad \xFF\xFE"; }, "agent_session.invalid_utf8"},
        };
        for (const Bad& row : bad) {
            Rig rig;
            auto request = baseRequest();
            row.mutate(request);
            check(codeOf(rig.begin(request)) == row.code && rig.sends() == 0, "G6: " + row.name + " -> " + row.code + ", 0 sends");
        }
    }
}

// ---- G7: cancellation and secrets ------------------------------------------------------------------------------------------------------------------------------
void g7CancellationTests()
{
    {   // pre-cancel
        Rig rig;
        std::stop_source stop;
        stop.request_stop();
        const auto turn = rig.begin(baseRequest(), stop.get_token());
        check(turn.success() && turn.value().finishReason == Finish::StopRequested && turn.value().toolCalls.empty() && rig.sends() == 0, "G7: a pre-cancel is StopRequested with 0 sends");
        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.already_terminal", "G7: Terminal");
    }
    {   // a transport cancelled in flight: nothing usable, empty usage
        Rig rig;
        std::stop_source stop;
        rig.http->script.push_back([&stop](const http::HttpRequest&) {
            stop.request_stop();
            http::HttpResponse response;
            response.errorMessage = "aborted";
            response.transportFailure = http::TransportFailure::Cancelled;
            return response;
        });
        const auto turn = rig.begin(baseRequest(), stop.get_token());
        check(turn.success() && turn.value().finishReason == Finish::StopRequested && turn.value().usage.inputTokens == 0 && turn.value().usage.outputTokens == 0 && turn.value().toolCalls.empty() && rig.sends() == 1,
            "G7: an in-flight cancel carries an empty payload and never a transport failure");
    }
    {   // a late stop after a COMPLETE answer: its usage survives, no call and no text is released
        Rig rig;
        std::stop_source stop;
        rig.http->script.push_back([&stop](const http::HttpRequest&) {
            stop.request_stop();
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = toolTurn(call("c1", "read_file", R"({"path":"a"})"), R"({"prompt_tokens":77,"completion_tokens":9,"total_tokens":86})", "tool_calls", "", "\"some text\"");
            return response;
        });
        const auto turn = rig.begin(baseRequest(), stop.get_token());
        check(turn.success() && turn.value().finishReason == Finish::StopRequested && turn.value().usage.inputTokens == 77 && turn.value().usage.outputTokens == 9
                  && turn.value().toolCalls.empty() && turn.value().assistantText.empty() && turn.value().turnIndex == 0 && rig.sends() == 1,
            "G7: StopRequested keeps the answer's reported usage, releases no call and no text");
        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.already_terminal" && rig.sends() == 1, "G7: Terminal, no second send");
    }
    {   // the same on a later turn
        Rig rig;
        std::stop_source stop;
        rig.http->reply(toolTurn(call("c1", "read_file", "{}")));
        (void)rig.begin(baseRequest(), stop.get_token());
        rig.http->script.push_back([&stop](const http::HttpRequest&) {
            stop.request_stop();
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = toolTurn(call("c2", "read_file", "{}"), R"({"prompt_tokens":40,"completion_tokens":3})");
            return response;
        });
        const auto turn = rig.submit({okResult("c1", "read_file")}, stop.get_token());
        check(turn.success() && turn.value().finishReason == Finish::StopRequested && turn.value().usage.inputTokens == 40 && turn.value().turnIndex == 1 && turn.value().toolCalls.empty(),
            "G7: a late stop on turn 1 reports turn 1 and its usage");
        Rig pre;
        pre.http->reply(toolTurn(call("c1", "read_file", "{}")));
        (void)pre.begin();
        std::stop_source stopped;
        stopped.request_stop();
        const auto cancelled = pre.submit({okResult("c1", "read_file")}, stopped.get_token());
        check(cancelled.success() && cancelled.value().finishReason == Finish::StopRequested && cancelled.value().turnIndex == 1 && pre.sends() == 1, "G7: a pre-cancelled submit sends nothing");
    }
    {   // a throwing transport: a fixed message, no secret, Terminal
        Rig rig(std::string("TOP-SECRET-KEY"));
        rig.http->script.push_back([](const http::HttpRequest&) -> http::HttpResponse { throw std::runtime_error("TOP-SECRET-KEY USER-TASK exploded"); });
        const auto turn = rig.begin();
        check(codeOf(turn) == "provider.request_failed" && !has(turn.error()->message, "TOP-SECRET-KEY") && !has(turn.error()->message, "USER-TASK"), "G7: an exception becomes a fixed failure without the key or the prompt");
        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.already_terminal", "G7: and ends the session");
    }
    {   // refusal messages never carry the key, a prompt, an argument or a result
        Rig rig(std::string("TOP-SECRET-KEY"));
        rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"ARG-SECRET"})")));
        (void)rig.begin();
        const auto bad = rig.submit({okResult("c1", "list_dir", "RESULT-SECRET")});
        check(codeOf(bad) == "agent_session.tool_name_mismatch" && !has(bad.error()->message, "RESULT-SECRET") && !has(bad.error()->message, "ARG-SECRET") && !has(bad.error()->message, "TOP-SECRET-KEY"),
            "G7: a correlation refusal names no argument, result or key");
    }
}

// ---- G8: independent objects, transport ownership, admission of the transport and the key -------------------------------------------------------------------
void g8IndependenceTests()
{
    {   // two interleaved sessions never share history
        Rig a;
        Rig b;
        auto requestA = baseRequest();
        requestA.systemPrompt = "SYS-A";
        requestA.userContent = "TASK-A";
        requestA.apiModelId = "model-a";
        auto requestB = baseRequest();
        requestB.systemPrompt = "SYS-B";
        requestB.userContent = "TASK-B";
        requestB.apiModelId = "model-b";
        a.http->reply(toolTurn(call("a1", "read_file", R"({"path":"A"})")));
        b.http->reply(toolTurn(call("b1", "list_dir", R"({"path":"B"})")));
        (void)a.begin(requestA);
        (void)b.begin(requestB);
        a.http->reply(toolTurn(call("a2", "read_file", "{}")));
        b.http->reply(toolTurn(call("b2", "list_dir", "{}")));
        (void)b.submit({okResult("b1", "list_dir", "{\"b\":1}")});
        (void)a.submit({okResult("a1", "read_file", "{\"a\":1}")});
        check(a.sends() == 2 && b.sends() == 2, "G8: two sends each");
        if (a.sends() == 2 && b.sends() == 2) {
            const std::string& bodyA = a.http->requests[1].body;
            const std::string& bodyB = b.http->requests[1].body;
            check(has(bodyA, "SYS-A") && has(bodyA, "TASK-A") && has(bodyA, "a1") && has(bodyA, R"("model":"model-a")")
                      && !has(bodyA, "SYS-B") && !has(bodyA, "TASK-B") && !has(bodyA, "b1") && !has(bodyA, "model-b"),
                "G8: session A carries only its own system, task, ids and model");
            check(has(bodyB, "SYS-B") && has(bodyB, "TASK-B") && has(bodyB, "b1") && has(bodyB, R"("model":"model-b")") && !has(bodyB, "SYS-A") && !has(bodyB, "TASK-A") && !has(bodyB, "a1") && !has(bodyB, "model-a"),
                "G8: session B carries only its own");
        }
    }
    {   // the session keeps the shared transport alive although the caller dropped its pointer
        auto http = std::make_shared<ScriptedHttp>();
        ScriptedHttp* raw = http.get();
        OpenAICompatibleAgentSession session("local", kUrl, std::nullopt, http);
        http.reset();
        raw->reply(toolTurn(call("c1", "read_file", "{}")));
        check(session.beginSession(baseRequest(), {}).success() && raw->requests.size() == 1, "G8: the transport outlives the caller's local pointer");
    }
    {   // a null transport, a bad key, a wrong kind, an empty URL: refused before any send; the session stays Idle
        OpenAICompatibleAgentSession noTransport("local", kUrl, std::nullopt, nullptr);
        check(codeOf(noTransport.beginSession(baseRequest(), {})) == "agent_session.transport_unavailable", "G8: a null transport");
        const std::vector<std::pair<std::string, std::optional<std::string>>> keys = {
            {"CRLF", std::string("abc\r\nX-Evil: 1")}, {"LF", std::string("abc\ndef")}, {"NUL", std::string("abc\0def", 7)}, {"tab", std::string("a\tb")}, {"empty", std::string()}};
        for (const auto& key : keys) {
            Rig rig(key.second);
            check(codeOf(rig.begin()) == "credential.invalid" && rig.sends() == 0, "G8: a key with " + key.first + " is refused before the send");
        }
        Rig anthropic(std::nullopt, "anthropic");
        check(codeOf(anthropic.begin()) == "agent_session.invalid_provider_kind" && anthropic.sends() == 0, "G8: only local/openai_compatible");
        auto http = std::make_shared<ScriptedHttp>();
        OpenAICompatibleAgentSession noUrl("local", "", std::nullopt, http);
        check(codeOf(noUrl.beginSession(baseRequest(), {})) == "agent_session.request.empty_endpoint" && http->requests.empty(), "G8: an empty URL");
        Rig compat(std::nullopt, "openai_compatible");
        compat.http->reply(toolTurn(call("c1", "read_file", "{}")));
        check(compat.begin().success(), "G8: openai_compatible is served too");
    }
}

} // namespace

// ---- G9 (L4-h B1): the facts of a failed turn -----------------------------------------------------------------------------------------------
// takeFailedTurnFacts() tells the application what the adapter KNOWS about one failed turn: whether the request left the process (NotSent
// is proven only by a refusal before the send or by the loopback-only policy; everything from the send on is MaybeSent) and the usage of an
// otherwise complete answer that was refused. Facts are consume-once, every public call starts a new set, a success leaves none. Every expected
// number below is a literal of the scripted answer.
using providers::FailedTurnFacts;
using providers::TurnDispatch;

std::string usageBody(std::uint64_t prompt, std::uint64_t completion)
{
    return "{\"prompt_tokens\":" + std::to_string(prompt) + ",\"completion_tokens\":" + std::to_string(completion) + "}";
}

void g9FailedTurnFactsTests()
{
    {   // refusals BEFORE the send: NotSent, no usage, once
        Rig rig;
        auto bad = baseRequest();
        bad.modelId.clear();
        check(!rig.begin(bad).success() && rig.sends() == 0, "G9: an invalid request is refused with 0 sends");
        const auto facts = rig.session->takeFailedTurnFacts();
        check(facts.dispatch == TurnDispatch::NotSent && !facts.reportedUsage.has_value(), "G9: a pre-send refusal is NotSent without usage");
        const auto again = rig.session->takeFailedTurnFacts();
        check(again.dispatch == TurnDispatch::Unspecified && !again.reportedUsage.has_value(), "G9: the facts are consume-once");

        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.not_started", "G9: submit before begin is refused");
        check(rig.session->takeFailedTurnFacts().dispatch == TurnDispatch::NotSent, "G9: ...as NotSent");

        // an untaken set is replaced by the next call's own: a successful begin leaves nothing behind
        check(!rig.begin(bad).success(), "G9: refused again, facts untaken");
        rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})")));
        check(rig.begin().success() && rig.sends() == 1, "G9: a correct begin succeeds");
        check(rig.session->takeFailedTurnFacts().dispatch == TurnDispatch::Unspecified, "G9: a success starts a new set and leaves none");

        // a correlation refusal after the begin: NotSent, nothing sent, the session is still waiting and can be corrected
        check(codeOf(rig.submit({okResult("nope", "read_file")})) == "agent_session.unknown_tool_result" && rig.sends() == 1, "G9: an unknown result id is refused with no send");
        check(rig.session->takeFailedTurnFacts().dispatch == TurnDispatch::NotSent, "G9: a correlation refusal is NotSent");
    }
    {   // a stop BEFORE the send: a successful StopRequested that says NotSent
        Rig rig;
        std::stop_source stop;
        stop.request_stop();
        const auto turn = rig.begin(baseRequest(), stop.get_token());
        check(turn.success() && turn.value().finishReason == Finish::StopRequested && turn.value().dispatch == TurnDispatch::NotSent
                  && !turn.value().usageExplicitlyReported && rig.sends() == 0,
            "G9: a pre-send stop is StopRequested, NotSent, no explicit usage, 0 sends");
        check(rig.session->takeFailedTurnFacts().dispatch == TurnDispatch::Unspecified, "G9: a success leaves no failed-turn facts");
    }
    {   // the caller's own turn allowance: no request, NotSent
        Rig rig;
        auto request = baseRequest();
        request.maxTurns = 1;
        rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})")));
        check(rig.begin(request).success(), "G9: the first turn");
        const auto limited = rig.submit({okResult("c1", "read_file")});
        check(limited.success() && limited.value().finishReason == Finish::MaxTurns && limited.value().dispatch == TurnDispatch::NotSent && !limited.value().usageExplicitlyReported
                  && rig.sends() == 1,
            "G9: the local turn allowance is a MaxTurns answer, NotSent, and no second request");
    }
    {   // an exception from the transport: MaybeSent, no usage
        Rig rig;
        rig.http->script.push_back([](const http::HttpRequest&) -> http::HttpResponse { throw std::runtime_error("transport exploded"); });
        check(codeOf(rig.begin()) == "provider.request_failed", "G9: a transport exception keeps its code");
        const auto facts = rig.session->takeFailedTurnFacts();
        check(facts.dispatch == TurnDispatch::MaybeSent && !facts.reportedUsage.has_value(), "G9: ...and is MaybeSent without usage");
    }
    {   // the loopback-only policy refused the connection: provably nothing was sent
        Rig rig;
        rig.http->replyTransport(http::TransportFailure::RefusedByPolicy);
        check(codeOf(rig.begin()) == "provider.address_policy_refused", "G9: the policy refusal keeps its code");
        check(rig.session->takeFailedTurnFacts().dispatch == TurnDispatch::NotSent, "G9: ...and is NotSent");
    }
    {   // the same refusal while a stop is also pending: the successful StopRequested still says NotSent
        Rig rig;
        std::stop_source stop;
        rig.http->script.push_back([&stop](const http::HttpRequest&) {
            stop.request_stop();
            http::HttpResponse response;
            response.errorMessage = "refused";
            response.transportFailure = http::TransportFailure::RefusedByPolicy;
            return response;
        });
        const auto turn = rig.begin(baseRequest(), stop.get_token());
        check(turn.success() && turn.value().finishReason == Finish::StopRequested && turn.value().dispatch == TurnDispatch::NotSent && !turn.value().usageExplicitlyReported,
            "G9: a policy refusal with a pending stop is StopRequested and NotSent");
    }
    for (const auto cause : {http::TransportFailure::TimedOut, http::TransportFailure::Cancelled, http::TransportFailure::Other,
             http::TransportFailure::ResponseTooLarge, http::TransportFailure::BodyIncomplete}) {
        Rig rig;
        rig.http->replyTransport(cause);
        check(!rig.begin().success(), "G9: a transport error fails the turn");
        const auto facts = rig.session->takeFailedTurnFacts();
        check(facts.dispatch == TurnDispatch::MaybeSent && !facts.reportedUsage.has_value(), "G9: every other transport error is MaybeSent without usage");
    }
    {   // an in-flight stop: the answer never arrived, so its usage is unknown - a successful StopRequested that says MaybeSent
        Rig rig;
        std::stop_source stop;
        rig.http->script.push_back([&stop](const http::HttpRequest&) {
            stop.request_stop();
            http::HttpResponse response;
            response.errorMessage = "aborted";
            response.transportFailure = http::TransportFailure::Cancelled;
            return response;
        });
        const auto turn = rig.begin(baseRequest(), stop.get_token());
        check(turn.success() && turn.value().finishReason == Finish::StopRequested && turn.value().dispatch == TurnDispatch::MaybeSent && !turn.value().usageExplicitlyReported
                  && turn.value().usage.inputTokens == 0 && turn.value().usage.outputTokens == 0,
            "G9: an in-flight stop is StopRequested, MaybeSent, no explicit usage (the usage is unknown, not zero)");
    }
    {   // a status and bodies that carry no trustworthy usage: MaybeSent, never a number
        {
            Rig rig;
            rig.http->reply(R"({"error":"nope","usage":{"prompt_tokens":999,"completion_tokens":999}})", 500);
            check(codeOf(rig.begin()) == "provider.request_failed", "G9: a 500 keeps its code");
            const auto facts = rig.session->takeFailedTurnFacts();
            check(facts.dispatch == TurnDispatch::MaybeSent && !facts.reportedUsage.has_value(), "G9: a 500 is MaybeSent and the numbers of its body are never trusted");
        }
        {
            Rig rig;
            rig.http->reply("not json at all");
            check(!rig.begin().success(), "G9: a malformed body fails");
            const auto facts = rig.session->takeFailedTurnFacts();
            check(facts.dispatch == TurnDispatch::MaybeSent && !facts.reportedUsage.has_value(), "G9: ...MaybeSent without usage");
        }
        {
            Rig rig;
            rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})"), ""));
            check(codeOf(rig.begin()) == "provider.usage_unavailable", "G9: an answer without usage keeps its code");
            const auto facts = rig.session->takeFailedTurnFacts();
            check(facts.dispatch == TurnDispatch::MaybeSent && !facts.reportedUsage.has_value(), "G9: ...MaybeSent without usage (a missing number is not a zero)");
        }
    }
    {   // a tool-policy violation of an otherwise complete answer: the usage was reported, so it is kept; nothing else of the answer is
        Rig rig;
        rig.http->reply(textTurn("an answer in prose", usageBody(37, 11)));
        const auto turn = rig.begin();
        check(codeOf(turn) == "agent_session.tool_policy_violation" && rig.sends() == 1, "G9: prose instead of a required tool call is a policy violation, one send, no retry");
        const auto facts = rig.session->takeFailedTurnFacts();
        check(facts.dispatch == TurnDispatch::MaybeSent && facts.reportedUsage.has_value() && facts.reportedUsage->inputTokens == 37 && facts.reportedUsage->outputTokens == 11,
            "G9: the refused answer's reported usage 37/11 is kept");
        check(rig.session->takeFailedTurnFacts().dispatch == TurnDispatch::Unspecified, "G9: consume-once");
    }
    {   // an explicit 0/0 is a KNOWN zero
        Rig rig;
        rig.http->reply(textTurn("prose", usageBody(0, 0)));
        check(codeOf(rig.begin()) == "agent_session.tool_policy_violation", "G9: the violation with an explicit zero usage");
        const auto facts = rig.session->takeFailedTurnFacts();
        check(facts.dispatch == TurnDispatch::MaybeSent && facts.reportedUsage.has_value() && facts.reportedUsage->inputTokens == 0 && facts.reportedUsage->outputTokens == 0,
            "G9: an explicit 0/0 is reported as a present, zero usage (not as an absent one)");
    }
    {   // a refusal AFTER the decode (the per-turn call limit): the strictly read usage is kept, no call and no text is released
        Rig rig;
        std::string calls;
        for (int i = 1; i <= 5; ++i) calls += (i > 1 ? "," : "") + call("c" + std::to_string(i), "read_file", R"({"path":"a"})");
        rig.http->reply(toolTurn(calls, usageBody(61, 23)));
        const auto turn = rig.begin();
        check(!turn.success() && rig.sends() == 1, "G9: five calls over a per-turn limit of four are refused after one send");
        const auto facts = rig.session->takeFailedTurnFacts();
        check(facts.dispatch == TurnDispatch::MaybeSent && facts.reportedUsage.has_value() && facts.reportedUsage->inputTokens == 61 && facts.reportedUsage->outputTokens == 23,
            "G9: the usage 61/23 of the refused complete answer is kept");
    }
    {   // a late stop over a complete valid answer keeps the usage and says so; an ordinary valid answer says so too
        Rig rig;
        std::stop_source stop;
        rig.http->script.push_back([&stop](const http::HttpRequest&) {
            stop.request_stop();
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = toolTurn(call("c1", "read_file", R"({"path":"a"})"), usageBody(77, 9));
            return response;
        });
        const auto late = rig.begin(baseRequest(), stop.get_token());
        check(late.success() && late.value().finishReason == Finish::StopRequested && late.value().dispatch == TurnDispatch::MaybeSent && late.value().usageExplicitlyReported
                  && late.value().usage.inputTokens == 77 && late.value().usage.outputTokens == 9,
            "G9: a late stop keeps the reported usage 77/9 and marks it as reported");
        Rig plain;
        plain.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})"), usageBody(10, 5)));
        const auto ok = plain.begin();
        check(ok.success() && ok.value().dispatch == TurnDispatch::MaybeSent && ok.value().usageExplicitlyReported && ok.value().usage.inputTokens == 10,
            "G9: an ordinary valid answer is MaybeSent with explicitly reported usage");
        Rig zero;
        zero.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})"), usageBody(0, 0)));
        const auto zeroTurn = zero.begin();
        check(zeroTurn.success() && zeroTurn.value().usageExplicitlyReported && zeroTurn.value().usage.inputTokens == 0 && zeroTurn.value().usage.outputTokens == 0,
            "G9: a valid answer with an explicit 0/0 is 'reported', not 'absent'");
    }
    {   // a truncated (length) answer reports its usage too
        Rig rig;
        rig.http->reply(textTurn("cut", usageBody(5, 7), "length"));
        const auto turn = rig.begin();
        check(turn.success() && turn.value().finishReason == Finish::MaxOutputTokens && turn.value().usageExplicitlyReported && turn.value().usage.outputTokens == 7,
            "G9: a length answer carries its reported usage as reported");
    }
    {   // a refusal on a LATER turn: the facts belong to that call only
        Rig rig;
        rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})")));
        check(rig.begin().success(), "G9: the first turn");
        check(rig.session->takeFailedTurnFacts().dispatch == TurnDispatch::Unspecified, "G9: nothing left from the successful first turn");
        rig.http->reply(textTurn("prose", usageBody(21, 4)));
        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.tool_policy_violation", "G9: the second turn violates the policy");
        const auto facts = rig.session->takeFailedTurnFacts();
        check(facts.dispatch == TurnDispatch::MaybeSent && facts.reportedUsage.has_value() && facts.reportedUsage->inputTokens == 21 && facts.reportedUsage->outputTokens == 4,
            "G9: the second turn's own 21/4, not the first turn's numbers");
    }
}

// ---- G10 (D3-1): the size of the ONE prepared request body, reported as numbers --------------------------------------------------------
// The fact is the exact byte length of the body that was handed to the transport (compared with the fake transport's own copy of THAT
// POST), never an estimate of the history and never a monotonic quantity: only fixed fixtures below compare two sizes.
using providers::RequestSizeFacts;

bool factMatches(const RequestSizeFacts& fact, const std::string& body, std::uint64_t turn)
{
    return fact.available && fact.bodyBytes == body.size() && fact.turnIndex == turn;
}

void g10RequestSizeFactsTests()
{
    {   // begin and a second turn: each fact is the byte length of its own POST (UTF-8, quotes, newline, tool arguments and results)
        Rig rig;
        auto request = baseRequest();
        request.userContent = "USER " + kCyr + " \"quoted\" line1\nline2";
        rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a.txt"})")));
        check(rig.begin(request).success() && rig.sends() == 1, "G10: the first turn succeeds with one send");
        const auto first = rig.session->takeRequestSizeFacts();
        check(rig.sends() == 1 && factMatches(first, rig.http->requests[0].body, 0), "G10: the fact of the first turn is the size of POST #1 (turn 0)");
        const auto again = rig.session->takeRequestSizeFacts();
        check(!again.available && again.bodyBytes == 0 && again.turnIndex == 0, "G10: the fact is consume-once");

        rig.http->reply(toolTurn(call("c2", "list_dir", R"({"path":"b"})")));
        const std::string content = "{\"text\":\"" + kBs + "\"" + kCyr + kBs + "\" and " + kBs + "n new line\"}";
        check(rig.submit({okResult("c1", "read_file", content)}).success() && rig.sends() == 2, "G10: the second turn succeeds with one more send");
        const auto second = rig.session->takeRequestSizeFacts();
        check(factMatches(second, rig.http->requests[1].body, 1), "G10: the fact of the second turn is the size of POST #2 (turn 1)");
        check(second.bodyBytes > first.bodyBytes, "G10: in THIS fixed fixture the second POST (history plus a result) is larger than the first");

        // a changed tool set may shrink the POST even though the history grew: the fact follows the body, not the history
        rig.http->reply(toolTurn(call("c3", "submit_result", R"({"summary":"s"})")));
        NextTurnToolPolicy policy;
        policy.allowedToolNames = {"submit_result"};
        const auto third = rig.submit({okResult("c2", "list_dir")}, {}, policy);
        check(third.success() && rig.sends() == 3, "G10: the third turn with a one-tool policy is one more send");
        const auto thirdFact = rig.session->takeRequestSizeFacts();
        check(factMatches(thirdFact, rig.http->requests[2].body, 2), "G10: the fact of the third turn is the size of POST #3 (turn 2)");
        check(!rig.session->takeRequestSizeFacts().available, "G10: and again consume-once");
    }
    {   // refusals BEFORE a body exists leave no fact, and an untaken older fact never survives the next call
        Rig rig;
        auto bad = baseRequest();
        bad.modelId.clear();
        check(!rig.begin(bad).success() && rig.sends() == 0, "G10: an invalid request is refused with 0 sends");
        check(!rig.session->takeRequestSizeFacts().available, "G10: ...and leaves no size fact");
        check(codeOf(rig.submit({okResult("c1", "read_file")})) == "agent_session.not_started", "G10: submit before begin is refused");
        check(!rig.session->takeRequestSizeFacts().available, "G10: ...no size fact");

        rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})")));
        check(rig.begin().success(), "G10: a correct begin");
        // the fact of the first turn is NOT taken; a refused correlation must replace it with 'none'
        check(codeOf(rig.submit({okResult("nope", "read_file")})) == "agent_session.unknown_tool_result" && rig.sends() == 1, "G10: an unknown result id is refused with no send");
        check(!rig.session->takeRequestSizeFacts().available, "G10: a refusal before the body drops the stale fact of the earlier turn");
        // a correct submit after the refusal still works and has its own fact
        rig.http->reply(toolTurn(call("c2", "read_file", R"({"path":"b"})")));
        check(rig.submit({okResult("c1", "read_file")}).success() && rig.sends() == 2, "G10: the corrected submit is one more send");
        check(factMatches(rig.session->takeRequestSizeFacts(), rig.http->requests[1].body, 1), "G10: ...with the size of its own POST");
    }
    {   // the pre-send stop: no body was handed to the transport, so no fact
        Rig rig;
        std::stop_source stop;
        stop.request_stop();
        const auto turn = rig.begin(baseRequest(), stop.get_token());
        check(turn.success() && turn.value().finishReason == Finish::StopRequested && rig.sends() == 0, "G10: a pre-send stop sends nothing");
        check(!rig.session->takeRequestSizeFacts().available, "G10: ...and leaves no size fact");
    }
    {   // the caller's own turn allowance: no request is made for it, so no fact (and the earlier one was replaced)
        Rig rig;
        auto request = baseRequest();
        request.maxTurns = 1;
        rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})")));
        check(rig.begin(request).success(), "G10: the single allowed turn");
        const auto limited = rig.submit({okResult("c1", "read_file")});
        check(limited.success() && limited.value().finishReason == Finish::MaxTurns && rig.sends() == 1, "G10: the allowance answer makes no request");
        check(!rig.session->takeRequestSizeFacts().available, "G10: ...and has no size fact");
    }
    {   // a late stop over a complete answer: the body was prepared and handed over, so the fact exists
        Rig rig;
        std::stop_source stop;
        rig.http->script.push_back([&stop](const http::HttpRequest&) {
            stop.request_stop();
            http::HttpResponse response;
            response.statusCode = 200;
            response.body = toolTurn(call("c1", "read_file", R"({"path":"a"})"));
            return response;
        });
        const auto late = rig.begin(baseRequest(), stop.get_token());
        check(late.success() && late.value().finishReason == Finish::StopRequested && rig.sends() == 1, "G10: a late stop is StopRequested after one send");
        check(factMatches(rig.session->takeRequestSizeFacts(), rig.http->requests[0].body, 0), "G10: ...and the size fact of the POST exists");
    }
    {   // failures AFTER the body was prepared keep the fact; none of them adds a send or touches the request
        struct Scenario {
            const char* name;
            std::function<void(Rig&)> script;
        };
        const std::vector<Scenario> scenarios = {
            {"a 500", [](Rig& rig) { rig.http->reply(R"({"error":"nope"})", 500); }},
            {"a malformed body", [](Rig& rig) { rig.http->reply("not json at all"); }},
            {"an answer without usage", [](Rig& rig) { rig.http->reply(toolTurn(call("c1", "read_file", R"({"path":"a"})"), "")); }},
            {"a policy violation", [](Rig& rig) { rig.http->reply(textTurn("prose", usageBody(3, 4))); }},
            {"a timeout", [](Rig& rig) { rig.http->replyTransport(http::TransportFailure::TimedOut); }},
            {"a policy refusal of the connection", [](Rig& rig) { rig.http->replyTransport(http::TransportFailure::RefusedByPolicy); }},
            {"a transport exception", [](Rig& rig) {
                 rig.http->script.push_back([](const http::HttpRequest&) -> http::HttpResponse { throw std::runtime_error("transport exploded"); });
             }},
            {"a queue refusal that proves nothing was dispatched", [](Rig& rig) {
                 rig.http->script.push_back([](const http::HttpRequest&) {
                     http::HttpResponse response;
                     response.errorMessage = "queue declined";
                     response.transportFailure = http::TransportFailure::Cancelled;
                     response.neverAttempted = true;
                     return response;
                 });
             }},
        };
        for (const auto& scenario : scenarios) {
            Rig rig;
            scenario.script(rig);
            const auto turn = rig.begin();
            const std::string what = scenario.name;
            check(!turn.success() && rig.sends() == 1, "G10: " + what + " fails with exactly one send");
            const auto fact = rig.session->takeRequestSizeFacts();
            check(rig.sends() == 1 && factMatches(fact, rig.http->requests[0].body, 0), "G10: " + what + " keeps the size fact of the prepared body");
            check(!rig.session->takeRequestSizeFacts().available, "G10: " + what + ": consume-once");
        }
    }
    {   // the two getters are independent: either order, each exactly once
        for (const bool sizeFirst : {true, false}) {
            Rig rig;
            rig.http->reply(textTurn("prose", usageBody(37, 11)));
            check(codeOf(rig.begin()) == "agent_session.tool_policy_violation" && rig.sends() == 1, "G10: a refused complete answer");
            RequestSizeFacts size;
            providers::FailedTurnFacts failed;
            if (sizeFirst) {
                size = rig.session->takeRequestSizeFacts();
                failed = rig.session->takeFailedTurnFacts();
            } else {
                failed = rig.session->takeFailedTurnFacts();
                size = rig.session->takeRequestSizeFacts();
            }
            check(factMatches(size, rig.http->requests[0].body, 0), "G10: the size fact survives the other getter");
            check(failed.dispatch == TurnDispatch::MaybeSent && failed.reportedUsage.has_value() && failed.reportedUsage->inputTokens == 37 && failed.reportedUsage->outputTokens == 11,
                "G10: the failed-turn facts survive the size getter");
            check(!rig.session->takeRequestSizeFacts().available && rig.session->takeFailedTurnFacts().dispatch == TurnDispatch::Unspecified, "G10: both are now empty");
        }
    }
    {   // the request itself is the same literal body as before (nothing new is sent, no header, no extra field)
        Rig rig;
        auto request = baseRequest();
        request.tools = {tool("read_file", "Read a file")};
        rig.http->reply(toolTurn(call("call_1", "read_file", R"({"path":"a.txt"})")));
        check(rig.begin(request).success() && rig.sends() == 1, "G10: one send");
        const auto& sent = rig.http->requests[0];
        check(sent.body == R"({"max_tokens":512,"messages":[{"content":"SYS","role":"system"},{"content":"USER-TASK","role":"user"}],"model":"local-model","stream":false,"temperature":0.2,"tool_choice":"required","tools":[{"function":{"description":"Read a file","name":"read_file","parameters":{"properties":{"path":{"type":"string"}},"required":["path"],"type":"object"}},"type":"function"}]})",
            "G10: the literal request body is unchanged by the size fact, got " + sent.body);
        check(sent.headers.size() == 1, "G10: no new header");
        const auto fact = rig.session->takeRequestSizeFacts();
        check(factMatches(fact, sent.body, 0) && fact.bodyBytes == 364, "G10: the fact of the literal body is its exact length, got " + std::to_string(fact.bodyBytes));
    }
}

int main()
{
    try {
        g1RequestAndResponseTests();
        g2ChainTests();
        g3CorrelationTests();
        g4PolicyTests();
        g5ResponseTests();
        g6StateAndLimitTests();
        g7CancellationTests();
        g8IndependenceTests();
        g9FailedTurnFactsTests();
        g10RequestSizeFactsTests();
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
