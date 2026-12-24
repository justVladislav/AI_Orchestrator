// Tests for AgentToolTurnLoopRunner in isolation, extracted from
// ReadOnlyAnalysisWorkflowRunner (2026-07-26) so ExecutionProfileWorkflowRunner
// can reuse the exact same tool-use turn loop for individual roster agents.
// A fake IProviderAgentSession drives a scripted turn sequence, a real
// AgentToolExecutionService dispatches against an in-memory tool executor,
// and a real ChangeProposalService with a real FileChangeProposalStore (temp
// directory) validates and stages the final proposal.v1 output. No network,
// no CURL, no real provider adapter.
#include "ai/application/agents/AgentToolExecutionService.hpp"
#include "ai/application/agents/AgentToolTurnLoopRunner.hpp"
#include "ai/application/proposals/ChangeProposalService.hpp"
#include "ai/application/workspace/FilesystemWorkspaceToolExecutor.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/inmemory/InMemoryRunWorkspaceScopeRepository.hpp"
#include "ai/application/workspace/ProjectWritePolicy.hpp"
#include "ai/application/execution/RunPathClaimRegistry.hpp"
#include "ai/application/execution/RunWorkspaceScopeService.hpp"
#include "ai/application/Sha256.hpp"
#include "ai/infrastructure/FileChangeProposalStore.hpp"
#include "FailableTurnSessionRepository.hpp"

#include <nlohmann/json.hpp>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <functional>
#include <optional>
#include <queue>
#include <stop_token>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace common = ai::common;
using namespace ai::application;
using namespace ai::providers;
using namespace ai::infrastructure;

// ---------------------------------------------------------------------
// Fixtures / fakes (same shape as ReadOnlyAnalysisWorkflowRunnerTests.cpp;
// kept local since each test file in this codebase is self-contained).
// ---------------------------------------------------------------------

struct TempDir {
    fs::path path;

    TempDir()
    {
        path = fs::temp_directory_path()
            / ("ai-orchestrator-turnloop-test-"
                + std::to_string(
                    std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }

    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    void writeFile(const std::string& relative, const std::string& content) const
    {
        const fs::path full = path / relative;
        fs::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out << content;
    }
};

class AlwaysSucceedExecutor final : public IWorkspaceToolExecutor {
public:
    common::Result<AgentToolResult> execute(
        const AgentToolCall& call, const WorkspaceReadPolicy&) override
    {
        ++callCount;
        capturedCalls.emplace_back(call.toolName, call.argumentsJson);
        AgentToolResult r;
        r.callId = call.callId;
        r.toolName = call.toolName;
        r.success = succeed;
        if (succeed) {
            r.contentJson = call.toolName == "workspace_stat_path"
                ? R"({"relativePath":"missing.txt","exists":false})"
                : R"({"relativePath":"README.md","entries":["src","README.md"]})";
        } else {
            r.errorCode = "workspace.test_failure";
        }
        r.returnedBytes = r.contentJson.size();
        return common::Result<AgentToolResult>::ok(std::move(r));
    }

    int callCount {0};
    bool succeed {true};
    // Records every dispatched call (toolName, argumentsJson) - used to
    // prove the hash preflight's own dispatch behavior (skips Create, dedupes
    // identical subject paths, uses source_path for Rename) without needing
    // the preflight's hash results to actually resolve.
    std::vector<std::pair<std::string, std::string>> capturedCalls;
};

// AG-15: unlike AlwaysSucceedExecutor (which always reports "README.md"
// regardless of what was actually requested), this executor echoes the
// requested relativePath back so a test can prove the same-attempt read
// gate correlates the exact path the model asked to read - required for the
// scope-expansion tests, which need to distinguish "read the expanded path"
// from "read some other, unrelated path".
class PathEchoingExecutor final : public IWorkspaceToolExecutor {
public:
    common::Result<AgentToolResult> execute(
        const AgentToolCall& call, const WorkspaceReadPolicy& policy) override
    {
        ++callCount;
        AgentToolResult r;
        r.callId = call.callId;
        r.toolName = call.toolName;
        r.success = true;
        std::string path = "README.md";
        try {
            const auto args = nlohmann::json::parse(call.argumentsJson);
            if (args.contains("path") && args.at("path").is_string())
                path = args.at("path").get<std::string>();
        } catch (const std::exception&) {
            // Malformed arguments: fall back to the default path above.
        }
        const auto checked = WorkspaceReadPolicyValidator::validateRelativePath(path, policy);
        authorized.push_back(checked.success());
        if (!checked.success()) {
            r.success = false;
            r.errorCode = checked.error()->code;
            return common::Result<AgentToolResult>::ok(std::move(r));
        }
        nlohmann::json body;
        body["relativePath"] = path;
        body["exists"] = true;
        r.contentJson = body.dump();
        r.returnedBytes = r.contentJson.size();
        return common::Result<AgentToolResult>::ok(std::move(r));
    }

    int callCount {0};
    std::vector<bool> authorized;
};

class FakeChangeProposalRepository final : public IChangeProposalRepository {
public:
    common::Result<void> insertChangeSet(const ProposedChangeSet& cs) override
    {
        std::lock_guard lock(mu_);
        if (byId_.count(cs.changeSetId))
            return common::Result<void>::failure({"proposal.duplicate_id", "Duplicate changeSetId"});
        byId_[cs.changeSetId] = cs;
        return common::Result<void>::ok();
    }
    common::Result<ProposedChangeSet> updateChangeSetState(
        const ChangeSetId& id, ChangeSetState newState) override
    {
        std::lock_guard lock(mu_);
        const auto it = byId_.find(id);
        if (it == byId_.end())
            return common::Result<ProposedChangeSet>::failure({"proposal.not_found", "Change set not found"});
        it->second.state = newState;
        return common::Result<ProposedChangeSet>::ok(it->second);
    }
    common::Result<void> markMissingEvidence(
        const ChangeSetId& id, std::string code, std::string message) override
    {
        std::lock_guard lock(mu_);
        const auto it = byId_.find(id);
        if (it == byId_.end())
            return common::Result<void>::failure({"proposal.not_found", "Change set not found"});
        it->second.missingEvidenceCode = std::move(code);
        it->second.missingEvidenceMessage = std::move(message);
        return common::Result<void>::ok();
    }
    common::Result<std::optional<ProposedChangeSet>> findChangeSet(const ChangeSetId& id) const override
    {
        std::lock_guard lock(mu_);
        const auto it = byId_.find(id);
        if (it == byId_.end()) return common::Result<std::optional<ProposedChangeSet>>::ok(std::nullopt);
        return common::Result<std::optional<ProposedChangeSet>>::ok(it->second);
    }
    common::Result<std::vector<ProposedChangeSet>> listForRun(const RunId&) const override
    {
        return common::Result<std::vector<ProposedChangeSet>>::ok({});
    }
    common::Result<std::vector<ProposedChangeSet>> listForProject(const ProjectId&) const override
    {
        return common::Result<std::vector<ProposedChangeSet>>::ok({});
    }
    common::Result<std::vector<ProposedFileChange>> listChanges(const ChangeSetId&) const override
    {
        return common::Result<std::vector<ProposedFileChange>>::ok({});
    }
    common::Result<std::vector<ValidationFinding>> listValidationFindings(const ChangeSetId&) const override
    {
        return common::Result<std::vector<ValidationFinding>>::ok({});
    }
    common::Result<std::unordered_map<ChangeSetId, std::vector<ProposedFileChange>>>
    listChangesForSets(const std::vector<ChangeSetId>&) const override
    {
        return common::Result<std::unordered_map<ChangeSetId, std::vector<ProposedFileChange>>>::ok({});
    }
    common::Result<std::unordered_map<ChangeSetId, std::vector<ValidationFinding>>>
    listValidationFindingsForSets(const std::vector<ChangeSetId>&) const override
    {
        return common::Result<std::unordered_map<ChangeSetId, std::vector<ValidationFinding>>>::ok({});
    }

private:
    mutable std::mutex mu_;
    std::map<ChangeSetId, ProposedChangeSet> byId_;
};

struct SessionCallLog {
    int beginCalls {0};
    int submitCalls {0};
    // L4-h B1: how many times the Runner asked a session for its failed-turn facts.
    int takeCalls {0};
    // D3-1: how many times the Runner asked a session for its request-size fact.
    int sizeTakeCalls {0};
};

// L4-h A2: what every session the factory handed out was begun with, in order: the identity (the three catalog values) and the user content
// of the beginSession() request. The factory's own recording of the model reference each createSession() asked for is compared with it.
struct BeginRecord {
    std::vector<AgentSessionModelRef> refs;
    std::vector<std::string> contents;
};

class ScriptedProviderAgentSession final : public IProviderAgentSession {
public:
    std::queue<common::Result<ProviderAgentTurnResponse>> responses;
    SessionCallLog* log {nullptr};
    // When set, captures the exact request this session's beginSession() was
    // called with - used to inspect a repair session's userContent, which is
    // otherwise built and discarded entirely inside AgentToolTurnLoopRunner.
    ProviderAgentSessionRequest* capturedBeginRequest {nullptr};
    // When set, records the NextTurnToolPolicy of every submitToolResults()
    // call (std::nullopt for an unrestricted turn) - used by the Backend
    // terminal-forcing tests.
    std::vector<std::optional<NextTurnToolPolicy>>* capturedPolicies {nullptr};
    // When set, records the tool results of every submitToolResults() call - used to prove what
    // the Backend actually hands back to the model (for example a denied read's guidance).
    std::vector<std::vector<AgentToolResult>>* capturedResults {nullptr};
    // Set by the factory when it hands the session out: records what the session was really begun with (A2).
    BeginRecord* beginRecord {nullptr};
    // L4-h B1: the facts left behind by each scripted FAILURE, in order (a failure with nothing queued leaves {} = Unspecified), and a set
    // that was already pending before any call (stale facts the Runner must never take for a call it did not make).
    std::queue<FailedTurnFacts> failureFacts;
    std::optional<FailedTurnFacts> pending;

    std::function<void()> takeCallHook;   // runs when the facts are asked for (arms a failure of the settlement's own write)

    // D3-1: the size fact of each begin/submit call, in order (a call with nothing queued leaves none), and a fact that was already pending
    // before any call (stale: the Runner must never take it for a call it did not make).
    std::queue<RequestSizeFacts> sizeFacts;
    std::optional<RequestSizeFacts> pendingSize;

    RequestSizeFacts takeRequestSizeFacts() noexcept override
    {
        if (log != nullptr) ++log->sizeTakeCalls;
        const RequestSizeFacts taken = pendingSize.value_or(RequestSizeFacts {});
        pendingSize.reset();
        return taken;
    }

    FailedTurnFacts takeFailedTurnFacts() noexcept override
    {
        if (takeCallHook) takeCallHook();
        if (log != nullptr) ++log->takeCalls;
        FailedTurnFacts taken = pending.value_or(FailedTurnFacts {});
        pending.reset();
        return taken;
    }

    common::Result<ProviderAgentTurnResponse> beginSession(
        const ProviderAgentSessionRequest& request, std::stop_token) override
    {
        if (beginRecord != nullptr) {
            beginRecord->refs.push_back(agentSessionModelRefOf(request));
            beginRecord->contents.push_back(request.userContent);
        }
        if (log != nullptr) ++log->beginCalls;
        if (capturedBeginRequest != nullptr) *capturedBeginRequest = request;
        return nextResponse();
    }

    common::Result<ProviderAgentTurnResponse> submitToolResults(
        std::vector<AgentToolResult> results, std::stop_token,
        std::optional<NextTurnToolPolicy> policy = std::nullopt) override
    {
        if (log != nullptr) ++log->submitCalls;
        if (capturedPolicies != nullptr) capturedPolicies->push_back(policy);
        if (capturedResults != nullptr) capturedResults->push_back(std::move(results));
        return nextResponse();
    }

private:
    common::Result<ProviderAgentTurnResponse> nextResponse()
    {
        if (!sizeFacts.empty()) {
            pendingSize = sizeFacts.front();
            sizeFacts.pop();
        } else {
            pendingSize.reset();
        }
        if (responses.empty()) {
            return common::Result<ProviderAgentTurnResponse>::failure(
                {"test.no_more_responses", "ScriptedProviderAgentSession ran out of responses"});
        }
        auto result = std::move(responses.front());
        responses.pop();
        if (!result.success() && !failureFacts.empty()) {
            pending = std::move(failureFacts.front());
            failureFacts.pop();
        }
        return result;
    }
};

class ScriptedProviderAgentSessionFactory final : public IProviderAgentSessionFactory {
public:
    std::queue<std::unique_ptr<ScriptedProviderAgentSession>> preparedSessions;
    int createCalls {0};
    // L4-h A2: the production code asks for a session FOR a model identity (the three-argument overload); the two-argument overload stays
    // the old boundary. Both count in createCalls, so every existing expectation keeps its meaning.
    int twoArgumentCalls {0};
    std::vector<AgentSessionModelRef> requestedRefs;
    BeginRecord began;

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(
        const ProviderId& providerId, const std::string& kind) override
    {
        ++twoArgumentCalls;
        return create(providerId, kind);
    }

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(
        const ProviderId& providerId, const std::string& kind, const AgentSessionModelRef& modelRef) override
    {
        requestedRefs.push_back(modelRef);
        return create(providerId, kind);
    }

private:
    common::Result<std::unique_ptr<IProviderAgentSession>> create(const ProviderId&, const std::string&)
    {
        ++createCalls;
        if (preparedSessions.empty()) {
            return common::Result<std::unique_ptr<IProviderAgentSession>>::failure(
                {"test.no_more_sessions",
                    "ScriptedProviderAgentSessionFactory ran out of prepared sessions"});
        }
        auto session = std::move(preparedSessions.front());
        preparedSessions.pop();
        session->beginRecord = &began;
        return common::Result<std::unique_ptr<IProviderAgentSession>>::ok(std::move(session));
    }
};

// A2: every session was asked for with the model reference of the request it was then begun with - same three values, same order, and no
// session was created through the two-argument overload.
void requireModelRefsEqualBeginRequests(const ScriptedProviderAgentSessionFactory& factory, std::size_t expected)
{
    assert(factory.twoArgumentCalls == 0);
    assert(factory.requestedRefs.size() == expected);
    assert(factory.began.refs.size() == expected);
    for (std::size_t i = 0; i < expected; ++i) {
        assert(factory.requestedRefs[i].providerId == factory.began.refs[i].providerId);
        assert(factory.requestedRefs[i].modelId == factory.began.refs[i].modelId);
        assert(factory.requestedRefs[i].apiModelId == factory.began.refs[i].apiModelId);
        assert(!factory.requestedRefs[i].providerId.empty() && !factory.requestedRefs[i].modelId.empty()
            && !factory.requestedRefs[i].apiModelId.empty());
    }
}

struct Fixture {
    TempDir tempDir;
    ai::application::testing::FailableTurnSessionRepository toolSessions;
    InMemoryAgentToolAuditRepository toolAudits;
    AlwaysSucceedExecutor executor;
    ScriptedProviderAgentSessionFactory sessionFactory;
    FakeChangeProposalRepository changeRepo;
    std::unique_ptr<FileChangeProposalStore> changeStore;

    Fixture()
    {
        auto storeResult = FileChangeProposalStore::open(tempDir.path / "proposals");
        assert(storeResult.success());
        changeStore = std::move(storeResult.value());
    }

    AgentToolExecutionService makeToolExecution()
    {
        auto registry = ToolRegistry::createDefaultReadOnly();
        assert(registry.success());
        return AgentToolExecutionService(
            std::move(registry.value()), executor, toolSessions, toolAudits, true);
    }

    ChangeProposalService makeChangeProposals(RunPathClaimRegistry* registry = nullptr)
    {
        return ChangeProposalService(changeRepo, *changeStore, registry);
    }
};

// AG-15: same shape as Fixture, but with PathEchoingExecutor so the
// same-attempt read gate tests can prove correlation with the exact
// requested path instead of every read looking like "README.md".
struct PathEchoFixture {
    TempDir tempDir;
    InMemoryAgentToolSessionRepository toolSessions;
    InMemoryAgentToolAuditRepository toolAudits;
    PathEchoingExecutor executor;
    ScriptedProviderAgentSessionFactory sessionFactory;
    FakeChangeProposalRepository changeRepo;
    std::unique_ptr<FileChangeProposalStore> changeStore;

    PathEchoFixture()
    {
        auto storeResult = FileChangeProposalStore::open(tempDir.path / "proposals");
        assert(storeResult.success());
        changeStore = std::move(storeResult.value());
    }

    AgentToolExecutionService makeToolExecution()
    {
        auto registry = ToolRegistry::createDefaultReadOnly();
        assert(registry.success());
        return AgentToolExecutionService(
            std::move(registry.value()), executor, toolSessions, toolAudits, true);
    }

    ChangeProposalService makeChangeProposals(RunPathClaimRegistry* registry = nullptr)
    {
        return ChangeProposalService(changeRepo, *changeStore, registry);
    }
};

AgentToolTurnLoopRequest makeRequest(const fs::path& workspaceRoot)
{
    AgentToolTurnLoopRequest req;
    req.sessionRequest.providerId = "provider-1";
    req.sessionRequest.modelId = "model-1";
    req.sessionRequest.apiModelId = "test-model";
    req.sessionRequest.systemPrompt = kWorkspaceToolsSystemPrompt;
    req.sessionRequest.userContent = "Find dead code and propose a cleanup";
    req.sessionRequest.tools.push_back(proposeChangeSetToolDefinition());
    req.sessionRequest.maxTurns = kAgentToolTurnLoopMaxTurns;
    req.sessionRequest.maxTotalToolCalls = kAgentToolTurnLoopMaxTotalToolCalls;
    req.sessionRequest.maxToolCallsPerTurn = kAgentToolTurnLoopMaxToolCallsPerTurn;
    req.sessionRequest.maxOutputTokens = kAgentToolTurnLoopMaxOutputTokens;
    req.runId = "run-1";
    req.providerKind = "openai";
    req.policy = AgentToolExecutionService::buildPolicy(workspaceRoot);
    req.proposalTemplate.runId = "run-1";
    req.proposalTemplate.projectId = "project-1";
    req.proposalTemplate.providerId = "provider-1";
    req.proposalTemplate.modelId = "model-1";
    req.proposalTemplate.agentRole = "test-agent";
    ProjectWritePolicy writePolicy;
    writePolicy.projectRoot = workspaceRoot;
    req.proposalTemplate.policy = writePolicy;
    return req;
}

void testScopedProposalToolSchemaAdvertisesOnlyFrozenWritePaths()
{
    const auto definition = proposeChangeSetToolDefinition({
        fs::path("qml/AppShell.qml"),
        fs::path("qml/components/navigation/AppSidebar.qml"),
        fs::path("qml/AppShell.qml")});
    assert(definition.strictInputSchema);
    const auto schema = nlohmann::json::parse(definition.inputSchemaJson);
    const auto& properties =
        schema.at("properties").at("changes").at("items").at("properties");
    const auto& targets = properties.at("relative_path").at("enum");
    assert(targets == nlohmann::json::array({
        "qml/AppShell.qml", "qml/components/navigation/AppSidebar.qml"}));
    const auto& sources = properties.at("source_path").at("enum");
    assert(sources == nlohmann::json::array({
        "qml/AppShell.qml", "qml/components/navigation/AppSidebar.qml", nullptr}));
    assert(std::find(targets.begin(), targets.end(), "qml/Main.qml") == targets.end());
}

ProviderAgentTurnResponse stopResponse(std::size_t turnIndex, std::string text)
{
    ProviderAgentTurnResponse resp;
    resp.turnIndex = turnIndex;
    resp.finishReason = ProviderAgentFinishReason::Stop;
    resp.assistantText = std::move(text);
    resp.usage.inputTokens = 10;
    resp.usage.outputTokens = 5;
    return resp;
}

ProviderAgentTurnResponse toolCallResponse(
    std::size_t turnIndex, const std::string& callId,
    std::string toolName, std::string argumentsJson)
{
    ProviderAgentTurnResponse resp;
    resp.turnIndex = turnIndex;
    resp.finishReason = ProviderAgentFinishReason::ToolUse;
    AgentToolCall call;
    call.callId = callId;
    call.toolName = std::move(toolName);
    call.argumentsJson = std::move(argumentsJson);
    call.turnIndex = turnIndex;
    resp.toolCalls = {call};
    resp.usage.inputTokens = 8;
    resp.usage.outputTokens = 4;
    return resp;
}

ProviderAgentTurnResponse toolUseResponse(std::size_t turnIndex, const std::string& callId)
{
    return toolCallResponse(turnIndex, callId, "workspace_read_file", R"({"path":"README.md"})");
}

ProviderAgentTurnResponse proposeChangeSetToolCallResponse(
    std::size_t turnIndex, const std::string& callId, std::string argumentsJson)
{
    ProviderAgentTurnResponse resp;
    resp.turnIndex = turnIndex;
    resp.finishReason = ProviderAgentFinishReason::ToolUse;
    AgentToolCall call;
    call.callId = callId;
    call.toolName = kProposeChangeSetToolName;
    call.argumentsJson = std::move(argumentsJson);
    call.turnIndex = turnIndex;
    resp.toolCalls = {call};
    resp.usage.inputTokens = 8;
    resp.usage.outputTokens = 4;
    return resp;
}

// A minimal but non-empty proposal, used by every test below except
// testEmptyChangesArrayProducesNoChangesNeeded: most of this suite exercises
// the turn loop's session/tool-dispatch/repair mechanics, not change-set
// content semantics, and a ReadyForReview proposal keeps those assertions
// simple.
const char* kSimpleProposal =
    "```json\n"
    "{\"schemaVersion\":\"proposal-submission.v2\","
    "\"summary\":\"Add a notes file.\",\"changes\":[{"
    "\"change_id\":\"create-notes\",\"operation\":\"create\","
    "\"relative_path\":\"NOTES.md\",\"source_path\":null,"
    "\"proposed_content\":\"notes\"}]}\n"
    "```";

// ---------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------

// Phase 1 audit-evidence gate (REMAINING_GAPS_EXECUTION_PLAN.md): proves
// AgentToolTurnLoopOutcome now actually carries the tool-session evidence
// (turn/call/inspection/byte counts) it always tracked internally but never
// returned, and that a caller-supplied modelExecutionId on the request
// template reaches the persisted proposal - both were silently lost before.
void testToolEvidenceAndModelExecutionIdArePersistedAndReported()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto request = makeRequest(workspace.path);
    request.proposalTemplate.modelExecutionId = "exec-42";

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "call-1")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(1, kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(outcome.proposal->modelExecutionId.has_value());
    assert(*outcome.proposal->modelExecutionId == "exec-42");

    // The two turns above (tool-use, then stop) plus the one dispatched,
    // successful call between them - all previously reported as 0 no matter
    // what actually happened in the session.
    assert(outcome.totalTurns == 2);
    assert(outcome.totalToolCalls == 1);
    assert(outcome.successfulInspectionCalls == 1);
    assert(outcome.totalReturnedBytes > 0);

    // The durable AgentToolSession row (not just this call's returned
    // outcome) must show the same non-zero totals - this is what a UI/
    // incident review actually reads back later.
    const auto sessions = fx.toolSessions.listForRun("run-1");
    assert(sessions.success());
    assert(sessions.value().size() == 1);
    const auto& persistedSession = sessions.value().front();
    assert(persistedSession.totalTurns == outcome.totalTurns);
    assert(persistedSession.totalCalls == outcome.totalToolCalls);
    assert(persistedSession.totalReturnedBytes == outcome.totalReturnedBytes);
}

// ---- L4-h B1: the accounting of a failed provider turn ------------------------------------------------------------------------------------------
// A session failure after the request was handed over keeps what is known: a reported usage is counted ONCE (outcome and shared guard) and
// audited as a content-free "refused" row; an unknown one is a gap (counted in the outcome even without a guard); a provably unsent one only
// releases the slot. Every expected number is a literal of the scripted facts.
FailedTurnFacts maybeSentFacts(std::optional<std::pair<std::uint64_t, std::uint64_t>> usage = std::nullopt)
{
    FailedTurnFacts facts;
    facts.dispatch = TurnDispatch::MaybeSent;
    if (usage.has_value()) {
        facts.reportedUsage = ai::models::TokenUsage {};
        facts.reportedUsage->inputTokens = usage->first;
        facts.reportedUsage->outputTokens = usage->second;
    }
    return facts;
}

std::unique_ptr<ScriptedProviderAgentSession> failingSession(
    std::vector<ProviderAgentTurnResponse> turnsBefore, const std::string& code, FailedTurnFacts facts, SessionCallLog* log)
{
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->log = log;
    for (auto& turn : turnsBefore) session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(std::move(turn)));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::failure({code, "scripted failure"}));
    session->failureFacts.push(std::move(facts));
    return session;
}

