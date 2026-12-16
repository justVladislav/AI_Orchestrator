// P2-1: the REAL BackendRuntime on its own temporary SQLite database. The real LocalRequestLimitService stores a limit; the runtime's real
// agentSessionFactory and its real ChatService (through the runtime's production client factory, two provider records that are ALIASES of
// one loopback port) then share ONE request queue, observed through the read-only snapshot of that queue, against this test's own Winsock
// loopback listener (127.0.0.1, an OS-chosen port, never 11434/11435, never an owner server or profile). The listener serves one connection
// at a time, so concurrency is judged by the snapshot (active/waiting) and by when the second request reaches the listener, never by the
// listener's view alone.
//
// Windows only (Winsock fixture); the CMake target exists on Windows only, never as an empty pass.
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped or a temporary-leaf fault, 5 the fixture could not start.

#ifdef _WIN32

#include "LocalChatLoopbackServer.hpp"   // first: it pulls in winsock2.h before any windows.h

#include "ai/application/providers/LocalRequestLimit.hpp"
#include "ai/application/providers/LocalRequestLimitService.hpp"
#include "ai/backend/BackendRuntime.hpp"
#include "ai/http/RequestSlotRegistry.hpp"
#include "ai/providers/IProviderAgentSession.hpp"

#include "PriceDeclarationTestSupport.hpp"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace ai::application;
using namespace ai::testing;
using ai::backend::BackendRuntime;
using ai::backend::BackendRuntimeConfig;
namespace common = ai::common;
namespace providers = ai::providers;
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

template <typename Predicate>
bool waitUntil(Predicate predicate, std::chrono::milliseconds limit = std::chrono::milliseconds(10000))
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

std::string httpReply(const std::string& body, int status = 200)
{
    return "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size())
           + "\r\nConnection: close\r\n\r\n" + body;
}

const std::string kToolTurn =
    R"json({"id":"x","model":"echo","choices":[{"index":0,"message":{"role":"assistant","content":null,"tool_calls":[{"id":"call-1","type":"function","function":{"name":"read_file","arguments":"{\"path\":\"a.txt\"}"}}]},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":10,"completion_tokens":5,"total_tokens":15}})json";
const std::string kChatTurn =
    R"json({"id":"chatcmpl-1","object":"chat.completion","model":"server-echo","choices":[{"index":0,"message":{"role":"assistant","content":"Chat answer"},"finish_reason":"stop"}],"usage":{"prompt_tokens":20,"completion_tokens":5,"total_tokens":25}})json";

// One temporary root captured EXCLUSIVELY by the shared test helper; a failed removal is a fault that fails the process.
struct Work {
    price_declaration_test::OwnedTempLeaf leaf {price_declaration_test::LeafOptions {"aio-p2-rt-", {}, {"state"}, nullptr, {}}};
    fs::path database {leaf.path() / "state" / "orchestrator.sqlite3"};
};

BackendRuntimeConfig configFor(const Work& work)
{
    BackendRuntimeConfig config;
    config.databasePath = work.database;
    config.enableAgentToolExecution = true;   // the real agent session factory (without the admission wrapper: no per-model permission here)
    return config;
}

template <typename T>
T must(const common::Result<T>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code);
    return result.value();
}

struct Seeded {
    std::string providerId;
    std::string modelId;
};

Seeded seedModel(BackendRuntime& runtime, const std::string& name, const std::string& kind, const std::string& baseUrl)
{
    Seeded seeded;
    seeded.providerId = must(runtime.providerCatalogService().createProvider({name, kind, baseUrl, true, std::nullopt}), "create the provider " + name);
    CreateModelRequest request;
    request.providerId = seeded.providerId;
    request.apiModelId = "local-test-model";
    request.displayName = "Same name";
    request.contextWindowTokens = 8192;
    request.maxOutputTokens = 512;
    seeded.modelId = must(runtime.providerCatalogService().createModel(request), "create the model of " + name);
    return seeded;
}

providers::ProviderAgentSessionRequest agentRequest(const Seeded& seeded)
{
    providers::ProviderAgentSessionRequest request;
    request.providerId = seeded.providerId;
    request.modelId = seeded.modelId;
    request.apiModelId = "local-test-model";
    request.systemPrompt = "SYS";
    request.userContent = "USER";
    AgentToolDefinition tool;
    tool.name = "read_file";
    tool.description = "Read a file";
    tool.inputSchemaJson = R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})";
    request.tools = {tool};
    request.turnTimeout = 30s;
    request.maxOutputTokens = 512;
    request.temperature = 0.2;
    request.maxTurns = 4;
    request.maxTotalToolCalls = 4;
    request.maxToolCallsPerTurn = 2;
    return request;
}

