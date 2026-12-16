// L3-a: the REAL ChatService, the product RealProviderClientFactory and the product HttpClient against this test's OWN loopback
// listener (127.0.0.1, OS-chosen port) over an isolated temporary SQLite database. No fake IProviderClientFactory anywhere on
// this path. No Ollama, no port 11434/11435, no owner profile, no OS credential store (the fake store below only counts calls).
//
// Windows only (Winsock fixture); the CMake target exists on Windows only, never as an empty pass.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped, 5 the fixture could not start.

#ifdef _WIN32

#include "LocalChatLoopbackServer.hpp"   // first: it pulls in winsock2.h before any windows.h

#include "ai/application/agents/ModelExecutionService.hpp"
#include "ai/application/conversations/ChatService.hpp"
#include "ai/backend/RealProviderClientFactory.hpp"
#include "ai/infrastructure/SqliteRepositories.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace ai::application;
using namespace ai::infrastructure;
using namespace ai::testing;
namespace common = ai::common;
using namespace std::chrono_literals;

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

std::string httpReply(const std::string& body, int status = 200)
{
    return "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size())
           + "\r\nConnection: close\r\n\r\n" + body;
}

std::string completion(const std::string& content, const std::string& usage)
{
    return R"json({"id":"chatcmpl-1","object":"chat.completion","model":"server-echo","choices":[{"index":0,"message":{"role":"assistant","content":")json"
           + content + R"json("},"finish_reason":"stop"}])json" + (usage.empty() ? std::string {} : ",\"usage\":" + usage) + "}";
}

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