std::shared_ptr<ProviderSessionBudgetGuard> roomyGuard(std::size_t maxConcurrent = 1)
{
    ProviderExecutionBudgetPolicy policy;
    policy.maxTurns = 24;
    policy.maxInputTokens = 1'000'000;
    policy.maxOutputTokens = 1'000'000;
    return std::make_shared<ProviderSessionBudgetGuard>(policy, ProviderExecutionBudgetUsage {}, ProviderSessionBudgetGuard::PersistUsage {},
        ProviderSessionBudgetGuard::Clock {}, maxConcurrent);
}

std::vector<AgentProviderTurn> auditedRows(Fixture& fx)
{
    const auto sessions = fx.toolSessions.listForRun("run-1");
    assert(sessions.success() && sessions.value().size() == 1);
    const auto turns = fx.toolSessions.listTurns(sessions.value().front().sessionId);
    assert(turns.success());
    return turns.value();
}

void testB1KnownUsageOfARefusedTurnIsCountedOnceAndAudited()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    SessionCallLog log;
    fx.sessionFactory.preparedSessions.push(
        failingSession({}, "agent_session.tool_policy_violation", maybeSentFacts(std::make_pair<std::uint64_t, std::uint64_t>(37, 11)), &log));
    auto request = makeRequest(workspace.path);
    const auto guard = roomyGuard();
    request.providerBudgetGuard = guard;
    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
    assert(!outcome.success && outcome.errorCode == "agent_session.tool_policy_violation");
    assert(fx.sessionFactory.createCalls == 1 && !outcome.repairAttempted);
    assert(outcome.usage.inputTokens == 37 && outcome.usage.outputTokens == 11 && outcome.unrecordedUsageTurns == 0);
    const auto usage = guard->usage();
    assert(usage.inputTokens == 37 && usage.outputTokens == 11 && usage.turnsCompleted == 1 && usage.usageAuthoritative && usage.unrecordedUsageTurns == 0 && usage.stopCode.empty());
    assert(log.takeCalls == 1);
    const auto rows = auditedRows(fx);
    assert(rows.size() == 1 && rows[0].finishReason == "refused" && rows[0].callCount == 0 && rows[0].inputTokens == 37 && rows[0].outputTokens == 11);
    assert(outcome.totalTurns == 1);
}

void testB1UnknownUsageIsAGapWithAndWithoutAGuardAndNoFictitiousRow()
{
    for (const bool withGuard : {false, true}) {
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        fx.sessionFactory.preparedSessions.push(failingSession({}, "provider.timeout", maybeSentFacts(), nullptr));
        auto request = makeRequest(workspace.path);
        const auto guard = roomyGuard();
        if (withGuard) request.providerBudgetGuard = guard;
        std::stop_source ss;
        const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
        assert(!outcome.success && outcome.errorCode == "provider.timeout");
        assert(outcome.unrecordedUsageTurns == 1 && outcome.usage.inputTokens == 0 && outcome.usage.outputTokens == 0);
        assert(auditedRows(fx).empty());
        if (withGuard) {
            const auto usage = guard->usage();
            assert(usage.unrecordedUsageTurns == 1 && !usage.usageAuthoritative && usage.turnsCompleted == 0 && usage.inputTokens == 0);
        }
    }
}

void testB1AnUnknownSubmitFailureIsOneGapAndAnUnsentOneIsNone()
{
    {   // the second turn is lost: ONE gap, the first turn's 8/4 stays
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        SessionCallLog log;
        fx.sessionFactory.preparedSessions.push(failingSession({toolUseResponse(0, "call-1")}, "provider.timeout", maybeSentFacts(), &log));
        auto request = makeRequest(workspace.path);
        const auto guard = roomyGuard();
        request.providerBudgetGuard = guard;
        std::stop_source ss;
        const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
        assert(!outcome.success && outcome.errorCode == "provider.timeout");
        assert(outcome.unrecordedUsageTurns == 1 && guard->usage().unrecordedUsageTurns == 1);
        assert(outcome.usage.inputTokens == 8 && outcome.usage.outputTokens == 4 && guard->usage().inputTokens == 8 && guard->usage().turnsCompleted == 1);
        assert(log.takeCalls == 1);
    }
    {   // a provably unsent turn only releases its slot: no gap, the Run stays authoritative
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        FailedTurnFacts unsent;
        unsent.dispatch = TurnDispatch::NotSent;
        fx.sessionFactory.preparedSessions.push(failingSession({}, "provider.address_policy_refused", unsent, nullptr));
        auto request = makeRequest(workspace.path);
        const auto guard = roomyGuard();
        request.providerBudgetGuard = guard;
        std::stop_source ss;
        const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
        assert(!outcome.success && outcome.unrecordedUsageTurns == 0 && guard->usage().unrecordedUsageTurns == 0 && guard->usage().usageAuthoritative);
    }
    {   // an adapter that says nothing (Unspecified) keeps the previous behaviour: nothing counted
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        auto session = std::make_unique<ScriptedProviderAgentSession>();
        session->responses.push(common::Result<ProviderAgentTurnResponse>::failure({"provider.timeout", "scripted failure"}));
        fx.sessionFactory.preparedSessions.push(std::move(session));
        auto request = makeRequest(workspace.path);
        const auto guard = roomyGuard();
        request.providerBudgetGuard = guard;
        std::stop_source ss;
        const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
        assert(!outcome.success && outcome.unrecordedUsageTurns == 0 && guard->usage().unrecordedUsageTurns == 0 && guard->usage().usageAuthoritative);
    }
}

void testB1ARepairKeepsThePrimaryNumbersAndAddsItsOwn()
{
    for (const bool known : {true, false}) {
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        auto primary = std::make_unique<ScriptedProviderAgentSession>();
        primary->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            stopResponse(0, "I can't create folders with read-only tools. Please run mkdir yourself.")));
        fx.sessionFactory.preparedSessions.push(std::move(primary));
        fx.sessionFactory.preparedSessions.push(failingSession({}, "agent_session.tool_policy_violation",
            known ? maybeSentFacts(std::make_pair<std::uint64_t, std::uint64_t>(21, 4)) : maybeSentFacts(), nullptr));
        auto request = makeRequest(workspace.path);
        const auto guard = roomyGuard();
        request.providerBudgetGuard = guard;
        std::stop_source ss;
        const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
        assert(!outcome.success && outcome.repairAttempted && fx.sessionFactory.createCalls == 2);
        if (known) {
            assert(outcome.usage.inputTokens == 31 && outcome.usage.outputTokens == 9 && outcome.unrecordedUsageTurns == 0);   // 10/5 + 21/4
            assert(guard->usage().inputTokens == 31 && guard->usage().outputTokens == 9);
        } else {
            assert(outcome.usage.inputTokens == 10 && outcome.usage.outputTokens == 5 && outcome.unrecordedUsageTurns == 1);   // the primary 10/5 stays
            assert(guard->usage().unrecordedUsageTurns == 1);
        }
    }
}

void testB1AGuardRefusalOwnsNoSlotAndTakesNoFacts()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    SessionCallLog log;
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->log = &log;
    session->pending = maybeSentFacts(std::make_pair<std::uint64_t, std::uint64_t>(99, 99));   // stale facts that belong to no call of this Runner
    fx.sessionFactory.preparedSessions.push(std::move(session));
    ProviderExecutionBudgetPolicy policy;
    policy.maxTurns = 1;
    auto guard = std::make_shared<ProviderSessionBudgetGuard>(policy, ProviderExecutionBudgetUsage {}, ProviderSessionBudgetGuard::PersistUsage {},
        ProviderSessionBudgetGuard::Clock {}, 2);
    assert(guard->beginProviderTurn().success());   // another worker holds the only turn and one of two slots
    auto request = makeRequest(workspace.path);
    request.providerBudgetGuard = guard;
    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
    assert(!outcome.success && log.takeCalls == 0 && log.beginCalls == 0);
    assert(outcome.unrecordedUsageTurns == 0 && outcome.usage.inputTokens == 0);
    assert(guard->usage().unrecordedUsageTurns == 0 && guard->usage().inputTokens == 0);
}

void testB1APersistenceFailureOfTheSettlementReplacesTheSessionCode()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    bool failing = false;
    ProviderExecutionBudgetPolicy policy;
    policy.maxTurns = 24;
    auto guard = std::make_shared<ProviderSessionBudgetGuard>(policy, ProviderExecutionBudgetUsage {}, [&](const ProviderExecutionBudgetUsage&) {
        return failing ? common::Result<void>::failure({"persistence.write_failed", "disk"}) : common::Result<void>::ok();
    });
    auto session = failingSession({}, "provider.timeout", maybeSentFacts(), nullptr);
    session->takeCallHook = [&] { failing = true; };   // arm the failure only for the settlement's own write (the admission persists first)
    fx.sessionFactory.preparedSessions.push(std::move(session));
    auto request = makeRequest(workspace.path);
    request.providerBudgetGuard = guard;
    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
    assert(!outcome.success && outcome.errorCode == "provider_budget.persistence_failed");
    assert(outcome.unrecordedUsageTurns == 1);
}

void testStopFinishReasonReturnsProposal()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(!outcome.cancelled);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(fx.sessionFactory.createCalls == 1);
    // A2 site 1 (Runner primary session)
    requireModelRefsEqualBeginRequests(fx.sessionFactory, 1);
}

// An empty changes[] is a legitimate "findings only, nothing to change"
// answer (the tool schema and system prompt both document this as allowed),
// not a mistake — so it must not trigger the format-repair retry, and it
// must land in its own terminal state rather than being conflated with a
// genuinely Rejected proposal. This is only true once the agent has actually
// looked at something, though - see
// testZeroToolNoChangesNeededIsRejectedAsMissingEvidence directly below for
// the corresponding failure case an empty answer with zero tool calls must
// hit instead (the real production incident this pair of tests locks in).
void testEmptyChangesArrayAfterRealInspectionSucceeds()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "call-1")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(1, R"({"schemaVersion":"proposal-submission.v2",)"
            R"("summary":"No dead code found.","changes":[]})")));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(!outcome.cancelled);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::NoChangesNeeded);
    assert(outcome.proposal->changes.empty());
    // No repair retry: only the one primary session was ever created.
    assert(fx.sessionFactory.createCalls == 1);
}