std::string keyFor(const LocalChatLoopbackServer& server) { return "loopback:" + std::to_string(server.port()); }

// ---- 1. the default, the restart and an unreadable store ---------------------------------------------------------------------------------------------
void defaultRestartAndFailClosed()
{
    Work work;
    const std::string key = "loopback:19001";
    {
        BackendRuntime runtime(configFor(work));
        check(runtime.storageAvailable(), "the runtime has its own storage");
        const auto fresh = runtime.localRequestSlotSnapshot(key);
        check(fresh.policyReady && !fresh.limit.has_value() && fresh.active == 0 && fresh.waiting == 0, "a new database: the queue is READY with NO limit (the behaviour before this feature)");
        check(runtime.localRequestLimitService().policyInSync() && !runtime.localRequestLimitService().lastError().has_value(), "the service is in sync");
        check(runtime.localRequestLimitService().setLimit(key, 3).success(), "the real service stores a limit");
        const auto set = runtime.localRequestSlotSnapshot(key);
        check(set.policyReady && set.limit == 3u, "the live queue holds it at once");
        check(!runtime.localRequestLimitService().setLimit(key, 0).success() && runtime.localRequestSlotSnapshot(key).limit == 3u, "an invalid command changed nothing");
    }
    {
        BackendRuntime runtime(configFor(work));   // a restart
        const auto again = runtime.localRequestSlotSnapshot(key);
        check(again.policyReady && again.limit == 3u, "the stored limit is read and published at startup");
        check(runtime.localRequestSlotSnapshot("loopback:19002").limit == std::nullopt, "another resource has no limit");
    }

    // a stored row that is not valid (a damaged file): the queue is NOT ready, and no local request starts - never "no limit"
    {
        sqlite3* raw = nullptr;
        const auto path = work.database.generic_u8string();
        check(sqlite3_open_v2(std::string(path.begin(), path.end()).c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "open the file raw");
        sqlite3_busy_timeout(raw, 5000);
        check(sqlite3_exec(raw, "PRAGMA ignore_check_constraints = ON; INSERT INTO local_request_limits VALUES ('loopback:0', 2, 0);", nullptr, nullptr, nullptr) == SQLITE_OK,
            "smuggle in an invalid row");
        sqlite3_close_v2(raw);
    }
    {
        BackendRuntime runtime(configFor(work));
        check(runtime.storageAvailable(), "the catalog itself works");
        check(!runtime.localRequestSlotSnapshot(key).policyReady, "an unreadable policy: the queue is not ready");
        check(!runtime.localRequestLimitService().policyInSync() && runtime.localRequestLimitService().lastError().has_value()
                  && runtime.localRequestLimitService().lastError()->code == kLocalLimitStoredInvalidCode,
            "the reason is a typed 'stored invalid' error");
        check(runtime.localRequestLimitService().setLimit(key, 2).error().has_value()
                  && runtime.localRequestLimitService().setLimit(key, 2).error()->code == kLocalLimitPolicyUnavailableCode,
            "no command is accepted while the policy is unavailable");
        const Seeded local = seedModel(runtime, "Local never reached", "local", "http://127.0.0.1:19003/v1");
        auto session = runtime.agentSessionFactory().createSession(local.providerId, "local");
        check(session.success(), "the real factory still creates the session object");
        if (session.success()) {
            const auto turn = session.value()->beginSession(agentRequest(local), {});
            check(!turn.success() && turn.error()->code == "provider.local_queue_unavailable", "its turn is refused with the queue's own code: nothing was sent");
        }
        // the owner repairs the file; an EXPLICIT reload restores the queue
        sqlite3* raw = nullptr;
        const auto path = work.database.generic_u8string();
        check(sqlite3_open_v2(std::string(path.begin(), path.end()).c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "open the file raw again");
        sqlite3_busy_timeout(raw, 5000);
        check(sqlite3_exec(raw, "PRAGMA ignore_check_constraints = ON; DELETE FROM local_request_limits WHERE resource_key = 'loopback:0';", nullptr, nullptr, nullptr) == SQLITE_OK,
            "remove the invalid row");
        sqlite3_close_v2(raw);
        check(runtime.localRequestLimitService().reload().success(), "an explicit reload succeeds");
        const auto repaired = runtime.localRequestSlotSnapshot(key);
        check(repaired.policyReady && repaired.limit == 3u, "the queue is ready again with the stored limit");
    }
}

// ---- 2. one queue for the real agent factory and the real ChatService ---------------------------------------------------------------------------------
int oneQueueForAgentAndChat()
{
    LocalChatLoopbackServer server({
        {httpReply(kToolTurn), true},     // the agent turn: held until the test releases it
        {httpReply(kChatTurn), false},
    });
    if (!server.ready()) {
        std::cerr << "the fixture could not start: " << server.failureText() << '\n';
        return 5;
    }
    Work work;
    BackendRuntime runtime(configFor(work));
    check(runtime.storageAvailable(), "the runtime has its own storage");
    // two provider RECORDS (two aliases of one server): another spelling of the same loopback address, another kind
    const Seeded agent = seedModel(runtime, "Alias A", "local", server.base("/v1"));
    const Seeded chat = seedModel(runtime, "Alias B", "openai_compatible", "http://localhost:" + std::to_string(server.port()));
    const std::string key = keyFor(server);
    check(runtime.localRequestLimitService().setLimit(key, 1).success(), "the real service sets the limit 1 for the port");
    check(runtime.localRequestSlotSnapshot(key).limit == 1u, "the queue holds it");

    auto session = runtime.agentSessionFactory().createSession(agent.providerId, "local");
    check(session.success(), "the real agent session factory creates the session");
    if (!session.success()) return 1;
    const auto conversation = runtime.chatService().createConversation({std::nullopt, chat.providerId, chat.modelId, "Chat on the alias"});
    check(conversation.success(), "the conversation exists");
    if (!conversation.success()) return 1;
    const auto prepared = runtime.chatService().prepareTurn(conversation.value().id, "Hello");
    check(prepared.success(), "the turn is prepared");
    if (!prepared.success()) return 1;

    std::stop_source stopAgent;
    std::stop_source stopChat;
    common::Result<providers::ProviderAgentTurnResponse> agentResult = common::Result<providers::ProviderAgentTurnResponse>::failure({"unset", "unset"});
    common::Result<ChatMessage> chatResult = common::Result<ChatMessage>::failure({"unset", "unset"});
    std::atomic<bool> agentDone {false};
    std::atomic<bool> chatDone {false};
    std::thread agentThread;
    std::thread chatThread;
    const auto cleanup = [&] {
        stopAgent.request_stop();
        stopChat.request_stop();
        server.release();
        server.release();
        if (agentThread.joinable()) agentThread.join();
        if (chatThread.joinable()) chatThread.join();
    };
    try {
        agentThread = std::thread([&] {
            agentResult = session.value()->beginSession(agentRequest(agent), stopAgent.get_token());
            agentDone = true;
        });
        check(server.waitForRequests(1, 10s), "the agent turn reached the server and is held there");
        check(runtime.localRequestSlotSnapshot(key).active == 1, "one slot is active");
        chatThread = std::thread([&] {
            chatResult = runtime.chatService().generate(prepared.value().assistantMessage.id, stopChat.get_token());
            chatDone = true;
        });
        check(waitUntil([&] { return runtime.localRequestSlotSnapshot(key).waiting == 1; }),
            "the REAL ChatService of the alias is WAITING in the SAME queue (the production client factory shares the registry)");
        check(server.requests() == 1 && !chatDone.load(), "the chat request has not reached the server while the agent's request holds the slot");
        server.release();   // the agent's reply goes out
        check(waitUntil([&] { return agentDone.load(); }), "the agent turn finishes");
        check(server.waitForRequests(2, 10s), "only now does the chat request reach the server");
        check(waitUntil([&] { return chatDone.load(); }), "the chat turn finishes");
    } catch (...) {
        cleanup();
        throw;
    }
    cleanup();
    check(agentResult.success() && agentResult.value().finishReason == providers::ProviderAgentFinishReason::ToolUse, "the agent turn got its tool call");
    check(chatResult.success() && chatResult.value().content == "Chat answer", "the chat turn got its answer");
    const auto after = runtime.localRequestSlotSnapshot(key);
    check(after.active == 0 && after.waiting == 0, "nothing is held and nobody waits");
    server.finish();
    check(server.faults().total() == 0 && !server.workerFailed(), "the fixture recorded no fault: " + server.failureText());
    check(server.requests() == 2 && server.repliesSent() == 2, "each request was sent exactly once");
    return 0;
}

// ---- 3. a stop of a QUEUED chat never reaches the server --------------------------------------------------------------------------------------------------
int aQueuedChatThatIsStoppedNeverReachesTheServer()
{
    LocalChatLoopbackServer server({{httpReply(kToolTurn), true}});
    if (!server.ready()) {
        std::cerr << "the fixture could not start: " << server.failureText() << '\n';
        return 5;
    }
    Work work;
    BackendRuntime runtime(configFor(work));
    const Seeded agent = seedModel(runtime, "Agent", "local", server.base("/v1"));
    const Seeded chat = seedModel(runtime, "Chat", "local", "http://127.0.0.1:" + std::to_string(server.port()) + "/v1");
    const std::string key = keyFor(server);
    check(runtime.localRequestLimitService().setLimit(key, 1).success(), "limit 1");
    auto session = runtime.agentSessionFactory().createSession(agent.providerId, "local");
    check(session.success(), "the agent session is created");
    if (!session.success()) return 1;
    const auto conversation = runtime.chatService().createConversation({std::nullopt, chat.providerId, chat.modelId, "Chat"});
    check(conversation.success(), "the conversation exists");
    if (!conversation.success()) return 1;
    const auto prepared = runtime.chatService().prepareTurn(conversation.value().id, "Hello");
    check(prepared.success(), "the chat turn is prepared");
    if (!prepared.success()) return 1;

    std::stop_source stopAgent;
    std::stop_source stopChat;
    std::atomic<bool> agentDone {false};
    std::atomic<bool> chatDone {false};
    std::thread agentThread;
    std::thread chatThread;
    common::Result<providers::ProviderAgentTurnResponse> agentResult = common::Result<providers::ProviderAgentTurnResponse>::failure({"unset", "unset"});
    common::Result<ChatMessage> chatResult = common::Result<ChatMessage>::failure({"unset", "unset"});
    const auto cleanup = [&] {
        stopAgent.request_stop();
        stopChat.request_stop();
        server.release();
        if (agentThread.joinable()) agentThread.join();
        if (chatThread.joinable()) chatThread.join();
    };
    try {
        agentThread = std::thread([&] {
            agentResult = session.value()->beginSession(agentRequest(agent), stopAgent.get_token());
            agentDone = true;
        });
        check(server.waitForRequests(1, 10s), "the agent turn is at the server");
        chatThread = std::thread([&] {
            chatResult = runtime.chatService().generate(prepared.value().assistantMessage.id, stopChat.get_token());
            chatDone = true;
        });
        check(waitUntil([&] { return runtime.localRequestSlotSnapshot(key).waiting == 1; }), "the chat waits");
        stopChat.request_stop();
        check(waitUntil([&] { return chatDone.load(); }), "a stop of the queued chat ends it");
        check(waitUntil([&] { return runtime.localRequestSlotSnapshot(key).waiting == 0; }), "it left the queue");
        check(server.requests() == 1 && runtime.localRequestSlotSnapshot(key).active == 1, "the server never saw it and the agent's slot is untouched");
        server.release();
        check(waitUntil([&] { return agentDone.load(); }), "the agent turn finishes");
    } catch (...) {
        cleanup();
        throw;
    }
    cleanup();
    check(!chatResult.success() || chatResult.value().status != ChatMessageStatus::Sent, "the stopped chat turn is not a sent answer");
    const auto after = runtime.localRequestSlotSnapshot(key);
    check(after.active == 0 && after.waiting == 0, "nothing is held and nobody waits");
    server.finish();
    check(server.faults().total() == 0 && server.requests() == 1, "the listener saw exactly the one agent request and no fault");
    return 0;
}

} // namespace

int main()
{
    WinsockSession winsock;   // outlives every fixture (the listener stand does not start Winsock itself)
    if (!winsock.ok()) {
        std::cerr << "Winsock could not be started\n";
        return 5;
    }
    try {
        defaultRestartAndFailClosed();
        for (const auto scenario : {&oneQueueForAgentAndChat, &aQueuedChatThatIsStoppedNeverReachesTheServer}) {
            const int code = scenario();
            if (code != 0) return code;
        }
    } catch (const std::exception& exception) {
        std::cerr << "EXCEPTION: " << exception.what() << '\n';
        return 3;
    }
    if (price_declaration_test::defaultFaults().count() != 0) {
        std::cerr << price_declaration_test::defaultFaults().count() << " temporary leaf fault(s)\n";
        return 3;
    }
    std::cerr << "[local-request-limit-runtime] " << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}

#else

int main()
{
    return 0;
}

#endif