bool headHas(std::string head, std::string name)
{
    for (char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return head.find("\r\n" + name + ":") != std::string::npos;
}

// Counts calls; the secret is only ever returned for the reference it was told about.
class CountingCredentialStore final : public ICredentialStore {
public:
    std::optional<std::string> secret;
    std::string expectedReference;
    mutable int loads {0};
    mutable std::vector<std::string> references;

    common::Result<void> store(const std::string&, const std::string&) override { return common::Result<void>::ok(); }
    common::Result<std::optional<std::string>> load(const std::string& reference) const override
    {
        ++loads;
        references.push_back(reference);
        if (reference == expectedReference) return common::Result<std::optional<std::string>>::ok(secret);
        return common::Result<std::optional<std::string>>::ok(std::nullopt);
    }
    common::Result<void> remove(const std::string&) override { return common::Result<void>::ok(); }
};

struct Workspace {
    fs::path root {fs::temp_directory_path() / ("aio-l3a-chat-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))};
    Workspace() { fs::create_directories(root); }
    ~Workspace()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
};

// One isolated chat stack: its own temporary database, the product factory and the real ChatService.
struct Stack {
    Workspace workspace;   // first: removed after everything that holds the database file is gone
    common::Result<std::shared_ptr<SqliteDatabase>> opened;
    SqliteProjectRepository projects;
    SqliteWorkspaceStateRepository workspaceState;
    SqliteProviderRepository providers;
    SqliteModelRepository models;
    SqliteChatRepository chats;
    SqliteModelExecutionRepository executionRepository;
    ModelExecutionService executions;
    CountingCredentialStore credentials;
    ai::backend::RealProviderClientFactory factory;
    ChatService service;
    Provider provider;
    Model model;

    Stack()
        : opened(SqliteDatabase::open(workspace.root / "orchestrator.sqlite3"))
        , projects(opened.value())
        , workspaceState(opened.value())
        , providers(opened.value())
        , models(opened.value())
        , chats(opened.value())
        , executionRepository(opened.value())
        , executions(executionRepository)
        , factory(credentials, providers)
        , service(chats, projects, workspaceState, providers, models, factory, &executions)
    {
    }

    // A provider of `kind` at `baseUrl` (an optional credential reference) and one model: context 8192, output 512, NO prices.
    bool seed(const std::string& kind, const std::string& baseUrl, std::optional<std::string> credentialReference)
    {
        const auto now = std::chrono::system_clock::now();
        provider = Provider {"provider-l3a", "Local", kind, baseUrl, true, std::move(credentialReference), now, now};
        model = Model {};
        model.id = "model-l3a";
        model.providerId = provider.id;
        model.apiModelId = "local-test-model";
        model.displayName = "Local test model";
        model.contextWindowTokens = 8192;
        model.maxOutputTokens = 512;
        model.createdAt = now;
        model.updatedAt = now;
        return opened.success() && providers.insert(provider).success() && models.insert(model).success();
    }
};

struct Turn {
    ChatMessage assistant;
    bool ok {false};
};

Turn askOnce(Stack& stack, const ConversationId& conversation, const std::string& text)
{
    Turn turn;
    const auto prepared = stack.service.prepareTurn(conversation, text);
    check(prepared.success(), "the turn could be prepared");
    if (!prepared.success()) return turn;
    const auto generated = stack.service.generate(prepared.value().assistantMessage.id, std::stop_token {});
    check(generated.success(), "generate() returned a stored message");
    if (!generated.success()) return turn;
    turn.assistant = generated.value();
    turn.ok = true;
    return turn;
}

// ---- 1. two real turns, no key ----------------------------------------------------------------------------------------------
int twoTurnsWithoutAKey()
{
    LocalChatLoopbackServer server({
        {httpReply(completion("Answer one", R"json({"prompt_tokens":20,"completion_tokens":5,"total_tokens":25})json")), false},
        {httpReply(completion("Answer two", R"json({"prompt_tokens":40,"completion_tokens":6,"total_tokens":46})json")), false},
    });
    if (!server.ready()) {
        std::cerr << "the fixture could not start: " << server.failureText() << '\n';
        return 5;
    }
    Stack stack;
    check(stack.seed("local", server.base("/prefix/v1"), std::nullopt), "the local provider and the unpriced model were stored");
    const auto conversation = stack.service.createConversation({std::nullopt, stack.provider.id, stack.model.id, "Local chat"});
    check(conversation.success(), "the conversation was created");
    if (!conversation.success()) return 1;

    const Turn first = askOnce(stack, conversation.value().id, "First question");
    const Turn second = askOnce(stack, conversation.value().id, "Second question");

    // Wait for the stand's own view of the last exchange, then audit only after the join.
    check(server.waitForRequests(2, 5s), "the stand received both POSTs");
    server.finish();
    check(server.listenerNonBlocking(), "the listener was non-blocking before the worker started");
    check(server.faults().total() == 0 && !server.workerFailed(), "the fixture recorded no fault: " + server.failureText());
    check(server.accepts() == 2 && server.requests() == 2 && server.repliesSent() == 2, "exactly two connections, two requests, two replies");

    const auto seen = server.captured();
    check(seen.size() == 2, "two captured requests");
    if (seen.size() == 2) {
        for (const auto& request : seen) {
            check(request.requestLine == "POST /prefix/v1/chat/completions HTTP/1.1", "the request line, got " + request.requestLine);
            check(!headHas(request.head, "Authorization"), "no Authorization header without a key");
            check(headHas(request.head, "Content-Type") && contains(request.head, "application/json"), "Content-Type application/json");
            check(contains(request.body, "\"model\":\"local-test-model\"") && contains(request.body, "\"stream\":false")
                      && contains(request.body, "\"max_tokens\":512") && contains(request.body, "\"temperature\":0.2"),
                "the wire fields of the request");
            check(!contains(request.body, "max_completion_tokens") && !contains(request.body, "\"tools\""), "no max_completion_tokens and no tools");
            check(contains(request.body, "\"role\":\"system\"") && contains(request.body, "\"role\":\"user\""), "a system and a user message");
        }
        check(contains(seen[0].body, "First question") && !contains(seen[0].body, "Second question"), "the first request carries only the first question");
        const std::string& body = seen[1].body;
        const auto a = body.find("First question");
        const auto b = body.find("Answer one");
        const auto c = body.find("Second question");
        check(a != std::string::npos && b != std::string::npos && c != std::string::npos && a < b && b < c,
            "the second request carries the earlier dialogue (question, answer) before the new question, in ChatService's own format");
    }
    check(stack.credentials.loads == 0, "without a credential reference the store is never read");

    check(first.ok && first.assistant.role == ChatRole::Assistant && first.assistant.status == ChatMessageStatus::Sent
              && first.assistant.content == "Answer one" && first.assistant.inputTokens == 20 && first.assistant.outputTokens == 5,
        "the first answer, stored with the provider's complete usage");
    check(second.ok && second.assistant.role == ChatRole::Assistant && second.assistant.status == ChatMessageStatus::Sent
              && second.assistant.content == "Answer two" && second.assistant.inputTokens == 40 && second.assistant.outputTokens == 6,
        "the second answer, stored with the provider's complete usage");

    const auto messages = stack.service.listMessages(conversation.value().id);
    check(messages.success() && messages.value().size() == 4 && messages.value()[1].content == "Answer one" && messages.value()[3].content == "Answer two",
        "the dialogue is stored in order: question, answer, question, answer");

    const auto rows = stack.executions.listExecutions(ModelExecutionSource::Chat, conversation.value().id);
    check(rows.success() && rows.value().size() == 2, "two execution rows");
    if (rows.success() && rows.value().size() == 2) {
        for (const auto& row : rows.value()) {
            check(row.status == ModelExecutionStatus::Completed && row.errorCode.empty(), "the execution completed");
            check(!row.costPriceKnown && row.costMicros == 0, "positive tokens with zero rates: the price is UNKNOWN, not free");
        }
        check(rows.value()[0].inputTokens == 20 && rows.value()[0].outputTokens == 5 && rows.value()[1].inputTokens == 40 && rows.value()[1].outputTokens == 6,
            "the executions carry the same counters");
    }
    return 0;
}

// ---- 2. the key is sent exactly, from exactly the stored reference -----------------------------------------------------------
int keyedTurn()
{
    LocalChatLoopbackServer server({{httpReply(completion("Keyed", R"json({"prompt_tokens":3,"completion_tokens":2})json")), false}});
    if (!server.ready()) return 5;
    Stack stack;
    stack.credentials.expectedReference = "ref-l3a";
    stack.credentials.secret = "bearer-SECRET-123";
    check(stack.seed("openai_compatible", server.base("/v1"), std::string("ref-l3a")), "the keyed provider was stored");
    const auto conversation = stack.service.createConversation({std::nullopt, stack.provider.id, stack.model.id, "Keyed chat"});
    check(conversation.success(), "the conversation was created");
    if (!conversation.success()) return 1;
    const Turn turn = askOnce(stack, conversation.value().id, "Hello");
    check(server.waitForRequests(1, 5s), "the stand received the POST");
    server.finish();
    check(server.faults().total() == 0, "the fixture recorded no fault: " + server.failureText());
    const auto seen = server.captured();
    check(seen.size() == 1 && seen[0].requestLine == "POST /v1/chat/completions HTTP/1.1", "POST /v1/chat/completions");
    if (seen.size() == 1) {
        check(contains(seen[0].head, "\r\nAuthorization: Bearer bearer-SECRET-123\r\n"), "the exact Authorization header");
        check(!contains(seen[0].body, "bearer-SECRET-123"), "the key is not in the body");
    }
    check(stack.credentials.loads == 1 && stack.credentials.references.size() == 1 && stack.credentials.references[0] == "ref-l3a",
        "the store was read once, for exactly the stored reference");
    check(turn.ok && turn.assistant.content == "Keyed" && turn.assistant.status == ChatMessageStatus::Sent, "the answer");
    check(!contains(turn.assistant.content, "bearer-SECRET-123"), "no secret in the stored answer");
    return 0;
}

// ---- 3. a held reply is cancelled by the product ----------------------------------------------------------------------------
int cancelledWhileHeld()
{
    LocalChatLoopbackServer server({{httpReply(completion("NEVER-PUBLISHED", R"json({"prompt_tokens":9,"completion_tokens":9})json")), true}});
    if (!server.ready()) return 5;
    Stack stack;
    check(stack.seed("local", server.base("/v1"), std::nullopt), "the provider was stored");
    const auto conversation = stack.service.createConversation({std::nullopt, stack.provider.id, stack.model.id, "Cancelled chat"});
    check(conversation.success(), "the conversation was created");
    if (!conversation.success()) return 1;
    const auto prepared = stack.service.prepareTurn(conversation.value().id, "Please wait");
    check(prepared.success(), "the turn could be prepared");
    if (!prepared.success()) return 1;

    std::stop_source stop;
    std::atomic<bool> done {false};
    std::optional<common::Result<ChatMessage>> outcome;
    std::thread worker([&] {
        outcome = stack.service.generate(prepared.value().assistantMessage.id, stop.get_token());
        done = true;
    });

    // The barrier: the stand has the COMPLETE POST (head and body), so the product is now waiting for the held answer.
    const bool received = server.waitForRequests(1, 10s);
    check(received, "the stand actually received the POST before the cancellation");
    stop.request_stop();
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!done.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(10ms);
    const bool finishedByItself = done.load();
    check(finishedByItself, "the product returned after the stop (the stand's hold is not what ended it)");
    if (!finishedByItself) server.release();   // unblock a stuck product so the join below cannot hang
    worker.join();

    // The stand's own evidence that the PRODUCT dropped the connection (not a stand timeout) comes before the join of the server.
    const auto gone = std::chrono::steady_clock::now() + 10s;
    while (server.clientGone() < 1 && std::chrono::steady_clock::now() < gone) std::this_thread::sleep_for(10ms);
    server.finish();
    check(server.clientGone() == 1, "the stand saw the client close the held connection");
    check(server.faults().total() == 0, "no fixture fault (in particular no hold deadline): " + server.failureText());
    check(server.requests() == 1 && server.repliesSent() == 0, "one request, and the held answer was never sent");

    check(outcome.has_value() && outcome->success() && outcome->value().status == ChatMessageStatus::Stopped
              && outcome->value().content == "Generation stopped." && outcome->value().inputTokens == 0 && outcome->value().outputTokens == 0,
        "the stored message is a plain Stopped row; the held answer was not published");
    const auto rows = stack.executions.listExecutions(ModelExecutionSource::Chat, conversation.value().id);
    check(rows.success() && rows.value().size() == 1 && rows.value()[0].status == ModelExecutionStatus::Cancelled
              && rows.value()[0].errorCode == "provider.cancelled",
        "the execution is Cancelled with provider.cancelled");
    return 0;
}

// ---- 4. an answer without usage is refused and not published ----------------------------------------------------------------
int answerWithoutUsage()
{
    LocalChatLoopbackServer server({{httpReply(completion("SERVER-ANSWER-TEXT", "")), false}});
    if (!server.ready()) return 5;
    Stack stack;
    check(stack.seed("local", server.base("/v1"), std::nullopt), "the provider was stored");
    const auto conversation = stack.service.createConversation({std::nullopt, stack.provider.id, stack.model.id, "No usage"});
    check(conversation.success(), "the conversation was created");
    if (!conversation.success()) return 1;
    const Turn turn = askOnce(stack, conversation.value().id, "Hello");
    check(server.waitForRequests(1, 5s), "the stand received the POST");
    server.finish();
    check(server.faults().total() == 0 && server.requests() == 1, "one request, no fixture fault: " + server.failureText());
    check(turn.ok && turn.assistant.role == ChatRole::Error && turn.assistant.status == ChatMessageStatus::Failed
              && !contains(turn.assistant.content, "SERVER-ANSWER-TEXT") && contains(turn.assistant.content, "token usage")
              && turn.assistant.inputTokens == 0 && turn.assistant.outputTokens == 0 && turn.assistant.costMicros == 0,
        "the stored row is an Error with the fixed sentence; the content was not published and no zero was invented");
    const auto rows = stack.executions.listExecutions(ModelExecutionSource::Chat, conversation.value().id);
    check(rows.success() && rows.value().size() == 1 && rows.value()[0].status == ModelExecutionStatus::Failed
              && rows.value()[0].errorCode == "provider.usage_unavailable",
        "the execution is Failed with provider.usage_unavailable");
    return 0;
}

// ---- 5. a non-loopback address never produces a client ----------------------------------------------------------------------
int refusedAddress()
{
    Stack stack;
    // Stored straight into the repository, as an old or edited record could be; the catalog policy is not what protects here.
    check(stack.seed("local", "http://example.invalid/v1", std::nullopt), "the provider was stored");
    const auto conversation = stack.service.createConversation({std::nullopt, stack.provider.id, stack.model.id, "Refused"});
    check(conversation.success(), "the conversation was created");
    if (!conversation.success()) return 1;
    const Turn turn = askOnce(stack, conversation.value().id, "Hello");
    check(turn.ok && turn.assistant.role == ChatRole::Error && turn.assistant.status == ChatMessageStatus::Failed, "an Error row");
    const auto rows = stack.executions.listExecutions(ModelExecutionSource::Chat, conversation.value().id);
    check(rows.success() && rows.value().size() == 1 && rows.value()[0].errorCode == "provider.address_policy_refused",
        "the execution failed with provider.address_policy_refused (the factory refused before any client existed)");
    check(stack.credentials.loads == 0, "the credential store was not read");
    return 0;
}

int scenario()
{
    for (int (*run)() : {twoTurnsWithoutAKey, keyedTurn, cancelledWhileHeld, answerWithoutUsage, refusedAddress}) {
        const int code = run();
        if (code != 0 && code != 1) return code;   // 5: the fixture could not start
    }
    return failures == 0 ? 0 : 1;
}

} // namespace

int main()
{
    WinsockSession winsock;   // outlives every fixture
    if (!winsock.ok()) {
        std::cerr << "Winsock could not start" << std::endl;
        return 5;
    }
    try {
        const int code = scenario();
        std::cout << "checks=" << checks << " failures=" << failures << '\n';
        return code;
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    } catch (...) {
        std::cerr << "UNKNOWN EXCEPTION\n";
        return 3;
    }
}

#else

int main() { return 0; }

#endif