// The real incident this guards against: two workspace-enabled agents (Run
// f5058a12-746a-4ab6-8deb-ca5bfc5500ca, agents 3/4) made zero tool calls and
// still returned an empty changes[], which the runner previously treated as
// a fully successful task simply because the proposal parsed and persisted
// cleanly. An unexamined "nothing to change" is not proven evidence; it must
// fail so a caller can tell "genuinely nothing to do" apart from "never
// actually looked". Gets the same one-shot repair chance as a format error;
// the repair session here repeats the same zero-tool mistake, so the final
// outcome is deterministically a failure.
void testZeroToolNoChangesNeededIsRejectedAsMissingEvidence()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, R"({"schemaVersion":"proposal-submission.v2",)"
            R"("summary":"Nothing to do.","changes":[]})")));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, R"({"schemaVersion":"proposal-submission.v2",)"
            R"("summary":"Still nothing to do.","changes":[]})")));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(!outcome.success);
    assert(!outcome.cancelled);
    assert(outcome.errorCode == "proposal.no_changes_missing_evidence");
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::NoChangesNeeded);
    // One repair session was attempted (and also made zero tool calls).
    assert(fx.sessionFactory.createCalls == 2);

    // Phase 1 audit-evidence gate: the first (superseded) attempt must be
    // independently reconstructable from what was actually persisted, not
    // just from this one call's returned outcome (which only ever reflects
    // the final/repaired attempt). This fake's own listForRun() is a
    // permanent empty stub (unused by every other test in this file), so
    // look the superseded row up directly by the id the final attempt
    // links back to instead.
    assert(outcome.proposal->supersedesChangeSetId.has_value());
    const auto firstAttempt = changeProposals.findChangeSet(*outcome.proposal->supersedesChangeSetId);
    assert(firstAttempt.success());
    assert(firstAttempt.value().state == ChangeSetState::NoChangesNeeded);
    assert(firstAttempt.value().missingEvidenceCode.has_value());
    assert(*firstAttempt.value().missingEvidenceCode == "proposal.no_changes_missing_evidence");
    assert(firstAttempt.value().missingEvidenceMessage.has_value());
    assert(!firstAttempt.value().supersedesChangeSetId.has_value());
}

// A dispatched call is audit evidence that an attempt happened, but a
// tool-level failure is not evidence that any workspace state was observed.
// Both the primary and repair attempts fail their inspection here, so an
// empty proposal must remain a deterministic failure.
void testFailedInspectionDoesNotProveNoChangesNeeded()
{
    Fixture fx;
    fx.executor.succeed = false;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto makeFailedInspectionSession = [] {
        auto session = std::make_unique<ScriptedProviderAgentSession>();
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            toolUseResponse(0, "call-list")));
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            stopResponse(1, R"({"schemaVersion":"proposal-submission.v2",)"
                R"("summary":"Nothing to do.","changes":[]})")));
        return session;
    };
    fx.sessionFactory.preparedSessions.push(makeFailedInspectionSession());
    fx.sessionFactory.preparedSessions.push(makeFailedInspectionSession());

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(!outcome.success);
    assert(!outcome.cancelled);
    assert(outcome.errorCode == "proposal.no_changes_missing_evidence");
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::NoChangesNeeded);
    assert(fx.executor.callCount == 2);
    assert(fx.sessionFactory.createCalls == 2);
}

void testContradictoryNoChangesGetsOneRepairAndFailsIfRepeated()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "call-list")));
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(1, R"({"schemaVersion":"proposal-submission.v2","summary":)"
            R"("Required files are missing; changes were not made and require a )"
            R"(separate apply pass.","changes":[]})")));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, R"({"schemaVersion":"proposal-submission.v2",)"
            R"("summary":"Required files are missing; changes were not made.","changes":[]})")));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(!outcome.success);
    assert(outcome.errorCode == "proposal.no_changes_contradicts_summary");
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::NoChangesNeeded);
    assert(fx.sessionFactory.createCalls == 2);
}

void testContradictoryNoChangesRepairCanProduceChanges()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "call-list")));
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(1, R"({"schemaVersion":"proposal-submission.v2","summary":)"
            R"("Изменения в файлы не внесены; предлагаю отдельный apply-проход.",)"
            R"("changes":[]})")));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(fx.sessionFactory.createCalls == 2);
}

// MANIFEST_EXECUTION_CORRECTNESS_FIX_PLAN.md Package 2: a repair session has
// no memory of the primary attempt, so the repair prompt must stand on its
// own - the complete original authoritative allocation verbatim, every
// validation finding (not only the first), the previous output inside a
// clearly delimited untrusted block, and the terminal tool-call requirement.
// Uses a valid Create plus a Modify whose target is missing, so both
// proposal.missing_hash_evidence and proposal.invariant_violated findings
// must appear together -
// ChangeProposalService only reaches its later filesystem-existence
// preconditions when ChangeProposalValidator::validate() itself already
// found nothing, so both findings used here must come from validate() itself.
void testRepairPromptPreservesOriginalAllocationAndAllFindings()
{
    Fixture fx;
    TempDir workspace;
    FilesystemWorkspaceToolExecutor realExecutor;
    auto registry = ToolRegistry::createDefaultReadOnly();
    assert(registry.success());
    AgentToolExecutionService toolExecution(
        std::move(registry.value()), realExecutor, fx.toolSessions, fx.toolAudits, true);
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto request = makeRequest(workspace.path);
    request.sessionRequest.userContent =
        "# Authoritative task allocation\nTask ID: alpha\nRole: worker\n\n"
        "# Owned paths -- authoritative write boundary\n- NOTES.md\n- src/Main.qml\n\n"
        "# Task objective\nAdd notes and update Main.qml.";

    // src/Main.qml deliberately does not exist on disk: the Backend's own
    // hash preflight cannot hash a path that is not there, so both
    // proposal.missing_hash_evidence (checkHashEvidence) and
    // proposal.invariant_violated ("Modify requires expectedOriginalHash",
    // from checkOperationInvariants) come purely from
    // ChangeProposalValidator::validate() itself, alongside NOTES.md's
    // proposal.missing_proposed_content - ChangeProposalService only reaches
    // its later filesystem-existence-precondition checks once validate()
    // itself has already found nothing (see the `if (allFindings.empty())`
    // gate in ChangeProposalService::createFromModelOutput), so a finding
    // that instead relied on that later stage (e.g. proposal.create_target_
    // exists) would never appear here alongside an earlier validate()-only
    // finding like this one. The Create is structurally valid because v2's
    // Backend parser now rejects operation/null mismatches before validation.
    const std::string primaryProposalJson =
        R"({"schemaVersion":"proposal-submission.v2","summary":"Fix files","changes":[)"
        R"({"change_id":"create-notes","operation":"create","relative_path":"NOTES.md",)"
        R"("source_path":null,"proposed_content":"notes"},)"
        R"({"change_id":"modify-main","operation":"modify","relative_path":"src/Main.qml",)"
        R"("source_path":null,)"
        R"("proposed_content":"import QtQuick\nItem { visible: true }\n"}]})";

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-propose", primaryProposalJson)));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    ProviderAgentSessionRequest capturedRepairRequest;
    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->capturedBeginRequest = &capturedRepairRequest;
    // Repair preserves NOTES.md and correctly drops the modify-main change,
    // since src/Main.qml genuinely does not exist.
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-propose-2",
            R"({"schemaVersion":"proposal-submission.v2",)"
            R"("summary":"Add notes; Main.qml does not exist yet.","changes":[)"
            R"({"change_id":"create-notes","operation":"create","relative_path":"NOTES.md",)"
            R"("source_path":null,"proposed_content":"notes"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(fx.sessionFactory.createCalls == 2);

    const std::string& repaired = capturedRepairRequest.userContent;
    // (1) fresh-session statement.
    assert(repaired.find("fresh session") != std::string::npos);
    // (2) complete original allocation verbatim.
    assert(repaired.find("Task ID: alpha") != std::string::npos);
    assert(repaired.find("- NOTES.md") != std::string::npos);
    assert(repaired.find("- src/Main.qml") != std::string::npos);
    assert(repaired.find("Add notes and update Main.qml.") != std::string::npos);
    // (3) every validation finding, not only the first.
    assert(repaired.find("proposal.missing_hash_evidence") != std::string::npos);
    assert(repaired.find("proposal.invariant_violated") != std::string::npos);
    // (4) previous attempt inside a clearly delimited untrusted block.
    assert(repaired.find("BEGIN PREVIOUS ATTEMPT (UNTRUSTED)") != std::string::npos);
    assert(repaired.find("END PREVIOUS ATTEMPT (UNTRUSTED)") != std::string::npos);
    assert(repaired.find("modify-main") != std::string::npos);
    // (6) terminal tool-call requirement.
    assert(repaired.find("propose_change_set") != std::string::npos);
}

// Reproduces the real incident (real Run 112967a7-2c44-4145-884a-4822f1c1e101):
// three independent Create changes each carried expected_original_hash set to
// sha256Hex("") - the model reasoning "a new file has no prior content, so
// I'll hash empty content" instead of omitting the field entirely - and a
// bounded repair attempt reproduced the exact same field verbatim, proving
// the wire contract itself (not prompt wording) was the problem. Under
// proposal-submission.v2, expected_original_hash is not a recognized field at
// all, so this is now caught structurally by the parser as
// proposal.unexpected_field before any per-change validation ever runs - a
// stronger, earlier rejection than the old proposal.invariant_violated path,
// and still repair-eligible (see isModelFormatError()) so a corrected
// resubmission recovers in one bounded retry. Reproduces one
// Create+forbidden-hash change (sufficient to prove the fix; the full
// four-change case is the same mechanism repeated).
void testRepairPromptCorrectsCreateWithForbiddenHashField()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    const std::string emptyContentHash = sha256Hex("");
    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1",
            std::string(R"({"schemaVersion":"proposal-submission.v2",)")
            + R"("summary":"Add a new component","changes":[)"
            + R"({"change_id":"add-widget","operation":"create",)"
            + R"("relative_path":"qml/Widget.qml","source_path":null,)"
            + R"("expected_original_hash":")"
            + emptyContentHash
            + R"(","proposed_content":"import QtQuick\nItem {}\n"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    ProviderAgentSessionRequest capturedRepairRequest;
    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->capturedBeginRequest = &capturedRepairRequest;
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-2",
            R"({"schemaVersion":"proposal-submission.v2","summary":"Add a new component","changes":[)"
            R"({"change_id":"add-widget","operation":"create",)"
            R"("relative_path":"qml/Widget.qml","source_path":null,)"
            R"("proposed_content":"import QtQuick\nItem {}\n"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(fx.sessionFactory.createCalls == 2);
    // The proposal that actually landed never carries a hash - Create is
    // always exempt in this contract.
    assert(!outcome.proposal->changes.front().expectedOriginalHash.has_value());

    const std::string& repaired = capturedRepairRequest.userContent;
    assert(repaired.find("proposal.unexpected_field") != std::string::npos);
    // The dedicated forbidden-field guidance, not the generic "you probably
    // wrote prose instead of calling the tool" fallback.
    assert(repaired.find("no hash field of any kind in this contract") != std::string::npos);
}

// L6-F1 (R3/R4): proposed_content is the desired file text and nothing else. Through the REAL runner, validator and proposal store, every
// byte of the argument value arrives unchanged: a legitimate JSON text that looks like a workspace_read_file envelope is NOT unwrapped or
// rejected, a real LF stays one LF and a literal backslash+n stays two characters, quotes, backslashes and Unicode survive, and no byte
// is added. The expected texts are built here, independently of the store; the arguments are serialized by nlohmann (the transport).
// This proves the product path does not rewrite content; it says nothing about what a model chooses to send.
void testProposedContentBytesArriveUnchangedThroughTheRealRunnerAndStore()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    const std::string backslash(1, static_cast<char>(0x5C));
    const std::string seedLikeEnvelope = nlohmann::json {{"content", "SEED-LABEL\n"}, {"encoding", "utf-8"}, {"relativePath", "seed.txt"}, {"sizeBytes", 11}, {"truncated", false}}.dump();
    const std::vector<std::pair<std::string, std::string>> wanted {
        {"data/envelope-like.json", seedLikeEnvelope},                                   // legitimate JSON text: kept byte for byte, 3 keys of a read envelope inside
        {"data/real-lf.txt", "first line\nsecond line\n"},                               // a real LF (0x0A), final LF kept
        {"data/literal-backslash-n.txt", "a" + backslash + "nb"},                       // the two characters backslash, n - NOT a line break
        {"data/quotes-and-backslashes.txt", "say \"hi\" " + backslash + backslash + " done " + backslash},
        {"data/unicode.txt", std::string("caf\xC3\xA9 ") + "\xE4\xB8\xAD" + " " + "\xF0\x9F\x98\x80" + "\n"},
        {"data/spaces.txt", "  leading and trailing  \n\n"},
    };
    nlohmann::json changes = nlohmann::json::array();
    int index = 0;
    for (const auto& [path, content] : wanted) {
        changes.push_back(nlohmann::json {{"change_id", "c" + std::to_string(++index)}, {"operation", "create"}, {"relative_path", path}, {"source_path", nullptr}, {"proposed_content", content}});
    }
    const std::string arguments = nlohmann::json {{"schemaVersion", "proposal-submission.v2"}, {"summary", "Byte transport"}, {"changes", changes}}.dump();

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(proposeChangeSetToolCallResponse(0, "call-1", arguments)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);
    assert(outcome.success && outcome.proposal.has_value() && outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(outcome.proposal->changes.size() == wanted.size());
    for (std::size_t at = 0; at < wanted.size(); ++at) {
        const auto& change = outcome.proposal->changes[at];
        assert(change.relativePath == fs::path(wanted[at].first));
        const auto stored = changeProposals.readProposedContent(outcome.proposal->changeSetId, change.changeId);
        assert(stored.success());
        // byte-exact and of exactly the expected length: nothing unwrapped, unescaped twice, trimmed or appended
        assert(stored.value() == wanted[at].second && stored.value().size() == wanted[at].second.size());
    }
    // the two look-alikes are really different byte strings in the store: a real LF (1 byte) versus backslash+n (2 bytes)
    const auto lf = changeProposals.readProposedContent(outcome.proposal->changeSetId, outcome.proposal->changes[1].changeId);
    const auto literal = changeProposals.readProposedContent(outcome.proposal->changeSetId, outcome.proposal->changes[2].changeId);
    assert(lf.success() && literal.success());
    assert(lf.value().find('\n') != std::string::npos && literal.value().find('\n') == std::string::npos && literal.value().size() == 4);
    // the workspace is untouched: a proposal, never a write
    assert(!fs::exists(workspace.path / "data"));
}

// MANIFEST_EXECUTION_CORRECTNESS_FIX_PLAN.md Package 3, reproducing run
// 29caea1c-b8d8-47bc-81ec-1b60c10e8d1c: the primary proposal is Rejected
// while still containing a concrete, non-empty change (create README.md,
// which already exists). The repair session inspects the workspace (a real
// tool call, so it is not the already-covered zero-evidence case) but then
// abandons the rejected change entirely and reports an empty NoChangesNeeded
// instead of correcting it. This must fail rather than be laundered into a
// successful no-op.
void testRepairAbandoningRejectedChangesFailsInstead()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("README.md", "existing content");
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1",
            R"({"schemaVersion":"proposal-submission.v2","summary":"Create README","changes":[{)"
            R"("change_id":"create-readme","operation":"create",)"
            R"("relative_path":"README.md","source_path":null,"proposed_content":"new"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "call-list")));
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(1, R"({"schemaVersion":"proposal-submission.v2",)"
            R"("summary":"README already has the desired content.","changes":[]})")));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(!outcome.success);
    assert(!outcome.cancelled);
    assert(outcome.repairAttempted);
    assert(outcome.errorCode == "proposal.repair_abandoned_changes");
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::NoChangesNeeded);
    assert(outcome.proposal->changes.empty());
    assert(fx.sessionFactory.createCalls == 2);

    // Both attempts remain durably persisted and linked - the repair's row
    // supersedes the original Rejected, non-empty attempt; it must never be
    // silently dropped just because the task ultimately failed.
    assert(outcome.proposal->supersedesChangeSetId.has_value());
    const auto firstAttempt = changeProposals.findChangeSet(*outcome.proposal->supersedesChangeSetId);
    assert(firstAttempt.success());
    assert(firstAttempt.value().state == ChangeSetState::Rejected);
    assert(!firstAttempt.value().changes.empty());
    bool foundCreateTargetExists = false;
    for (const auto& f : firstAttempt.value().validationFindings) {
        if (f.code == "proposal.create_target_exists") { foundCreateTargetExists = true; break; }
    }
    assert(foundCreateTargetExists);
}

void testToolUseThenStop()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "call-1")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(1, kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(fx.executor.callCount == 1);
}

void testMaxTurnsBudgetFailsClosed()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    // A single ToolUse turn with 3 calls against a request whose
    // maxTotalToolCalls is set to 2 exceeds the budget on the first turn.
    ProviderAgentTurnResponse overBudget = toolUseResponse(0, "call-1");
    AgentToolCall second;
    second.callId = "call-2";
    second.toolName = "workspace_read_file";
    second.argumentsJson = R"({"path":"README.md"})";
    second.turnIndex = 0;
    AgentToolCall third = second;
    third.callId = "call-3";
    overBudget.toolCalls = {overBudget.toolCalls.front(), second, third};
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(overBudget));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeRequest(workspace.path);
    request.sessionRequest.maxTotalToolCalls = 2;

    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);

    assert(!outcome.success);
    assert(!outcome.cancelled);
    assert(outcome.errorCode == "run.tool_call_budget_exceeded");
    assert(!outcome.proposal.has_value());
}

// The real production regression this repair path targets: the model wrote
// prose instead of calling propose_change_set (proposal.parse_error, a
// format error), gets exactly one repair session that this time calls the
// tool correctly.
void testFormatErrorTriggersOneRepairRetry()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, "I can't create folders with read-only tools. Please run mkdir yourself.")));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    SessionCallLog repairLog;
    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->log = &repairLog;
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1",
            R"({"schemaVersion":"proposal-submission.v2","summary":"Add a notes file.","changes":[{)"
            R"("change_id":"create-notes","operation":"create",)"
            R"("relative_path":"NOTES.md","source_path":null,"proposed_content":"notes"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(fx.sessionFactory.createCalls == 2);
    // A2 sites 1 + 3 (Runner primary and the rejected-proposal repair session)
    requireModelRefsEqualBeginRequests(fx.sessionFactory, 2);
    assert(fx.sessionFactory.began.contents[1].find("Call the propose_change_set tool now") != std::string::npos);
    assert(repairLog.beginCalls == 1);
}

// A model that proposes creating a file which already exists on disk (the
// exact real-world rejection found auditing production logs on 2026-07-26,
// where 32 otherwise-correct changes were rejected alongside this one stale
// belief) gets the same one-shot repair treatment as a parse-format error.
void testCreateTargetExistsTriggersRepairRetry()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("README.md", "existing content");
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1",
            R"({"schemaVersion":"proposal-submission.v2","summary":"Create README","changes":[{)"
            R"("change_id":"create-readme","operation":"create",)"
            R"("relative_path":"README.md","source_path":null,"proposed_content":"new"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1",
            R"({"schemaVersion":"proposal-submission.v2","summary":"Add a notes file.","changes":[{)"
            R"("change_id":"create-notes","operation":"create",)"
            R"("relative_path":"NOTES.md","source_path":null,"proposed_content":"notes"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(fx.sessionFactory.createCalls == 2);
}

// A finding that reflects another agent's concurrent claim on the same run
// (proposal.cross_agent_conflict) must NOT trigger the repair retry: the
// model's own output was otherwise fine, and re-prompting it alone cannot
// resolve a conflict with a *different* agent's work.
void testCrossAgentConflictFindingDoesNotTriggerRepair()
{
    Fixture fx;
    TempDir workspace;
    RunPathClaimRegistry registry;
    // Simulate a different agent in the same run already owning this path.
    const auto preClaim = registry.tryClaim(
        "run-1", "other-agents-changeset", {{"src/shared.cpp", "other-change"}});
    assert(preClaim.claimed);

    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals(&registry);
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1",
            R"({"schemaVersion":"proposal-submission.v2","summary":"Create shared.cpp","changes":[{)"
            R"("change_id":"create-shared","operation":"create",)"
            R"("relative_path":"src/shared.cpp","source_path":null,"proposed_content":"mine"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    // A Rejected proposal is a durably-persisted record, never a successful
    // task outcome - see AgentToolTurnLoopOutcome::success's doc comment.
    assert(!outcome.success);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::Rejected);
    assert(outcome.errorCode == "proposal.cross_agent_conflict");
    assert(outcome.errorMessage.find("change 'other-change'") != std::string::npos);
    assert(outcome.errorMessage.find("change set 'other-agents-changeset'")
        != std::string::npos);
    bool foundConflict = false;
    for (const auto& f : outcome.proposal->validationFindings) {
        if (f.code == "proposal.cross_agent_conflict") { foundConflict = true; break; }
    }
    assert(foundConflict);
    // No repair session was ever requested for this code.
    assert(fx.sessionFactory.createCalls == 1);
}

// Mandated fail-closed regression: proposal-submission.v2 has no hash field
// at all, so a fake/malicious provider that still tries to send the old
// expected_original_hash (from before this contract, or a deliberate
// attempt to smuggle a self-typed hash back in) must be rejected - both on
// the primary attempt (proposal.unexpected_field, caught structurally by the
// parser before any per-change validation) and, if the repair session
// repeats the exact same mistake, on the repair attempt too. Unlike a
// validation-finding rejection, a structural parse failure never persists a
// ProposedChangeSet at all (see ProposedChangeSetParser's "malformed output
// is NEVER stored as a proposal" contract) - outcome.proposal stays empty.
void testFakeProviderStillSendingOldHashFieldIsFailClosedRejected()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("src/Main.qml", "import QtQuick\nItem {}\n");
    FilesystemWorkspaceToolExecutor realExecutor;
    auto registry = ToolRegistry::createDefaultReadOnly();
    assert(registry.success());
    AgentToolExecutionService toolExecution(
        std::move(registry.value()), realExecutor, fx.toolSessions, fx.toolAudits, true);
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    const std::string fabricatedHash(64, 'f');
    const std::string proposalJson =
        std::string(R"({"schemaVersion":"proposal-submission.v2","summary":"Update Main.qml","changes":[{)")
        + R"("change_id":"modify-main","operation":"modify",)"
        + R"("relative_path":"src/Main.qml","source_path":null,"expected_original_hash":")"
        + fabricatedHash
        + R"(","proposed_content":"import QtQuick\nItem { visible: true }\n"}]})";

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-propose", proposalJson)));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    // The repair round (proposal.unexpected_field is repair-eligible) repeats
    // the exact same forbidden field, so the final outcome is deterministic.
    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-propose-2", proposalJson)));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(!outcome.success);
    assert(!outcome.cancelled);
    assert(outcome.repairAttempted);
    assert(outcome.errorCode == "proposal.unexpected_field");
    // Never laundered into a persisted (even Rejected) proposal record.
    assert(!outcome.proposal.has_value());
    assert(fx.sessionFactory.createCalls == 2);
}

// Mandated hash-preflight regression: a model that never calls
// workspace_hash_file at all (it structurally cannot supply a hash either,
// since proposal-submission.v2 has no such field) still gets a trusted hash
// for its Modify target - the Backend's own preflight
// (AgentToolTurnLoopRunner::preflightTrustedHashes) derives it from a real
// audited workspace_hash_file call the Backend makes itself, before
// validation ever runs, and the proposal reaches ReadyForReview in a single
// primary attempt with no repair needed.
void testModifyWithoutModelHashCallStillGetsTrustedHashFromPreflight()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("src/Main.qml", "import QtQuick\nItem {}\n");
    FilesystemWorkspaceToolExecutor realExecutor;
    auto registry = ToolRegistry::createDefaultReadOnly();
    assert(registry.success());
    AgentToolExecutionService toolExecution(
        std::move(registry.value()), realExecutor, fx.toolSessions, fx.toolAudits, true);
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    const std::string proposalJson =
        R"({"schemaVersion":"proposal-submission.v2","summary":"Update Main.qml","changes":[{)"
        R"("change_id":"modify-main","operation":"modify","relative_path":"src/Main.qml",)"
        R"("source_path":null,)"
        R"("proposed_content":"import QtQuick\nItem { visible: true }\n"}]})";

    // A single propose_change_set call, no workspace_hash_file call at all -
    // the model never even attempts to establish evidence itself.
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-propose", proposalJson)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(outcome.proposal->changes.size() == 1);
    assert(outcome.proposal->changes.front().expectedOriginalHash.has_value());
    assert(*outcome.proposal->changes.front().expectedOriginalHash
        == sha256Hex("import QtQuick\nItem {}\n"));
    // One provider terminal call plus one Backend-owned audited preflight.
    assert(outcome.totalToolCalls == 2);
    assert(outcome.successfulInspectionCalls == 1);
    assert(outcome.totalReturnedBytes > 0);
    const auto sessions = fx.toolSessions.listForRun("run-1");
    assert(sessions.success() && sessions.value().size() == 1);
    assert(sessions.value().front().totalCalls == 1);
    assert(sessions.value().front().totalReturnedBytes == outcome.totalReturnedBytes);
    const auto audits = fx.toolAudits.listForSession(
        sessions.value().front().sessionId);
    assert(audits.success() && audits.value().size() == 1);
    assert(audits.value().front().toolName == "workspace_hash_file");
    // No repair retry needed: the Backend's own preflight supplied evidence
    // the model never had to ask for.
    assert(fx.sessionFactory.createCalls == 1);
}

// Mandated hash-preflight dispatch test: Create must never trigger a
// preflight hash call; Modify and Rename's source must; two changes that
// resolve to the same subject path (here, a Modify's relativePath and a
// Rename's sourcePath both naming "shared.md") must dedupe to exactly one
// workspace_hash_file call, not two - and if Rename incorrectly used its own
// relativePath (the rename target) instead of sourcePath, this would show up
// as two distinct hashed paths instead of one shared one. Uses the fixture's
// AlwaysSucceedExecutor (no real filesystem) purely to observe the
// preflight's own dispatch decisions - the resulting proposal's own
// ReadyForReview/Rejected outcome is irrelevant here.
void testHashPreflightSkipsCreateAndDedupesSharedSubjectPaths()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    const std::string proposalJson =
        R"({"schemaVersion":"proposal-submission.v2","summary":"Mixed ops","changes":[)"
        R"({"change_id":"create-1","operation":"create","relative_path":"new.md",)"
        R"("source_path":null,"proposed_content":"hi"},)"
        R"({"change_id":"modify-1","operation":"modify","relative_path":"shared.md",)"
        R"("source_path":null,"proposed_content":"updated"},)"
        R"({"change_id":"rename-1","operation":"rename","relative_path":"target.md",)"
        R"("source_path":"shared.md","proposed_content":null}]})";

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-propose", proposalJson)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    std::stop_source ss;
    const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);
    (void)outcome;

    int hashCallCount = 0;
    for (const auto& [toolName, argsJson] : fx.executor.capturedCalls) {
        if (toolName != "workspace_hash_file") continue;
        ++hashCallCount;
        assert(argsJson.find(R"("path":"shared.md")") != std::string::npos);
    }
    assert(hashCallCount == 1);
}

void testHashPreflightRespectsTotalToolCallBudget()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("existing.txt", "baseline");
    FilesystemWorkspaceToolExecutor realExecutor;
    auto registry = ToolRegistry::createDefaultReadOnly();
    assert(registry.success());
    AgentToolExecutionService toolExecution(
        std::move(registry.value()), realExecutor, fx.toolSessions, fx.toolAudits, true);
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    const std::string proposalJson =
        R"({"schemaVersion":"proposal-submission.v2","summary":"Modify","changes":[)"
        R"({"change_id":"modify","operation":"modify","relative_path":"existing.txt",)"
        R"("source_path":null,"proposed_content":"updated"}]})";
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "terminal", proposalJson)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeRequest(workspace.path);
    request.sessionRequest.maxTotalToolCalls = 1; // consumed by terminal call
    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);

    assert(!outcome.success);
    assert(outcome.errorCode == "run.tool_call_budget_exceeded");
    assert(outcome.totalToolCalls == 1);
    const auto sessions = fx.toolSessions.listForRun("run-1");
    assert(sessions.success() && sessions.value().size() == 1);
    assert(sessions.value().front().state == AgentToolSessionState::Interrupted);
    assert(sessions.value().front().totalCalls == 0);
    const auto audits = fx.toolAudits.listForSession(sessions.value().front().sessionId);
    assert(audits.success() && audits.value().empty());
}

void testHashPreflightHonoursCancellationBeforeFilesystemDispatch()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("existing.txt", "baseline");
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    const std::string proposalJson =
        R"({"schemaVersion":"proposal-submission.v2","summary":"Modify","changes":[)"
        R"({"change_id":"modify","operation":"modify","relative_path":"existing.txt",)"
        R"("source_path":null,"proposed_content":"updated"}]})";
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "terminal", proposalJson)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    std::stop_source ss;
    ss.request_stop();
    const auto outcome = runner.run(
        makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);

    assert(!outcome.success);
    assert(outcome.cancelled);
    assert(fx.executor.callCount == 0);
}

void testRepairRehashesSamePathWithAttemptScopedEvidence()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("existing.txt", "baseline");
    FilesystemWorkspaceToolExecutor realExecutor;
    auto registry = ToolRegistry::createDefaultReadOnly();
    assert(registry.success());
    AgentToolExecutionService toolExecution(
        std::move(registry.value()), realExecutor, fx.toolSessions, fx.toolAudits, true);
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    const std::string proposalJson =
        R"({"schemaVersion":"proposal-submission.v2","summary":"Modify","changes":[)"
        R"({"change_id":"modify","operation":"modify","relative_path":"existing.txt",)"
        R"("source_path":null,"proposed_content":"updated"}]})";
    auto primary = std::make_unique<ScriptedProviderAgentSession>();
    primary->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "primary", proposalJson)));
    fx.sessionFactory.preparedSessions.push(std::move(primary));
    auto repair = std::make_unique<ScriptedProviderAgentSession>();
    repair->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "repair", proposalJson)));
    fx.sessionFactory.preparedSessions.push(std::move(repair));

    auto request = makeRequest(workspace.path);
    request.proposalTemplate.policy.allowedRoots = {fs::path("different-root")};
    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);

    assert(!outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.totalToolCalls == 4);
    assert(outcome.successfulInspectionCalls == 2);
    const auto sessions = fx.toolSessions.listForRun("run-1");
    assert(sessions.success() && sessions.value().size() == 1);
    assert(sessions.value().front().totalCalls == 2);
    const auto audits = fx.toolAudits.listForSession(sessions.value().front().sessionId);
    assert(audits.success() && audits.value().size() == 2);
    assert(std::all_of(audits.value().begin(), audits.value().end(),
        [](const AgentToolAuditRecord& audit) {
            return audit.toolName == "workspace_hash_file";
        }));
}

std::string typedNoChangesJson(
    std::string path = "README.md", std::string requirementId = "req-1")
{
    return std::string(R"({"schemaVersion":"manifest-worker-no-changes.v1","reason":"already_satisfied_in_baseline","summary":"The assigned requirement is already satisfied.","criterionEvidence":[{"requirementId":")")
        + requirementId
        + R"(","inspectedPath":")"
        + path
        + R"(","observation":"The required repository state is present."}]})";
}

void testTypedWorkerNoChangesRequiresSameAttemptEvidence()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto primary = std::make_unique<ScriptedProviderAgentSession>();
    primary->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "read-primary", "workspace_read_file", R"({"path":"README.md"})")));
    primary->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(1, "no-op-primary", kSubmitTaskNoChangesToolName,
            typedNoChangesJson("other.md"))));
    fx.sessionFactory.preparedSessions.push(std::move(primary));

    // Fresh repair cites the primary's README.md but performs no inspection
    // of its own. Attempt-scoped evidence must reset and reject it.
    auto repair = std::make_unique<ScriptedProviderAgentSession>();
    repair->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "no-op-repair", kSubmitTaskNoChangesToolName,
            typedNoChangesJson("README.md"))));
    fx.sessionFactory.preparedSessions.push(std::move(repair));

    auto request = makeRequest(workspace.path);
    request.requireTypedNoChangesTerminal = true;
    request.requiredRequirementIds = {"req-1"};
    request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(!outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.errorCode == "worker_no_changes.missing_inspection");
    assert(!outcome.proposal.has_value());
}

void testTypedWorkerNoChangesSucceedsWithoutEmptyProposalRecord()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "read", "workspace_read_file", R"({"path":"README.md"})")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(1, "no-op", kSubmitTaskNoChangesToolName,
            typedNoChangesJson())));
    fx.sessionFactory.preparedSessions.push(std::move(session));
    auto request = makeRequest(workspace.path);
    request.requireTypedNoChangesTerminal = true;
    request.requiredRequirementIds = {"req-1"};
    request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(outcome.success);
    assert(outcome.workerNoChanges.has_value());
    assert(!outcome.proposal.has_value());
    assert(outcome.workerNoChanges->inspectedRelativePaths
        == std::vector<std::string> {"readme.md"});
}

void testCreateMissingOutputCannotBecomeTypedNoChanges()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "stat", "workspace_stat_path", R"({"path":"missing.txt"})")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(1, "no-op", kSubmitTaskNoChangesToolName,
            typedNoChangesJson("missing.txt"))));
    fx.sessionFactory.preparedSessions.push(std::move(session));
    auto request = makeRequest(workspace.path);
    request.requireTypedNoChangesTerminal = true;
    request.requiredRequirementIds = {"req-1"};
    request.requiredOutputsByRequirement["req-1"] = {"missing.txt"};
    request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(!outcome.success);
    assert(outcome.errorCode == "worker_no_changes.required_output_missing");
    assert(!outcome.workerNoChanges.has_value());
}

void testMissingInspectOutputRepairsToConcreteCreateProposal()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto primary = std::make_unique<ScriptedProviderAgentSession>();
    primary->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "no-op-primary", kSubmitTaskNoChangesToolName,
            typedNoChangesJson("missing.txt"))));
    fx.sessionFactory.preparedSessions.push(std::move(primary));

    ProviderAgentSessionRequest capturedRepairRequest;
    auto repair = std::make_unique<ScriptedProviderAgentSession>();
    repair->capturedBeginRequest = &capturedRepairRequest;
    repair->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "create-repair",
            R"({"schemaVersion":"proposal-submission.v2",)"
            R"("summary":"Create the required missing output.","changes":[)"
            R"({"change_id":"create-required","operation":"create",)"
            R"("relative_path":"missing.txt","source_path":null,)"
            R"("proposed_content":"required content"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(repair));

    auto request = makeRequest(workspace.path);
    request.requireTypedNoChangesTerminal = true;
    request.requiredRequirementIds = {"req-1"};
    request.requiredOutputsByRequirement["req-1"] = {"missing.txt"};
    request.verificationKindsByRequirement["req-1"] =
        ExecutionVerificationKind::InspectPaths;
    request.proposalTemplate.policy.allowedRoots = {fs::path("missing.txt")};
    request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(!outcome.workerNoChanges.has_value());
    assert(fx.sessionFactory.createCalls == 2);
    // A2 sites 1 + 2 (Runner primary and the typed terminal repair session)
    requireModelRefsEqualBeginRequests(fx.sessionFactory, 2);
    assert(fx.sessionFactory.began.contents[1].find("One bounded terminal repair") != std::string::npos);
    assert(capturedRepairRequest.userContent.find(
        "worker_no_changes.required_output_missing") != std::string::npos);
    assert(capturedRepairRequest.userContent.find(
        "call propose_change_set with a create operation") != std::string::npos);
}

void testRepeatedNoChangesForMissingInspectOutputFailsWithoutProposal()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    for (const auto* callId : {"no-op-primary", "no-op-repair"}) {
        auto session = std::make_unique<ScriptedProviderAgentSession>();
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            toolCallResponse(0, callId, kSubmitTaskNoChangesToolName,
                typedNoChangesJson("missing.txt"))));
        fx.sessionFactory.preparedSessions.push(std::move(session));
    }

    auto request = makeRequest(workspace.path);
    request.requireTypedNoChangesTerminal = true;
    request.requiredRequirementIds = {"req-1"};
    request.requiredOutputsByRequirement["req-1"] = {"missing.txt"};
    request.verificationKindsByRequirement["req-1"] =
        ExecutionVerificationKind::InspectPaths;
    request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);

    assert(!outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.errorCode == "worker_no_changes.required_output_missing");
    assert(!outcome.proposal.has_value());
    assert(!outcome.workerNoChanges.has_value());
    assert(fx.sessionFactory.createCalls == 2);
    // One Backend-owned stat for each fresh terminal attempt.
    assert(fx.executor.callCount == 2);
}

void testNoChangesRequiresEvidenceForEveryInspectOutput()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("README.md", "ready");
    workspace.writeFile("LICENSE", "ready");
    FilesystemWorkspaceToolExecutor realExecutor;
    auto registry = ToolRegistry::createDefaultReadOnly();
    assert(registry.success());
    AgentToolExecutionService toolExecution(
        std::move(registry.value()), realExecutor,
        fx.toolSessions, fx.toolAudits, true);
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "read", "workspace_read_file",
            R"({"path":"README.md"})")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(1, "no-op", kSubmitTaskNoChangesToolName,
            typedNoChangesJson())));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeRequest(workspace.path);
    request.requireTypedNoChangesTerminal = true;
    request.requiredRequirementIds = {"req-1"};
    request.requiredOutputsByRequirement["req-1"] = {"README.md", "LICENSE"};
    request.verificationKindsByRequirement["req-1"] =
        ExecutionVerificationKind::InspectPaths;
    request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);

    assert(!outcome.success);
    assert(outcome.errorCode == "worker_no_changes.required_output_uninspected");
    assert(!outcome.workerNoChanges.has_value());
}

void testCommandBackedRequirementsRemainForBackendVerifier()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("README.md", "ready");
    FilesystemWorkspaceToolExecutor realExecutor;
    auto registry = ToolRegistry::createDefaultReadOnly();
    assert(registry.success());
    AgentToolExecutionService toolExecution(
        std::move(registry.value()), realExecutor,
        fx.toolSessions, fx.toolAudits, true);
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "read", "workspace_read_file",
            R"({"path":"README.md"})")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(1, "no-op", kSubmitTaskNoChangesToolName,
            typedNoChangesJson("README.md", "inspect"))));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeRequest(workspace.path);
    request.requireTypedNoChangesTerminal = true;
    request.requiredRequirementIds = {"inspect", "build", "lint"};
    request.requiredOutputsByRequirement["inspect"] = {"README.md"};
    request.requiredOutputsByRequirement["build"] = {"build-log"};
    request.requiredOutputsByRequirement["lint"] = {"qml-lint-log"};
    request.verificationKindsByRequirement["inspect"] =
        ExecutionVerificationKind::InspectPaths;
    request.verificationKindsByRequirement["build"] =
        ExecutionVerificationKind::CMakeBuild;
    request.verificationKindsByRequirement["lint"] =
        ExecutionVerificationKind::QmlLint;
    request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.workerNoChanges.has_value());
    assert(outcome.workerNoChanges->criterionEvidence.size() == 1);
    assert(outcome.workerNoChanges->criterionEvidence.front().requirementId == "inspect");
    assert(fx.sessionFactory.createCalls == 1);
}

// ---------------------------------------------------------------------
// AG-15: same-attempt required-read gate and audited scope expansion.
// ---------------------------------------------------------------------

// A worker that reads every one of its task's requiredReadPathKeys before
// proposing is accepted with no repair needed - the ordinary, unpenalized
// path.
void testSameAttemptReadGatePassesWhenRequiredPathRead()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "call-1")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(1, "call-2", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeRequest(workspace.path);
    // AlwaysSucceedExecutor always reports relativePath "README.md" for a
    // read-style call - see its own doc comment.
    request.requiredReadPathKeys = {"readme.md"};
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(!outcome.repairAttempted);
    assert(fx.sessionFactory.createCalls == 1);
}

// A worker that proposes without reading a required path gets exactly one
// bounded repair; if the repair session actually reads it, the repaired
// proposal is accepted.
void testSameAttemptReadGateTriggersRepairThenSucceeds()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    SessionCallLog repairLog;
    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->log = &repairLog;
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "call-1")));
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(1, "call-2", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    auto request = makeRequest(workspace.path);
    request.requiredReadPathKeys = {"readme.md"};
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(fx.sessionFactory.createCalls == 2);
    assert(repairLog.beginCalls == 1);
}

// A worker whose one-shot repair STILL never reads the required path is a
// hard, terminal failure with the stable diagnostic code - no second repair
// is scheduled, and the durably-persisted primary proposal is superseded by
// the (also-gated) repaired one rather than silently accepted.
void testSameAttemptReadGateFailsAfterRepairStillMissing()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    auto request = makeRequest(workspace.path);
    request.requiredReadPathKeys = {"readme.md"};
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);

    assert(!outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.errorCode == "workspace_scope.required_read_not_inspected");
    assert(fx.sessionFactory.createCalls == 2);
}

// A worker that discovers a genuine additional dependency mid-attempt can
// call request_scope_expansion for a required_read role; the approval
// widens the effective required-read set for THIS attempt, so it must still
// actually read the newly-approved path before its proposal is accepted -
// an unread approved expansion triggers the exact same repair/failure path
// as a statically-declared required-read path.
void testScopeExpansionApprovedRequiredReadMustBeReadBeforeAccepted()
{
    PathEchoFixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    InMemoryRunWorkspaceScopeRepository scopeRepository;
    RunWorkspaceScopeService scopeService(scopeRepository);
    ExecutionManifest scopeManifest;
    scopeManifest.runId = "run-1";
    ExecutionManifestTask scopeTask;
    scopeTask.id = "task-1";
    scopeTask.objective = "Test bounded expansion";
    scopeTask.role = "worker";
    scopeTask.requestedCapability = WorkspaceCapability::Propose;
    scopeManifest.tasks = {std::move(scopeTask)};
    WorkspaceBaselineSnapshot scopeBaseline;
    scopeBaseline.files.push_back({"extra.md", 5, "hash-extra"});
    assert(scopeService.freezeForManifest("run-1", scopeManifest, scopeBaseline).success());

    // Primary attempt: requests the expansion, then proposes without ever
    // reading the newly-approved path - must be rejected into repair.
    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "read-before-expansion", "workspace_read_file",
            R"({"path":"extra.md"})")));
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(1, "expand-1", kRequestScopeExpansionToolName,
            R"({"relativePath":"extra.md","role":"required_read","reason":"needed for context"})")));
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(2, "call-1", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    // Repair attempt: re-requests the expansion (its own attempt-scoped
    // approvals start empty too), actually reads extra.md this time, then
    // proposes successfully.
    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "expand-2", kRequestScopeExpansionToolName,
            R"({"relativePath":"extra.md","role":"required_read","reason":"needed for context"})")));
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(1, "read-1", "workspace_read_file", R"({"path":"extra.md"})")));
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(2, "call-2", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    auto request = makeRequest(workspace.path);
    request.runWorkspaceScopeService = &scopeService;
    request.runId = "run-1";
    request.taskId = "task-1";
    request.scopeBaseline = scopeBaseline;
    request.policy.allowedRoots = {"README.md"};
    request.policy.allowedRootsAreExactPaths = true;
    request.scopeExpansionPolicy = AgentToolExecutionService::buildPolicy(workspace.path);
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);

    assert(outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.proposal.has_value());
    assert(outcome.proposal->state == ChangeSetState::ReadyForReview);

    const auto expansions = scopeService.listExpansionsForRun("run-1");
    assert(expansions.success());
    assert(expansions.value().size() == 1);
    assert(expansions.value().front().relativePath == "extra.md");
    assert(expansions.value().front().taskId == "task-1");
    assert(fx.executor.authorized == std::vector<bool>({false, true}));
}

void testRunWideBudgetPreventsWorkerThirteenthProviderRequest()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    SessionCallLog log;
    ProviderAgentSessionRequest capturedBeginRequest;
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->log = &log;
    session->capturedBeginRequest = &capturedBeginRequest;
    for (std::size_t i = 0; i < 13; ++i) {
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            toolUseResponse(i, "call-" + std::to_string(i))));
    }
    fx.sessionFactory.preparedSessions.push(std::move(session));

    ProviderExecutionBudgetPolicy policy;
    policy.maxTurns = 12;
    policy.maxRequestTimeMs = 25;
    auto guard = std::make_shared<ProviderSessionBudgetGuard>(policy);
    auto request = makeRequest(workspace.path);
    request.providerBudgetGuard = guard;

    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(!outcome.success);
    assert(outcome.errorCode == "provider_budget.turn_limit_reached");
    assert(log.beginCalls == 1);
    assert(log.submitCalls == 11);
    assert(guard->usage().turnsStarted == 12);
    assert(guard->usage().turnsCompleted == 12);
    assert(capturedBeginRequest.turnTimeout == std::chrono::milliseconds(25));
}

// A scope-expansion request for a globally denied path (a secret file, here)
// is rejected by RunWorkspaceScopeService and never becomes part of the
// effective required-read set - the turn loop keeps running (the tool call
// itself is not terminal) and a proposal needing no other reads still
// succeeds normally.
void testScopeExpansionRejectsDeniedPathAndProposalStillSucceeds()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    InMemoryRunWorkspaceScopeRepository scopeRepository;
    RunWorkspaceScopeService scopeService(scopeRepository);
    ExecutionManifest scopeManifest;
    scopeManifest.runId = "run-1";
    ExecutionManifestTask scopeTask;
    scopeTask.id = "task-1";
    scopeTask.objective = "Test denied expansion";
    scopeTask.role = "worker";
    scopeTask.requestedCapability = WorkspaceCapability::Propose;
    scopeManifest.tasks = {std::move(scopeTask)};
    assert(scopeService.freezeForManifest(
        "run-1", scopeManifest, WorkspaceBaselineSnapshot {}).success());

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "expand-1", kRequestScopeExpansionToolName,
            R"({"relativePath":".env","role":"required_read","reason":"looks interesting"})")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(1, "call-1", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeRequest(workspace.path);
    request.runWorkspaceScopeService = &scopeService;
    request.runId = "run-1";
    request.taskId = "task-1";
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);

    assert(outcome.success);
    assert(!outcome.repairAttempted);

    const auto expansions = scopeService.listExpansionsForRun("run-1");
    assert(expansions.success());
    assert(expansions.value().empty());
}

// ---------------------------------------------------------------------
// Worker capacity fairness: reservation owner accounting and Backend-forced
// terminal turns (AgentToolTurnLoopRequest::budgetReservationOwner /
// forceTerminalOnFinalTaskTurn).
// ---------------------------------------------------------------------

std::shared_ptr<ProviderSessionBudgetGuard> reservedGuard(
    std::uint64_t maxTurns, const std::string& owner, std::uint64_t reserved)
{
    ProviderExecutionBudgetPolicy policy;
    policy.maxTurns = maxTurns;
    auto guard = std::make_shared<ProviderSessionBudgetGuard>(policy);
    assert(guard->reserveTurns({{owner, reserved}}).success());
    return guard;
}

AgentToolTurnLoopRequest makeForcedTerminalRequest(
    const fs::path& workspaceRoot, std::shared_ptr<ProviderSessionBudgetGuard> guard)
{
    auto request = makeRequest(workspaceRoot);
    request.providerBudgetGuard = std::move(guard);
    request.budgetReservationOwner = "owner";
    request.forceTerminalOnFinalTaskTurn = true;
    return request;
}

// The turn that is the LAST one the owner may start is Backend-forced to a
// terminal-only, single-call policy; every earlier turn stays unrestricted.
// With only propose_change_set advertised, exactly that one tool is allowed
// (the adapters then force it by name); with the typed no-op terminal also
// advertised, both terminals are allowed (required/any within that set).
void testFinalOwnerTurnIsForcedToTerminalOnlyPolicy()
{
    {
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

        std::vector<std::optional<NextTurnToolPolicy>> policies;
        auto session = std::make_unique<ScriptedProviderAgentSession>();
        session->capturedPolicies = &policies;
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            toolUseResponse(0, "c0")));
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            toolUseResponse(1, "c1")));
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            proposeChangeSetToolCallResponse(2, "c2", kSimpleProposal)));
        fx.sessionFactory.preparedSessions.push(std::move(session));

        const auto outcome = runner.run(
            makeForcedTerminalRequest(workspace.path, reservedGuard(3, "owner", 3)),
            {}, nullptr, nullptr);
        assert(outcome.success);
        assert(policies.size() == 2);
        assert(!policies[0].has_value());   // 2 turns still available after this one
        assert(policies[1].has_value());    // the owner's last turn
        assert(policies[1]->allowedToolNames
            == std::vector<std::string>({kProposeChangeSetToolName}));
        assert(policies[1]->disallowParallelToolCalls);
    }
    {
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

        std::vector<std::optional<NextTurnToolPolicy>> policies;
        auto session = std::make_unique<ScriptedProviderAgentSession>();
        session->capturedPolicies = &policies;
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            toolUseResponse(0, "c0")));
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            proposeChangeSetToolCallResponse(1, "c1", kSimpleProposal)));
        fx.sessionFactory.preparedSessions.push(std::move(session));

        auto request = makeForcedTerminalRequest(workspace.path, reservedGuard(2, "owner", 2));
        request.requireTypedNoChangesTerminal = true;
        request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
        const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
        assert(outcome.success);
        assert(policies.size() == 1 && policies[0].has_value());
        // The typed no-change terminal is advertised, yet the LAST turn still allows only
        // propose_change_set: a multi-tool "any" policy is not enforceable on the wire (Claude
        // kept calling inspection tools on it in Real Runs ee528eed and 8b23fbba), a single tool
        // is forced by name on both adapters. The shape of the failed task-c: no
        // plannedCreatePaths, two terminals advertised.
        assert(policies[0]->allowedToolNames
            == std::vector<std::string>({kProposeChangeSetToolName}));
        assert(policies[0]->disallowParallelToolCalls);
    }
}

// Inspect mode has exactly one terminal: its forced final turn allows only
// submit_task_verification (named on the wire), never a proposal tool.
void testInspectModeForcesOnlyTheVerificationTerminalOnItsFinalTurn()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    std::vector<std::optional<NextTurnToolPolicy>> policies;
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->capturedPolicies = &policies;
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "c0")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(1, "c1", kSubmitTaskVerificationToolName,
            R"({"schemaVersion":"manifest-task-verification.v1","summary":"README inspected.",)"
            R"("criterionEvidence":[{"requirementId":"req","inspectedPath":"README.md",)"
            R"("observation":"The file exists.","status":"passed"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeForcedTerminalRequest(workspace.path, reservedGuard(2, "owner", 2));
    request.mode = AgentToolTurnLoopMode::Inspect;
    request.sessionRequest.tools = {submitTaskVerificationToolDefinition()};
    request.requiredRequirementIds = {"req"};
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(outcome.success);
    assert(outcome.taskVerification.has_value());
    assert(policies.size() == 1 && policies[0].has_value());
    assert(policies[0]->allowedToolNames
        == std::vector<std::string>({kSubmitTaskVerificationToolName}));
    assert(policies[0]->disallowParallelToolCalls);
}

// A non-terminal (inspection) tool call on a forced turn is rejected before it
// is executed or counted as an executed call, with a stable code.
void testNonTerminalToolOnForcedTurnIsRejectedBeforeExecution()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "c0")));
    // The forced final turn misbehaves: another workspace read.
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(1, "c1")));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    const auto outcome = runner.run(
        makeForcedTerminalRequest(workspace.path, reservedGuard(2, "owner", 2)),
        {}, nullptr, nullptr);
    assert(!outcome.success);
    assert(outcome.errorCode == kWorkerForcedTerminalViolationCode);
    assert(outcome.totalToolCalls == 1);
    assert(outcome.successfulInspectionCalls == 1);
    assert(!outcome.proposal.has_value());
}

// When the task's whole allowance is ONE turn, its first turn is already the
// last one: the policy has to ride on beginSession via firstTurnToolPolicy.
void testFirstTurnIsForcedWhenTheTaskAllocationIsOneTurn()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    ProviderAgentSessionRequest capturedBegin;
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->capturedBeginRequest = &capturedBegin;
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "c0", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    const auto outcome = runner.run(
        makeForcedTerminalRequest(workspace.path, reservedGuard(1, "owner", 1)),
        {}, nullptr, nullptr);
    assert(outcome.success);
    assert(capturedBegin.firstTurnToolPolicy.has_value());
    assert(capturedBegin.firstTurnToolPolicy->allowedToolNames
        == std::vector<std::string>({kProposeChangeSetToolName}));
    assert(capturedBegin.firstTurnToolPolicy->disallowParallelToolCalls);
}

// Without the force flag nothing changes for legacy callers: no policy is
// ever attached, no matter how few turns remain.
void testLegacyCallersNeverReceiveAForcedTerminalPolicy()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    std::vector<std::optional<NextTurnToolPolicy>> policies;
    ProviderAgentSessionRequest capturedBegin;
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->capturedPolicies = &policies;
    session->capturedBeginRequest = &capturedBegin;
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "c0")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(1, "c1", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeForcedTerminalRequest(workspace.path, reservedGuard(2, "owner", 2));
    request.forceTerminalOnFinalTaskTurn = false;
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(outcome.success);
    assert(!capturedBegin.firstTurnToolPolicy.has_value());
    assert(policies.size() == 1 && !policies[0].has_value());
}

// The bounded repair after rejected CONCRETE work may never be answered with a
// no-op, so its forced terminal set is exactly propose_change_set - the one
// case in which a single named tool is forced even though the typed no-op
// terminal is advertised.
void testRepairAfterRejectedConcreteWorkForcesTheSingleProposalTool()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("README.md", "existing content");
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto firstSession = std::make_unique<ScriptedProviderAgentSession>();
    firstSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1",
            R"({"schemaVersion":"proposal-submission.v2","summary":"Create README","changes":[{)"
            R"("change_id":"create-readme","operation":"create",)"
            R"("relative_path":"README.md","source_path":null,"proposed_content":"new"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(firstSession));

    ProviderAgentSessionRequest repairBegin;
    auto repairSession = std::make_unique<ScriptedProviderAgentSession>();
    repairSession->capturedBeginRequest = &repairBegin;
    repairSession->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-2", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(repairSession));

    auto request = makeForcedTerminalRequest(workspace.path, reservedGuard(2, "owner", 2));
    request.requireTypedNoChangesTerminal = true;
    request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(outcome.success && outcome.repairAttempted);
    assert(repairBegin.firstTurnToolPolicy.has_value());
    assert(repairBegin.firstTurnToolPolicy->allowedToolNames
        == std::vector<std::string>({kProposeChangeSetToolName}));
}

// ---------------------------------------------------------------------
// Worker no-op invariants and the final-turn guidance (3b), and the repair
// reservation owner (3a).
// ---------------------------------------------------------------------

const char* kEmptyProposal =
    R"({"schemaVersion":"proposal-submission.v2","summary":"Nothing to do.","changes":[]})";

// A task that declares plannedCreatePaths has no valid no-op. The typed no-change terminal is
// rejected by the loop with a stable code - even though a scripted session (standing in for an
// adapter that did not honour the policy) returned it - before any repair session or persisted
// proposal exists. The very same script succeeds for a task that creates nothing.
void testPlannedCreateRejectsTypedNoChangesWithoutRepairOrProposal()
{
    const auto script = [] {
        auto session = std::make_unique<ScriptedProviderAgentSession>();
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            toolCallResponse(0, "read", "workspace_read_file", R"({"path":"README.md"})")));
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            toolCallResponse(1, "no-op", kSubmitTaskNoChangesToolName, typedNoChangesJson())));
        return session;
    };
    const auto makeNoOpRequest = [](const fs::path& root, bool forbidden) {
        auto request = makeRequest(root);
        request.requireTypedNoChangesTerminal = true;
        request.noChangesForbidden = forbidden;
        request.requiredRequirementIds = {"req-1"};
        request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
        return request;
    };
    {
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        fx.sessionFactory.preparedSessions.push(script());
        const auto outcome = runner.run(
            makeNoOpRequest(workspace.path, /*forbidden=*/true), {}, nullptr, nullptr);
        assert(!outcome.success);
        assert(outcome.errorCode == kWorkerNoChangesPlannedCreateRequiredCode);
        assert(!outcome.workerNoChanges.has_value());
        assert(!outcome.proposal.has_value());
        assert(!outcome.repairAttempted && fx.sessionFactory.createCalls == 1);
    }
    {
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        fx.sessionFactory.preparedSessions.push(script());
        const auto outcome = runner.run(
            makeNoOpRequest(workspace.path, /*forbidden=*/false), {}, nullptr, nullptr);
        assert(outcome.success && outcome.workerNoChanges.has_value());
    }
}

// An empty propose_change_set must not become the bypass the typed terminal is closed to: for a
// planned-create task it is rejected with the same stable code, with and without the typed
// terminal required, before anything is persisted and without a repair session.
void testPlannedCreateRejectsEmptyProposeChangeSet()
{
    for (const bool requireTyped : {true, false}) {
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        auto session = std::make_unique<ScriptedProviderAgentSession>();
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            toolUseResponse(0, "read")));
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            proposeChangeSetToolCallResponse(1, "empty", kEmptyProposal)));
        fx.sessionFactory.preparedSessions.push(std::move(session));
        auto request = makeRequest(workspace.path);
        request.requireTypedNoChangesTerminal = requireTyped;
        request.noChangesForbidden = true;
        const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
        assert(!outcome.success);
        assert(outcome.errorCode == kWorkerNoChangesPlannedCreateRequiredCode);
        assert(!outcome.proposal.has_value());
        assert(!outcome.repairAttempted && fx.sessionFactory.createCalls == 1);
    }
}

// The bounded repair after a rejected proposal may not answer with a no-op either: an empty
// propose_change_set from the repair session is the same rejection (and the repair is spent).
void testPlannedCreateRepairCannotReturnAnEmptyChangeSet()
{
    Fixture fx;
    TempDir workspace;
    workspace.writeFile("README.md", "existing content");
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto primary = std::make_unique<ScriptedProviderAgentSession>();
    primary->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1",
            R"({"schemaVersion":"proposal-submission.v2","summary":"Create README","changes":[{)"
            R"("change_id":"create-readme","operation":"create",)"
            R"("relative_path":"README.md","source_path":null,"proposed_content":"new"}]})")));
    fx.sessionFactory.preparedSessions.push(std::move(primary));
    auto repair = std::make_unique<ScriptedProviderAgentSession>();
    repair->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-2", kEmptyProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(repair));

    auto request = makeRequest(workspace.path);
    request.requireTypedNoChangesTerminal = true;
    request.noChangesForbidden = true;
    request.sessionRequest.tools.push_back(submitTaskNoChangesToolDefinition());
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(!outcome.success && outcome.repairAttempted);
    assert(outcome.errorCode == kWorkerNoChangesPlannedCreateRequiredCode);
    assert(fx.sessionFactory.createCalls == 2);
    // A2 (a second proof of site 3): the rejected-proposal repair of a planned create
    requireModelRefsEqualBeginRequests(fx.sessionFactory, 2);
    assert(fx.sessionFactory.began.contents[1].find("Call the propose_change_set tool now") != std::string::npos);
}

// A planned-create task still succeeds with a concrete proposal.
void testPlannedCreateStillAcceptsAConcreteProposal()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "call-1", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));
    auto request = makeRequest(workspace.path);
    request.requireTypedNoChangesTerminal = true;
    request.noChangesForbidden = true;
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(outcome.success && outcome.proposal.has_value());
}

// A read outside the task's exact allow-list comes back with a small Backend-authored answer
// instead of the bare code: the exact allowed paths (bounded), whether every required read is
// done, what is still unread, and the next action - and it never echoes what the model sent.
void testDeniedReadCarriesBoundedBackendGuidance()
{
    PathEchoFixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    std::vector<std::vector<AgentToolResult>> delivered;
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->capturedResults = &delivered;
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(0, "denied-1", "workspace_read_file", R"({"path":"secret-looking.md"})")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(1, "read-1", "workspace_read_file", R"({"path":"README.md"})")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(2, "read-2", "workspace_read_file", R"({"path":"src/Panel.qml"})")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolCallResponse(3, "denied-2", "workspace_read_file", R"({"path":"docs/other.md"})")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(4, "propose", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeRequest(workspace.path);
    request.policy.allowedRoots = {"README.md", "src/Panel.qml"};
    request.policy.allowedRootsAreExactPaths = true;
    request.requiredReadPathKeys = {"readme.md", "src/panel.qml"};
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(outcome.success);
    assert(delivered.size() == 4);

    const auto& firstDenied = delivered[0].front();
    assert(!firstDenied.success && firstDenied.errorCode == "workspace_path.outside_allowed_roots");
    const auto first = nlohmann::json::parse(firstDenied.contentJson);
    assert(first.at("error") == "workspace_path.outside_allowed_roots");
    assert(first.at("allowedReadPaths") == nlohmann::json::array({"README.md", "src/Panel.qml"}));
    assert(first.at("requiredReadsComplete") == false);
    // Original case, in the task's own order - not the lowercased comparison keys.
    assert(first.at("unreadRequiredPaths") == nlohmann::json::array({"README.md", "src/Panel.qml"}));
    assert(first.at("nextAction") == "read_unreadRequiredPaths");
    assert(firstDenied.contentJson.find("secret-looking") == std::string::npos
        && "The guidance must never echo what the model sent");

    assert(delivered[1].front().success && delivered[1].front().contentJson.find("allowedReadPaths")
        == std::string::npos);

    const auto& secondDenied = delivered[3].front();
    assert(!secondDenied.success && secondDenied.errorCode == "workspace_path.outside_allowed_roots");
    const auto second = nlohmann::json::parse(secondDenied.contentJson);
    assert(second.at("requiredReadsComplete") == true);
    assert(second.at("unreadRequiredPaths").empty());
    assert(second.at("nextAction") == kProposeChangeSetToolName);
    assert(second.at("message").get<std::string>().find("propose_change_set")
        != std::string::npos);
}

std::shared_ptr<ProviderSessionBudgetGuard> twoOwnerGuard(
    std::uint64_t maxTurns, std::uint64_t primaryReserved, std::uint64_t repairReserved)
{
    ProviderExecutionBudgetPolicy policy;
    policy.maxTurns = maxTurns;
    auto guard = std::make_shared<ProviderSessionBudgetGuard>(policy);
    assert(guard->reserveTurns(
        {{"owner", primaryReserved}, {"retry:owner", repairReserved}}).success());
    return guard;
}

// The primary session is forced to its terminal turn by its OWN reservation. A protected repair
// reservation is another owner's: with no unreserved surplus the primary session can never lease
// a turn from it, however many it would like.
void testPrimarySessionIsForcedAtItsOwnReservationNotTheRepairOne()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    std::vector<std::optional<NextTurnToolPolicy>> policies;
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->capturedPolicies = &policies;
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "c0")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(1, "c1", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    const auto guard = twoOwnerGuard(5, /*primary=*/2, /*repair=*/3);
    auto request = makeForcedTerminalRequest(workspace.path, guard);
    request.budgetRepairReservationOwner = "retry:owner";
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(outcome.success);
    assert(policies.size() == 1 && policies[0].has_value());   // the primary's 2nd turn is its last
    assert(policies[0]->allowedToolNames
        == std::vector<std::string>({kProposeChangeSetToolName}));
    const auto repairReservation = guard->turnReservation("retry:owner");
    assert(repairReservation.has_value()
        && repairReservation->reserved == 3 && repairReservation->used == 0
        && "The primary session must not have touched the repair reservation");
}

// A fresh repair session is charged to the repair owner; the primary owner's unused reservation
// goes back to the shared surplus the moment the primary session is over.
void testRepairSessionIsChargedToTheRepairOwnerAndReturnsThePrimaryLeftover()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto primary = std::make_unique<ScriptedProviderAgentSession>();
    primary->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, "prose instead of a tool call")));
    fx.sessionFactory.preparedSessions.push(std::move(primary));
    ProviderAgentSessionRequest repairBegin;
    auto repair = std::make_unique<ScriptedProviderAgentSession>();
    repair->capturedBeginRequest = &repairBegin;
    repair->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "r0")));
    repair->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(1, "r1", kSimpleProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(repair));

    const auto guard = twoOwnerGuard(6, /*primary=*/3, /*repair=*/3);
    auto request = makeForcedTerminalRequest(workspace.path, guard);
    request.budgetRepairReservationOwner = "retry:owner";
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(outcome.success && outcome.repairAttempted);
    assert(!guard->turnReservation("owner").has_value()
        && "The primary owner's leftover must be returned when its session is over");
    const auto repairReservation = guard->turnReservation("retry:owner");
    assert(repairReservation.has_value() && repairReservation->used == 2);
    assert(guard->usage().turnsStarted == 3);
    // 6 - 3 started - 1 still reserved for the repair owner: the primary's two unused turns
    // are surplus again.
    assert(guard->unreservedTurnsRemaining() == 2);
}

// A provider that ignores tool_choice and simply Stops on a Backend-forced
// terminal-only turn (the MockEvents incident shape) is a policy violation,
// never a final answer to parse: same stable code as a non-terminal tool call,
// no repair, no proposal, and the bounded text stays on the outcome for audit.
void testStopOnForcedFinalTurnIsRejected()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "c0")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(1, "I will not call a tool.")));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    const auto outcome = runner.run(
        makeForcedTerminalRequest(workspace.path, reservedGuard(2, "owner", 2)),
        {}, nullptr, nullptr);
    assert(!outcome.success);
    assert(outcome.errorCode == kWorkerForcedTerminalViolationCode);
    assert(!outcome.proposal.has_value());
    assert(!outcome.repairAttempted);
    assert(outcome.finalText == "I will not call a tool.");
    assert(fx.sessionFactory.createCalls == 1);
}

void testStopOnForcedFirstTurnIsRejected()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    ProviderAgentSessionRequest capturedBegin;
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->capturedBeginRequest = &capturedBegin;
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, "")));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    const auto outcome = runner.run(
        makeForcedTerminalRequest(workspace.path, reservedGuard(1, "owner", 1)),
        {}, nullptr, nullptr);
    assert(capturedBegin.firstTurnToolPolicy.has_value());
    assert(!outcome.success);
    assert(outcome.errorCode == kWorkerForcedTerminalViolationCode);
    assert(!outcome.repairAttempted && fx.sessionFactory.createCalls == 1);
}

// The repair session obeys the same terminal policy as the primary attempt: an
// unforced primary Stop is parsed (and repaired once), but a Stop on the
// repair session's forced turn is a violation, not a second parse failure.
void testStopOnForcedRepairSessionTurnIsRejected()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    auto primary = std::make_unique<ScriptedProviderAgentSession>();
    primary->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, "prose instead of a tool call")));
    fx.sessionFactory.preparedSessions.push(std::move(primary));
    ProviderAgentSessionRequest repairBegin;
    auto repair = std::make_unique<ScriptedProviderAgentSession>();
    repair->capturedBeginRequest = &repairBegin;
    repair->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        stopResponse(0, "still prose")));
    fx.sessionFactory.preparedSessions.push(std::move(repair));

    const auto outcome = runner.run(
        makeForcedTerminalRequest(workspace.path, reservedGuard(2, "owner", 2)),
        {}, nullptr, nullptr);
    assert(repairBegin.firstTurnToolPolicy.has_value());
    assert(!outcome.success);
    assert(outcome.repairAttempted);
    assert(outcome.errorCode == kWorkerForcedTerminalViolationCode);
    assert(fx.sessionFactory.createCalls == 2);
    // A2: the repair session of a forced-terminal violation is also asked for with the identity of its begin request
    requireModelRefsEqualBeginRequests(fx.sessionFactory, 2);
}

// Run 80f904ed (2026-10-20): a retry attempt spent the Run's turns on one-call-per-turn reads; its
// Backend-forced last turn produced an empty change set and the task failed as "an empty change
// set is not a worker no-change submission", hiding that the turns had run out.
AgentToolTurnLoopOutcome runForcedFinalWithEmptyChangeSet(
    const std::string& owner, std::uint64_t reservedTurns, std::uint64_t sessionMaxTurns)
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        toolUseResponse(0, "read")));
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(1, "empty", kEmptyProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(session));
    auto request = makeForcedTerminalRequest(
        workspace.path, reservedGuard(reservedTurns, owner, reservedTurns));
    request.budgetReservationOwner = owner;
    request.requireTypedNoChangesTerminal = true;
    request.sessionRequest.maxTurns = sessionMaxTurns;
    return runner.run(std::move(request), {}, nullptr, nullptr);
}

void testEmptyChangeSetOnTheForcedLastTurnReportsTheExhaustedAllocation()
{
    const auto outcome = runForcedFinalWithEmptyChangeSet("owner", 2, 12);
    assert(!outcome.success && !outcome.proposal.has_value());
    assert(outcome.errorCode == "worker.turn_budget_exhausted");
    const auto& message = outcome.errorMessage;
    assert(message.find("primary attempt") != std::string::npos);
    assert(message.find("session turn 2 of 12") != std::string::npos);
    assert(message.find("task allocation 2 of 2 reserved turn(s) used") != std::string::npos);
    assert(message.find("Run 2 of 2 turn(s) started") != std::string::npos);
    assert(message.find("the task's turn allocation ran out") != std::string::npos);
    assert(message.find("session turn limit") == std::string::npos);
    assert(message.find("Secondary: proposal.empty_changes_requires_no_changes_terminal")
        != std::string::npos);
}

void testEmptyChangeSetOnTheSessionLimitTurnNamesTheSessionLimit()
{
    // A large allocation: only the session's own turn limit forces the last turn.
    const auto outcome = runForcedFinalWithEmptyChangeSet("owner", 6, 2);
    assert(!outcome.success);
    assert(outcome.errorCode == "worker.turn_budget_exhausted");
    assert(outcome.errorMessage.find("session turn 2 of 2") != std::string::npos);
    assert(outcome.errorMessage.find("the session turn limit was reached") != std::string::npos);
    assert(outcome.errorMessage.find("allocation ran out") == std::string::npos);
}

void testAllocationAndSessionLimitReachedTogetherAreBothNamed()
{
    const auto outcome = runForcedFinalWithEmptyChangeSet("owner", 2, 2);
    assert(!outcome.success && outcome.errorCode == "worker.turn_budget_exhausted");
    assert(outcome.errorMessage.find("the task's turn allocation ran out together with the "
                                     "session turn limit")
        != std::string::npos);
}

// The one typed repair session is charged to the protected retry reservation, but the message
// still names the phase of the ATTEMPT it belongs to.
void testExhaustionInARepairSessionNamesTheRepairSession()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);

    // The primary session voluntarily submits an empty set (its turn is not the last one), so the
    // typed terminal repair starts; that repair's own forced last turn is empty again.
    auto primary = std::make_unique<ScriptedProviderAgentSession>();
    primary->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(0, "p0", kEmptyProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(primary));
    auto repair = std::make_unique<ScriptedProviderAgentSession>();
    repair->responses.push(common::Result<ProviderAgentTurnResponse>::ok(toolUseResponse(0, "r0")));
    repair->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
        proposeChangeSetToolCallResponse(1, "r1", kEmptyProposal)));
    fx.sessionFactory.preparedSessions.push(std::move(repair));

    auto request = makeForcedTerminalRequest(workspace.path, twoOwnerGuard(3, 2, 1));
    request.budgetRepairReservationOwner = "retry:owner";
    request.requireTypedNoChangesTerminal = true;
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(!outcome.success && outcome.repairAttempted);
    assert(outcome.errorCode == "worker.turn_budget_exhausted");
    // The attempt itself is a primary one; only its repair session is charged to "retry:owner".
    assert(outcome.errorMessage.find("primary attempt, repair session") != std::string::npos);
    assert(outcome.errorMessage.find("retry attempt") == std::string::npos);
}

void testExhaustionMessageNamesTheRetryPhase()
{
    const auto outcome = runForcedFinalWithEmptyChangeSet("retry:owner", 2, 12);
    assert(!outcome.success && outcome.errorCode == "worker.turn_budget_exhausted");
    assert(outcome.errorMessage.find("retry attempt") != std::string::npos);
    assert(outcome.errorMessage.find("primary attempt") == std::string::npos);
}

// An empty change set BEFORE the allocation is used up is the worker's own decision and keeps the
// historical code; so does a concrete proposal on the forced turn (testFinalOwnerTurnIsForced...).
void testVoluntaryEmptyChangeSetKeepsTheEmptyChangeSetCode()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    for (int index = 0; index < 2; ++index) {   // the primary session and its one typed repair
        auto session = std::make_unique<ScriptedProviderAgentSession>();
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(
            proposeChangeSetToolCallResponse(0, "empty", kEmptyProposal)));
        fx.sessionFactory.preparedSessions.push(std::move(session));
    }
    auto request = makeForcedTerminalRequest(workspace.path, reservedGuard(8, "owner", 8));
    request.requireTypedNoChangesTerminal = true;
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(!outcome.success);
    assert(outcome.errorCode == "proposal.empty_changes_requires_no_changes_terminal");
    assert(outcome.errorMessage.find("turn") == std::string::npos);
}

// Run 80f904ed: a worker response was cut at 4 054 output tokens while the code believed it had asked
// for 16 384, and nothing recorded the limit the session really requested. The failure now carries
// both numbers (the requested limit and what the turn produced).
void testMaxOutputTokensFailureNamesTheRequestedLimitAndTheProducedTokens()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    ProviderAgentTurnResponse cut;
    cut.turnIndex = 0;
    cut.finishReason = ProviderAgentFinishReason::MaxOutputTokens;
    cut.usage.inputTokens = 100;
    cut.usage.outputTokens = 4054;
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(std::move(cut)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeRequest(workspace.path);
    request.sessionRequest.maxOutputTokens = 16384;
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(!outcome.success && outcome.errorCode == "provider.max_output_tokens");
    assert(outcome.errorMessage
        == "Analysis response reached its output-token limit (requested limit 16384, provider reported limit "
           "none, produced 4054 in that turn)");
}

// Item 2 (cut diagnostics): the cut turn's explanation must reach BOTH places a person can look - the Run's
// failure text and the stored turn record - and must not change the money: the outcome's usage is exactly the
// turn's own usage (reasoning tokens are a subset of the output, never added).
void testMaxOutputTokensFailureAndTurnRecordCarryTheProviderDiagnostics()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    ProviderAgentTurnResponse cut;
    cut.turnIndex = 0;
    cut.finishReason = ProviderAgentFinishReason::MaxOutputTokens;
    cut.usage.inputTokens = 100;
    cut.usage.outputTokens = 9400;
    cut.diagnostics.requestedMaxOutputTokens = 64000;
    cut.diagnostics.echoedMaxOutputTokens = 32000;
    cut.diagnostics.reasoningTokens = 7000;
    cut.diagnostics.providerStatus = "incomplete";
    cut.diagnostics.incompleteReason = "max_output_tokens";
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(std::move(cut)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    auto request = makeRequest(workspace.path);
    request.sessionRequest.maxOutputTokens = 64000;
    const auto outcome = runner.run(std::move(request), {}, nullptr, nullptr);
    assert(!outcome.success && outcome.errorCode == "provider.max_output_tokens");
    assert(outcome.errorMessage
        == "Analysis response reached its output-token limit (requested limit 64000, provider reported limit "
           "32000, produced 9400 (reasoning 7000) in that turn, incomplete reason max_output_tokens, provider "
           "status incomplete)");
    assert(outcome.usage.inputTokens == 100 && outcome.usage.outputTokens == 9400);

    const auto sessions = fx.toolSessions.listForRun("run-1");
    assert(sessions.success() && sessions.value().size() == 1);
    const auto turns = fx.toolSessions.listTurns(sessions.value().front().sessionId);
    assert(turns.success() && turns.value().size() == 1);
    const auto& stored = turns.value().front();
    assert(stored.finishReason == "max_output_tokens");
    assert(stored.outputTokens == 9400);
    assert(stored.diagnostics.requestedMaxOutputTokens == std::optional<std::uint64_t>(64000));
    assert(stored.diagnostics.echoedMaxOutputTokens == std::optional<std::uint64_t>(32000));
    assert(stored.diagnostics.reasoningTokens == std::optional<std::uint64_t>(7000));
    assert(stored.diagnostics.providerStatus == "incomplete");
    assert(stored.diagnostics.incompleteReason == "max_output_tokens");
}

struct RecordingEventSink final : IRunEventSink {
    std::vector<RunEvent> events;
    void publish(const RunEvent& event) override { events.push_back(event); }
};

ProviderAgentTurnResponse cutResponse()
{
    ProviderAgentTurnResponse cut;
    cut.turnIndex = 0;
    cut.finishReason = ProviderAgentFinishReason::MaxOutputTokens;
    cut.usage.inputTokens = 100;
    cut.usage.outputTokens = 9400;
    cut.diagnostics.requestedMaxOutputTokens = 64000;
    cut.diagnostics.reasoningTokens = 7000;
    cut.diagnostics.providerStatus = "incomplete";
    cut.diagnostics.incompleteReason = "max_output_tokens";
    return cut;
}

// R1: a store that refuses the turn record must not make the loss silent, and must not change anything else:
// the cut stays the failure cause, the usage stays, the provider is asked exactly once.
void testRefusedTurnRecordIsNamedAndKeepsTheCutCauseAndUsage()
{
    Fixture fx;
    TempDir workspace;
    fx.toolSessions.failTurnInserts = true;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(cutResponse()));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    RecordingEventSink sink;
    const StageId stage = "stage-1";
    auto request = makeRequest(workspace.path);
    request.sessionRequest.maxOutputTokens = 64000;
    const auto outcome = runner.run(std::move(request), {}, &sink, &stage);

    assert(!outcome.success && outcome.errorCode == "provider.max_output_tokens");
    assert(outcome.errorMessage.find("requested limit 64000") != std::string::npos);
    assert(outcome.errorMessage.find("provider turn 0 record not stored (persistence.insert_failed)")
        != std::string::npos);
    assert(outcome.usage.inputTokens == 100 && outcome.usage.outputTokens == 9400);
    assert(fx.sessionFactory.preparedSessions.empty());   // the one prepared session was the only one used
    assert(fx.toolSessions.refusedTurnInserts == 1);       // one attempt to store, no retry loop
    const auto sessions = fx.toolSessions.listForRun("run-1");
    assert(sessions.success() && sessions.value().size() == 1);
    const auto turns = fx.toolSessions.listTurns(sessions.value().front().sessionId);
    assert(turns.success() && turns.value().empty());
    bool announced = false;
    for (const auto& event : sink.events)
        if (event.message.find("Diagnostics lost: provider turn 0 record not stored") != std::string::npos)
            announced = true;
    assert(announced);
}

// Follow-up of R1: a SUCCESSFUL Worker whose turn records the store refuses, with no event sink at all (the
// Manifest executor passes none), still returns the loss in a result field - and nothing else changes.
void testSuccessfulWorkerWithRefusedTurnRecordsReturnsTheWarningWithoutASink()
{
    const auto runOnce = [](bool refuse) {
        Fixture fx;
        TempDir workspace;
        fx.toolSessions.failTurnInserts = refuse;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        auto session = std::make_unique<ScriptedProviderAgentSession>();
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(toolUseResponse(0, "call-1")));
        session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(stopResponse(1, kSimpleProposal)));
        fx.sessionFactory.preparedSessions.push(std::move(session));
        std::stop_source ss;
        auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);
        return std::make_pair(std::move(outcome), fx.toolSessions.refusedTurnInserts);
    };

    const auto control = runOnce(false);
    assert(control.first.success && control.first.diagnosticWarnings.empty());

    const auto refused = runOnce(true);
    const auto& outcome = refused.first;
    assert(outcome.success);                                   // the result is untouched
    assert(outcome.errorCode == control.first.errorCode && outcome.errorMessage == control.first.errorMessage);
    assert(outcome.proposal.has_value() && outcome.proposal->state == ChangeSetState::ReadyForReview);
    assert(outcome.usage.inputTokens == control.first.usage.inputTokens
        && outcome.usage.outputTokens == control.first.usage.outputTokens);
    assert(outcome.totalTurns == control.first.totalTurns);
    assert(refused.second == 2);                                // each of the two turns tried the store once
    assert(outcome.diagnosticWarnings.size() == 1);
    assert(outcome.diagnosticWarnings.front().find("provider turn 0 record not stored (persistence.insert_failed)")
        != std::string::npos);
    assert(outcome.diagnosticWarnings.front().find("provider turn 1 record not stored") != std::string::npos);
}

// R2: provider words are an allow-list - a secret-shaped reason never reaches the Run message or the record,
// even from a session that skipped the adapters' own validation.
void testSecretShapedProviderWordNeverReachesTheMessageOrTheStoredRecord()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    auto cut = cutResponse();
    cut.diagnostics.incompleteReason = "content_filter_sk-secret-key_0123456789";
    cut.diagnostics.providerStatus = "sk-secret-key";
    session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(std::move(cut)));
    fx.sessionFactory.preparedSessions.push(std::move(session));

    const auto outcome = runner.run(makeRequest(workspace.path), {}, nullptr, nullptr);
    assert(!outcome.success && outcome.errorCode == "provider.max_output_tokens");
    assert(outcome.errorMessage.find("secret") == std::string::npos);
    assert(outcome.errorMessage.find("incomplete reason unrecognized") != std::string::npos);
    const auto sessions = fx.toolSessions.listForRun("run-1");
    assert(sessions.success() && sessions.value().size() == 1);
    const auto turns = fx.toolSessions.listTurns(sessions.value().front().sessionId);
    assert(turns.success() && turns.value().size() == 1);
    const auto& stored = turns.value().front().diagnostics;
    assert(stored.incompleteReason == kUnrecognizedDiagnosticWord);
    assert(stored.providerStatus == kUnrecognizedDiagnosticWord);
    assert(stored.reasoningTokens == std::optional<std::uint64_t>(7000));
}

// ---- D3-1: the request-size advisory in the Runner ------------------------------------------------------------------------------------
// A failure of these checks must END the process (the suite's own exit code is not the only judge), so they use their own requirement helper.
void d3Require(bool condition, const char* what)
{
    if (!condition) {
        std::cerr << "D3-1 FAIL: " << what << '\n';
        std::abort();
    }
}

// The window every D3 case compares with: reserved output (kAgentToolTurnLoopMaxOutputTokens) + the estimate of 3 000 000 body bytes, so a
// body of that size is exactly Near (equality) and a larger one Exceeds; a 300-byte body is Within.
constexpr std::uint64_t kD3Reserved = kAgentToolTurnLoopMaxOutputTokens;
constexpr std::uint64_t kD3Window = kD3Reserved + 8 + 1'000'000;
RequestSizeFacts d3Within(std::uint64_t turn) { return RequestSizeFacts {true, 300, turn}; }
RequestSizeFacts d3Near(std::uint64_t turn) { return RequestSizeFacts {true, 3'000'000, turn}; }
RequestSizeFacts d3Exceeds(std::uint64_t turn) { return RequestSizeFacts {true, 6'000'000, turn}; }

std::unique_ptr<ScriptedProviderAgentSession> d3Session(
    std::vector<ProviderAgentTurnResponse> turns, std::vector<RequestSizeFacts> sizes, SessionCallLog* log)
{
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->log = log;
    for (auto& turn : turns) session->responses.push(common::Result<ProviderAgentTurnResponse>::ok(std::move(turn)));
    for (const auto& size : sizes) session->sizeFacts.push(size);
    return session;
}

bool d3Has(const std::string& text, const char* part)
{
    return text.find(part) != std::string::npos;
}

// A worker with two turns: the second request reaches Near (equality with the window); the first stays Within. The advisory adds ONE line
// AFTER the lost-record line and changes nothing else: the same status, error text, usage, turns and proposal as a run without the facts.
void testD3NearLineComesAfterTheLostRecordLineAndChangesNothingElse()
{
    const auto runOnce = [](bool refuseRecords, bool advised) {
        Fixture fx;
        TempDir workspace;
        fx.toolSessions.failTurnInserts = refuseRecords;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        SessionCallLog log;
        fx.sessionFactory.preparedSessions.push(d3Session({toolUseResponse(0, "call-1"), stopResponse(1, kSimpleProposal)},
            advised ? std::vector<RequestSizeFacts> {d3Within(0), d3Near(1)} : std::vector<RequestSizeFacts> {}, &log));
        auto request = makeRequest(workspace.path);
        request.providerKind = "local";
        if (advised) request.configuredContextWindowTokens = kD3Window;
        std::stop_source ss;
        auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
        d3Require(log.beginCalls == 1 && log.submitCalls == 1 && log.sizeTakeCalls == 2, "one begin, one submit, one size read per real call");
        return outcome;
    };
    for (const bool refuse : {false, true}) {
        const auto control = runOnce(refuse, false);
        const auto advised = runOnce(refuse, true);
        d3Require(control.success && advised.success && advised.errorCode == control.errorCode && advised.errorMessage == control.errorMessage,
            "the status and the error text are untouched");
        d3Require(advised.usage.inputTokens == control.usage.inputTokens && advised.usage.outputTokens == control.usage.outputTokens
                      && advised.totalTurns == control.totalTurns && advised.totalToolCalls == control.totalToolCalls
                      && advised.unrecordedUsageTurns == control.unrecordedUsageTurns,
            "usage, turns and calls are untouched");
        d3Require(advised.proposal.has_value() && advised.proposal->state == ChangeSetState::ReadyForReview, "the proposal is untouched");
        if (!refuse) {
            d3Require(control.diagnosticWarnings.empty(), "no facts, no line");
            d3Require(advised.diagnosticWarnings.size() == 1 && d3Has(advised.diagnosticWarnings[0], "is near the configured context window"),
                "exactly one Near line");
            d3Require(d3Has(advised.diagnosticWarnings[0], "not measured") && d3Has(advised.diagnosticWarnings[0], "Not blocked"), "the line says approximate and not blocked");
        } else {
            d3Require(control.diagnosticWarnings.size() == 1 && d3Has(control.diagnosticWarnings[0], "record not stored"), "the lost-record line alone without facts");
            d3Require(advised.diagnosticWarnings.size() == 2, "the lost-record line and the Near line: both are kept");
            d3Require(d3Has(advised.diagnosticWarnings[0], "record not stored") && advised.diagnosticWarnings[0] == control.diagnosticWarnings[0],
                "the lost-record line comes first and is unchanged");
            d3Require(d3Has(advised.diagnosticWarnings[1], "is near the configured context window"), "the Near line comes second");
            d3Require(!d3Has(advised.errorMessage, "context window"), "the size line never enters the error text");
        }
    }
}

// A failed second call keeps its size fact: Near on the first request, Exceeds on the second (which fails): two lines, the failure and its
// settlement unchanged. The fact is read for the failed call too.
void testD3AFailedCallKeepsItsSizeFactAndTheSettlementIsUnchanged()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    SessionCallLog log;
    auto session = failingSession({toolUseResponse(0, "call-1")}, "provider.timeout", maybeSentFacts(), &log);
    session->sizeFacts.push(d3Near(0));
    session->sizeFacts.push(d3Exceeds(1));
    fx.sessionFactory.preparedSessions.push(std::move(session));
    auto request = makeRequest(workspace.path);
    request.providerKind = "openai_compatible";
    request.configuredContextWindowTokens = kD3Window;
    const auto guard = roomyGuard();
    request.providerBudgetGuard = guard;
    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
    d3Require(!outcome.success && outcome.errorCode == "provider.timeout", "the failure keeps its code");
    d3Require(outcome.unrecordedUsageTurns == 1 && guard->usage().unrecordedUsageTurns == 1, "the gap of the lost turn is counted exactly as before");
    d3Require(outcome.usage.inputTokens == 8 && outcome.usage.outputTokens == 4, "the first turn's usage stays");
    d3Require(log.takeCalls == 1 && log.sizeTakeCalls == 2, "the failed-turn facts once, the size fact for BOTH real calls");
    d3Require(outcome.diagnosticWarnings.size() == 2, "a Near line and an Exceeds line");
    d3Require(d3Has(outcome.diagnosticWarnings[0], "is near the configured") && d3Has(outcome.diagnosticWarnings[1], "exceeds the configured"), "in that order");
}

// R1-B: the adapter's own diagnostic of a failed turn reaches the Worker report as ONE content-free line, in the SAME words the Planner report
// uses (the Planner test in ExecutionManifestPlannerTests.cpp carries the same literal behind its "planner attempt 1: " prefix; the executor adds
// the Worker's "attempt N: " prefix). The refusal itself - code, message, usage, gap, audit - is exactly the B1 one.
void testR1BFailedTurnDiagnosticReachesTheWorkerReport()
{
    const std::string expectedLine =
        "turn 1 (after tool result) failed: agent_session.arguments_schema_mismatch; tool=submit_execution_manifest_draft; "
        "violation=missing_required; field=$/workTasks/[]/id";
    {   // an argument-schema refusal on the second turn, with a reported usage
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        SessionCallLog log;
        auto facts = maybeSentFacts(std::make_pair<std::uint64_t, std::uint64_t>(37, 11));
        facts.diagnostic.available = true;
        facts.diagnostic.turnIndex = 1;
        facts.diagnostic.afterToolResult = true;
        facts.diagnostic.toolName = "submit_execution_manifest_draft";
        facts.diagnostic.violation = ai::providers::ToolArgumentViolationKind::MissingRequired;
        facts.diagnostic.fieldPath = "$/workTasks/[]/id";
        fx.sessionFactory.preparedSessions.push(failingSession({toolUseResponse(0, "call-1")}, "agent_session.arguments_schema_mismatch", std::move(facts), &log));
        auto request = makeRequest(workspace.path);
        const auto guard = roomyGuard();
        request.providerBudgetGuard = guard;
        std::stop_source ss;
        const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
        d3Require(!outcome.success && outcome.errorCode == "agent_session.arguments_schema_mismatch" && outcome.errorMessage == "scripted failure",
            "R1-B: the session's own failure is untouched");
        d3Require(outcome.usage.inputTokens == 8 + 37 && outcome.usage.outputTokens == 4 + 11 && outcome.unrecordedUsageTurns == 0,
            "R1-B: the usage of the refused answer is counted exactly once, as before");
        d3Require(log.takeCalls == 1, "R1-B: the failed-turn facts are consumed once");
        d3Require(outcome.diagnosticWarnings.size() == 1 && outcome.diagnosticWarnings[0] == expectedLine,
            "R1-B: exactly the one failed-turn line, in the shared wording");
        d3Require(!d3Has(outcome.errorMessage, "violation=") && !d3Has(outcome.errorMessage, "field="), "R1-B: the line never enters the error message");
    }
    {   // an adapter that reports no diagnostic adds no line
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        SessionCallLog log;
        fx.sessionFactory.preparedSessions.push(failingSession({toolUseResponse(0, "call-1")}, "agent_session.tool_policy_violation", maybeSentFacts(), &log));
        std::stop_source ss;
        const auto outcome = runner.run(makeRequest(workspace.path), ss.get_token(), nullptr, nullptr);
        d3Require(!outcome.success && outcome.diagnosticWarnings.empty(), "R1-B: no diagnostic, no line");
    }
}

// The settlement of a failed turn may itself fail (the budget guard's write): that early return happens AFTER the size fact was read.
void testD3SizeFactIsReadBeforeASettlementEarlyReturn()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    bool failing = false;
    ProviderExecutionBudgetPolicy policy;
    policy.maxTurns = 24;
    auto guard = std::make_shared<ProviderSessionBudgetGuard>(policy, ProviderExecutionBudgetUsage {}, [&](const ProviderExecutionBudgetUsage&) {
        return failing ? common::Result<void>::failure({"persistence.write_failed", "disk"}) : common::Result<void>::ok();
    });
    SessionCallLog log;
    auto session = failingSession({}, "provider.timeout", maybeSentFacts(), &log);
    session->takeCallHook = [&] { failing = true; };
    session->sizeFacts.push(d3Exceeds(0));
    fx.sessionFactory.preparedSessions.push(std::move(session));
    auto request = makeRequest(workspace.path);
    request.providerKind = "local";
    request.configuredContextWindowTokens = kD3Window;
    request.providerBudgetGuard = guard;
    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
    d3Require(!outcome.success && outcome.errorCode == "provider_budget.persistence_failed" && outcome.unrecordedUsageTurns == 1, "the settlement failure still replaces the code");
    d3Require(log.sizeTakeCalls == 1, "the size fact was read");
    d3Require(outcome.diagnosticWarnings.size() == 1 && d3Has(outcome.diagnosticWarnings[0], "exceeds the configured"), "...and its line survives the early return");
}

// No line without a fact, without a declared window or for a cloud kind - and the fact is still consumed after every real call.
void testD3NoLineWithoutAFactAWindowOrALocalKind()
{
    const auto run = [](const char* kind, std::uint64_t window, bool withFacts, int* sizeReads) {
        Fixture fx;
        TempDir workspace;
        auto toolExecution = fx.makeToolExecution();
        auto changeProposals = fx.makeChangeProposals();
        AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
        SessionCallLog log;
        fx.sessionFactory.preparedSessions.push(d3Session({toolUseResponse(0, "call-1"), stopResponse(1, kSimpleProposal)},
            withFacts ? std::vector<RequestSizeFacts> {d3Exceeds(0), d3Exceeds(1)} : std::vector<RequestSizeFacts> {}, &log));
        auto request = makeRequest(workspace.path);
        request.providerKind = kind;
        request.configuredContextWindowTokens = window;
        std::stop_source ss;
        const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
        *sizeReads = log.sizeTakeCalls;
        d3Require(outcome.success && outcome.proposal.has_value(), "the run itself succeeds in every case");
        return outcome.diagnosticWarnings;
    };
    int reads = 0;
    d3Require(run("local", kD3Window, false, &reads).empty() && reads == 2, "no size fact (an adapter that reports none): no line, no 'fits' either");
    d3Require(run("local", 0, true, &reads).empty() && reads == 2, "a window of 0 (not declared): no line");
    d3Require(run("openai", kD3Window, true, &reads).empty() && reads == 2, "a cloud kind: no line");
    d3Require(run("local", kD3Window, true, &reads).size() == 1 && reads == 2, "control: the same facts with a local kind and a window give the one Exceeds line");
}

// A refused admission makes no session call: no size fact is read and a stale one is never attributed to a new turn.
void testD3RefusedAdmissionReadsNoSizeFact()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    SessionCallLog log;
    auto session = std::make_unique<ScriptedProviderAgentSession>();
    session->log = &log;
    session->pendingSize = d3Exceeds(7);   // a stale fact that belongs to no call of this Runner
    fx.sessionFactory.preparedSessions.push(std::move(session));
    ProviderExecutionBudgetPolicy policy;
    policy.maxTurns = 1;
    auto guard = std::make_shared<ProviderSessionBudgetGuard>(policy, ProviderExecutionBudgetUsage {}, ProviderSessionBudgetGuard::PersistUsage {},
        ProviderSessionBudgetGuard::Clock {}, 2);
    d3Require(guard->beginProviderTurn().success(), "another worker holds the only turn");
    auto request = makeRequest(workspace.path);
    request.providerKind = "local";
    request.configuredContextWindowTokens = kD3Window;
    request.providerBudgetGuard = guard;
    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
    d3Require(!outcome.success && log.beginCalls == 0 && log.takeCalls == 0 && log.sizeTakeCalls == 0, "no session call, no fact read");
    d3Require(outcome.diagnosticWarnings.empty(), "no line for a turn that never existed");
}

// A repair session is a NEW session with its own accumulator: both sessions reach Near, so there are two lines (one each), and the repair
// result is the same as without the advisory.
void testD3ARepairSessionHasItsOwnAccumulator()
{
    Fixture fx;
    TempDir workspace;
    auto toolExecution = fx.makeToolExecution();
    auto changeProposals = fx.makeChangeProposals();
    AgentToolTurnLoopRunner runner(fx.sessionFactory, toolExecution, changeProposals);
    SessionCallLog primaryLog;
    SessionCallLog repairLog;
    fx.sessionFactory.preparedSessions.push(d3Session(
        {stopResponse(0, "I can't create folders with read-only tools. Please run mkdir yourself.")}, {d3Near(0)}, &primaryLog));
    fx.sessionFactory.preparedSessions.push(d3Session(
        {proposeChangeSetToolCallResponse(0, "call-1",
            R"({"schemaVersion":"proposal-submission.v2","summary":"Add a notes file.","changes":[{)"
            R"("change_id":"create-notes","operation":"create",)"
            R"("relative_path":"NOTES.md","source_path":null,"proposed_content":"notes"}]})")},
        {d3Near(0)}, &repairLog));
    auto request = makeRequest(workspace.path);
    request.providerKind = "local";
    request.configuredContextWindowTokens = kD3Window;
    std::stop_source ss;
    const auto outcome = runner.run(std::move(request), ss.get_token(), nullptr, nullptr);
    d3Require(outcome.success && outcome.repairAttempted && fx.sessionFactory.createCalls == 2, "the repair ran and succeeded as before");
    d3Require(primaryLog.sizeTakeCalls == 1 && repairLog.sizeTakeCalls == 1, "each session's own fact was read once");
    d3Require(outcome.diagnosticWarnings.size() == 2 && d3Has(outcome.diagnosticWarnings[0], "is near the configured")
                  && outcome.diagnosticWarnings[0] == outcome.diagnosticWarnings[1],
        "one Near line per session: the repair session's own Near is not swallowed by the primary one");
}

} // namespace

int runAgentToolTurnLoopRunnerTests()
{
    testFinalOwnerTurnIsForcedToTerminalOnlyPolicy();
    testEmptyChangeSetOnTheForcedLastTurnReportsTheExhaustedAllocation();
    testEmptyChangeSetOnTheSessionLimitTurnNamesTheSessionLimit();
    testMaxOutputTokensFailureNamesTheRequestedLimitAndTheProducedTokens();
    testMaxOutputTokensFailureAndTurnRecordCarryTheProviderDiagnostics();
    testRefusedTurnRecordIsNamedAndKeepsTheCutCauseAndUsage();
    testSuccessfulWorkerWithRefusedTurnRecordsReturnsTheWarningWithoutASink();
    testSecretShapedProviderWordNeverReachesTheMessageOrTheStoredRecord();
    testAllocationAndSessionLimitReachedTogetherAreBothNamed();
    testExhaustionInARepairSessionNamesTheRepairSession();
    testExhaustionMessageNamesTheRetryPhase();
    testVoluntaryEmptyChangeSetKeepsTheEmptyChangeSetCode();
    testInspectModeForcesOnlyTheVerificationTerminalOnItsFinalTurn();
    testNonTerminalToolOnForcedTurnIsRejectedBeforeExecution();
    testStopOnForcedFinalTurnIsRejected();
    testStopOnForcedFirstTurnIsRejected();
    testStopOnForcedRepairSessionTurnIsRejected();
    testFirstTurnIsForcedWhenTheTaskAllocationIsOneTurn();
    testLegacyCallersNeverReceiveAForcedTerminalPolicy();
    testRepairAfterRejectedConcreteWorkForcesTheSingleProposalTool();
    testPlannedCreateRejectsTypedNoChangesWithoutRepairOrProposal();
    testPlannedCreateRejectsEmptyProposeChangeSet();
    testPlannedCreateRepairCannotReturnAnEmptyChangeSet();
    testPlannedCreateStillAcceptsAConcreteProposal();
    testDeniedReadCarriesBoundedBackendGuidance();
    testPrimarySessionIsForcedAtItsOwnReservationNotTheRepairOne();
    testRepairSessionIsChargedToTheRepairOwnerAndReturnsThePrimaryLeftover();
    testScopedProposalToolSchemaAdvertisesOnlyFrozenWritePaths();
    testToolEvidenceAndModelExecutionIdArePersistedAndReported();
    testB1KnownUsageOfARefusedTurnIsCountedOnceAndAudited();
    testB1UnknownUsageIsAGapWithAndWithoutAGuardAndNoFictitiousRow();
    testB1AnUnknownSubmitFailureIsOneGapAndAnUnsentOneIsNone();
    testB1ARepairKeepsThePrimaryNumbersAndAddsItsOwn();
    testB1AGuardRefusalOwnsNoSlotAndTakesNoFacts();
    testD3NearLineComesAfterTheLostRecordLineAndChangesNothingElse();
    testD3AFailedCallKeepsItsSizeFactAndTheSettlementIsUnchanged();
    testR1BFailedTurnDiagnosticReachesTheWorkerReport();
    testD3SizeFactIsReadBeforeASettlementEarlyReturn();
    testD3NoLineWithoutAFactAWindowOrALocalKind();
    testD3RefusedAdmissionReadsNoSizeFact();
    testD3ARepairSessionHasItsOwnAccumulator();
    testB1APersistenceFailureOfTheSettlementReplacesTheSessionCode();
    testStopFinishReasonReturnsProposal();
    testEmptyChangesArrayAfterRealInspectionSucceeds();
    testZeroToolNoChangesNeededIsRejectedAsMissingEvidence();
    testFailedInspectionDoesNotProveNoChangesNeeded();
    testContradictoryNoChangesGetsOneRepairAndFailsIfRepeated();
    testContradictoryNoChangesRepairCanProduceChanges();
    testRepairPromptPreservesOriginalAllocationAndAllFindings();
    testRepairPromptCorrectsCreateWithForbiddenHashField();
    testRepairAbandoningRejectedChangesFailsInstead();
    testProposedContentBytesArriveUnchangedThroughTheRealRunnerAndStore();
    testToolUseThenStop();
    testMaxTurnsBudgetFailsClosed();
    testRunWideBudgetPreventsWorkerThirteenthProviderRequest();
    testFormatErrorTriggersOneRepairRetry();
    testCreateTargetExistsTriggersRepairRetry();
    testCrossAgentConflictFindingDoesNotTriggerRepair();
    testFakeProviderStillSendingOldHashFieldIsFailClosedRejected();
    testModifyWithoutModelHashCallStillGetsTrustedHashFromPreflight();
    testHashPreflightSkipsCreateAndDedupesSharedSubjectPaths();
    testHashPreflightRespectsTotalToolCallBudget();
    testHashPreflightHonoursCancellationBeforeFilesystemDispatch();
    testRepairRehashesSamePathWithAttemptScopedEvidence();
    testTypedWorkerNoChangesRequiresSameAttemptEvidence();
    testTypedWorkerNoChangesSucceedsWithoutEmptyProposalRecord();
    testCreateMissingOutputCannotBecomeTypedNoChanges();
    testMissingInspectOutputRepairsToConcreteCreateProposal();
    testRepeatedNoChangesForMissingInspectOutputFailsWithoutProposal();
    testNoChangesRequiresEvidenceForEveryInspectOutput();
    testCommandBackedRequirementsRemainForBackendVerifier();
    testSameAttemptReadGatePassesWhenRequiredPathRead();
    testSameAttemptReadGateTriggersRepairThenSucceeds();
    testSameAttemptReadGateFailsAfterRepairStillMissing();
    testScopeExpansionApprovedRequiredReadMustBeReadBeforeAccepted();
    testScopeExpansionRejectsDeniedPathAndProposalStillSucceeds();
    return 0;
}
