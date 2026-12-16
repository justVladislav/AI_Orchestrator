// L4-b (L): the REAL AgentToolTurnLoopRunner, the REAL AgentToolExecutionService with the REAL FilesystemWorkspaceToolExecutor, the
// production RealProviderAgentSessionFactory, the accepted OpenAICompatibleAgentSession and the product HttpClient against this
// test's OWN loopback listener (the accepted LocalChatLoopbackServer, literal 127.0.0.1, OS-chosen port). The only scripted part is the
// MODEL (the server's replies). No fake session factory, no fake session, no substituted file-read result. No Ollama, no port
// 11434/11435, no owner profile, no OS credential store, no application.
//
// L4-d adds: the same real chain with the EXPLICIT CompatibleToolSchemaPolicy::ValidateInApplication factory (a validated Inspect and its
// negative control) and a real Propose that stores a reviewable proposal WITHOUT applying it (real AgentToolTurnLoopRunner, real
// ChangeProposalService, real FileChangeProposalStore, a private in-memory proposal repository).
//
// L4-e adds: the explicit runtime flag BackendRuntimeConfig::enableLocalApplicationValidatedAgentSessions (R1 default, R2 execution
// disabled, R3 opt-in for both compatible kinds) over the runtime's OWN factory, and the real ExecutionManifestPlanner over a real
// BackendRuntime with its own SQLite file: two HTTP turns, a frozen and persisted Manifest, a real routing resolution (P1) and the refusals
// of a corrupted routing record and of a mismatching identity (P2). Planning only: no RunManager, no worker, no Apply.
//
// L4-f adds: ONE complete read-only Manifest Run through the PUBLIC OrchestrationService::startRun of a real BackendRuntime (real RunManager,
// ManifestWorkflowRunner, Planner, worker, combined verification, SQLite, artifacts, accounting) against this test's own scripted loopback
// stand (F1, explicit local opt-in), and the same chain with the opt-in left at its default (F2: planning fails closed before any HTTP).
//
// L4-g adds: ONE complete Propose Run through the public startRun (G1): Planner -> worker -> a real ReadyForReview proposal -> Backend
// verification -> the Work Ledger row -> the refused Apply without an approval -> the product approve() -> the product apply() of result.txt,
// inside this test's own leaf only (explicit local opt-in, scripted model, four POSTs).
//
// Windows only (Winsock fixture); the CMake target exists on Windows only. Exit codes: 0 all passed, 1 a check failed, 3 an exception
// escaped, 5 the fixture could not start.

#ifdef _WIN32

#include "LocalChatLoopbackServer.hpp"   // first: it pulls in winsock2.h before any windows.h

#include <windows.h>   // GetFileAttributesW for the workspace audit (after the Winsock fixture header above)

#include "ai/application/agents/AgentToolExecutionService.hpp"
#include "ai/application/agents/AgentRequestSizeAdvisory.hpp"
#include "ai/application/agents/AgentToolTurnLoopRunner.hpp"
#include "ai/application/conversations/ChatContextAssembler.hpp"
#include "ai/application/budget/ProviderExecutionBudget.hpp"
#include "ai/application/execution/ExecutionManifestDraftParser.hpp"
#include "ai/application/execution/ExecutionManifestPlanner.hpp"
#include "ai/application/execution/IWorkflowRunner.hpp"
#include "ai/application/execution/TaskRouteResolver.hpp"
#include "ai/application/workspace/WorkspaceBaselineProvenance.hpp"
#include "ai/backend/BackendRuntime.hpp"
#include "ai/infrastructure/sqlite/SqliteDatabase.hpp"
#include "ai/infrastructure/sqlite/agents/SqliteAgentRepositories.hpp"
#include "ai/infrastructure/sqlite/projects/SqliteProjectRepositories.hpp"
#include "ai/infrastructure/sqlite/verification/SqliteVerificationRepositories.hpp"
#include "ai/infrastructure/sqlite/execution/SqliteExecutionRepositories.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/Sha256.hpp"
#include "ai/application/proposals/ChangeProposalService.hpp"
#include "ai/application/proposals/ChangeSetApplyService.hpp"
#include "ai/application/verification/ManifestApplyVerificationGate.hpp"
#include "ai/application/verification/ManifestProposalContentHash.hpp"
#include "ai/application/verification/RecordedBaselinePolicy.hpp"
#include "ai/infrastructure/sqlite/proposals/SqliteProposalRepositories.hpp"
#include "ai/application/workspace/FilesystemWorkspaceToolExecutor.hpp"
#include "ai/application/workspace/ToolRegistry.hpp"
#include "ai/infrastructure/FileChangeProposalStore.hpp"
#include "ai/providers/RealProviderAgentSessionFactory.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <tuple>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace ai::application;
using namespace ai::testing;
namespace common = ai::common;
namespace providers = ai::providers;
using namespace std::chrono_literals;

namespace {

int failures = 0;
int checks = 0;
int fixtureFaults = 0;   // faults of the FIXTURE (the stand, the temp leaf, its cleanup); every one is also a failure

void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

// The process-wide sink of fixture faults: never silent, always red.
void fixtureFault(const std::string& what)
{
    ++fixtureFaults;
    ++failures;
    std::cerr << "FIXTURE FAULT: " << what << '\n';
}

bool has(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

std::string httpReply(const std::string& body)
{
    return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

// The scripted MODEL: one tool call, JSON-escaped arguments, a complete integer usage.
std::string toolTurn(const std::string& id, const std::string& name, const std::string& arguments, int prompt, int completion)
{
    std::string escaped;
    for (const char c : arguments) {
        if (c == '"' || c == '\x5C') escaped += '\x5C';
        escaped += c;
    }
    return R"({"id":"x","model":"echo","choices":[{"index":0,"message":{"role":"assistant","content":null,"tool_calls":[{"id":")" + id +
           R"(","type":"function","function":{"name":")" + name + R"(","arguments":")" + escaped + R"("}}]},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":)" +
           std::to_string(prompt) + R"(,"completion_tokens":)" + std::to_string(completion) + R"(,"total_tokens":)" + std::to_string(prompt + completion) + "}}";
}

std::string messagesOf(const std::string& body)
{
    const auto a = body.find("\"messages\":");
    const auto b = body.find(",\"model\":");
    return (a == std::string::npos || b == std::string::npos || b < a) ? std::string {} : body.substr(a + 11, b - (a + 11));
}

// The advertised tools of a request body (the last member in the alphabetical key order): the history may name tools too.
std::string toolsOf(const std::string& body)
{
    const auto at = body.find("\"tools\":");
    return at == std::string::npos ? std::string {} : body.substr(at);
}

// RAII audit of the stand: join first, then every fixture fault is a failure even when the scenario returned early or threw.
class StandGuard {
public:
    explicit StandGuard(std::vector<ChatReply> replies) : server(std::move(replies)) {}
    ~StandGuard()
    {
        server.finish();
        const bool bad = !server.ready() || server.faults().total() != 0;
        if (bad) fixtureFault("the stand recorded a fault (" + server.failureText() + ")");
        ++checks;
    }
    StandGuard(const StandGuard&) = delete;
    StandGuard& operator=(const StandGuard&) = delete;
    LocalChatLoopbackServer server;
};

// The test's own temporary area. EXCLUSIVE ownership: the root is created with the atomic create_directory and only a successful
// creation makes it ours; an existing candidate is never adopted, never entered and never removed - a new candidate is tried or the
// construction refuses (ok() is false, one fixture fault). The recursive removal happens only for a path that is the leaf this object
// created (absolute, a direct child of the temp parent, with the fixture prefix), its error is reported once to the fault sink - a
// failed cleanup is never silent - and release() is idempotent and non-throwing, so it is safe in a destructor, after an exception and
// in the failure path of the constructor (which does not rely on a destructor of a half-built object).
using FaultSink = std::function<void(const std::string&)>;
using Remover = std::function<void(const fs::path&, std::error_code&)>;
using NameSource = std::function<std::string()>;

constexpr const char* kLeafPrefix = "aio-l4b-";
constexpr int kLeafAttempts = 8;

class Leaf {
public:
    fs::path root;        // empty unless ok()
    fs::path workspace;   // root / "workspace"
    fs::path proposals;   // root / "proposals"

    explicit Leaf(fs::path parent = fs::temp_directory_path(), FaultSink sink = fixtureFault, Remover remover = defaultRemover(),
        NameSource names = defaultNames())
        : sink_(std::move(sink)), remover_(std::move(remover))
    {
        std::error_code ec;
        parent_ = fs::absolute(parent, ec);
        if (ec || parent_.empty()) { refuse(("the leaf parent could not be resolved")); return; }
        for (int attempt = 0; attempt < kLeafAttempts && !owned_; ++attempt) {
            const fs::path candidate = parent_ / names();
            if (!mayRemove(candidate, parent_)) { refuse(("the candidate name is not a valid fixture leaf name")); return; }
            std::error_code createError;
            const bool created = fs::create_directory(candidate, createError);
            if (createError) { refuse(("the leaf root could not be created: " + createError.message())); return; }
            if (created) {   // only now is it ours
                root = candidate;
                owned_ = true;
            }   // else: the candidate already existed - it is somebody else's, try the next name
        }
        if (!owned_) { refuse(("no unused leaf name was found")); return; }
        workspace = root / "workspace";
        proposals = root / "proposals";
        for (const fs::path& sub : {workspace, proposals}) {
            std::error_code subError;
            if (!fs::create_directory(sub, subError) || subError) { refuse(("a leaf subdirectory could not be created: " + subError.message())); return; }
        }
        ok_ = true;
    }
    ~Leaf() { release(); }
    Leaf(const Leaf&) = delete;
    Leaf& operator=(const Leaf&) = delete;

    [[nodiscard]] bool ok() const noexcept { return ok_; }

    /// Idempotent and non-throwing. Removes ONLY the leaf this object created; reports a removal error (or a leaf that is still
    /// there) once and never again for this object.
    void release() noexcept
    {
        if (!owned_) return;
        owned_ = false;
        try {
            if (!mayRemove(root, parent_)) {
                report("refusing to remove a path that is not this fixture's own leaf");
                return;
            }
            std::error_code ec;
            remover_(root, ec);
            if (ec) {
                report("leaf cleanup failed: " + ec.message());
                return;
            }
            std::error_code existsError;
            if (fs::exists(root, existsError) || existsError) report("the leaf still exists after its cleanup");
        } catch (const std::exception& error) {
            report(std::string("leaf cleanup threw: ") + error.what());
        } catch (...) {
            report("leaf cleanup threw");
        }
    }

    /// True only for an absolute path that is a DIRECT child of `parent` whose name starts with the fixture prefix: never the temp
    /// parent itself, an empty or relative path, a parent of it or anything unrelated.
    [[nodiscard]] static bool mayRemove(const fs::path& candidate, const fs::path& parent) noexcept
    {
        try {
            if (candidate.empty() || parent.empty() || !candidate.is_absolute() || !parent.is_absolute()) return false;
            const fs::path normalCandidate = candidate.lexically_normal();
            fs::path normalParent = parent.lexically_normal();
            if (!normalParent.has_filename()) normalParent = normalParent.parent_path();   // "...\Temp\\" and "...\Temp" are the same directory
            if (normalCandidate == normalParent) return false;
            const fs::path name = normalCandidate.filename();
            if (name.empty() || name == "." || name == "..") return false;
            if (normalCandidate.parent_path() != normalParent) return false;
            return name.string().rfind(kLeafPrefix, 0) == 0;
        } catch (...) {
            return false;
        }
    }

    bool write(const std::string& relative, const std::string& content) const
    {
        std::ofstream out(workspace / relative, std::ios::binary);
        if (!out) {
            report("the test file could not be opened for writing");
            return false;
        }
        out << content;
        out.flush();
        if (!out) {
            report("the test file could not be written");
            return false;
        }
        return true;
    }
    [[nodiscard]] std::string read(const std::string& relative) const
    {
        std::ifstream in(workspace / relative, std::ios::binary);
        if (!in) {
            report("the test file could not be opened for reading");
            return {};
        }
        std::ostringstream text;
        text << in.rdbuf();
        if (in.bad()) report("the test file could not be read");
        return text.str();
    }
    [[nodiscard]] std::vector<std::string> names() const
    {
        std::vector<std::string> out;
        std::error_code ec;
        fs::recursive_directory_iterator it(workspace, ec);
        for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) out.push_back(it->path().filename().string());
        if (ec) report("the workspace could not be listed: " + ec.message());
        std::sort(out.begin(), out.end());
        return out;
    }

private:
    static Remover defaultRemover()
    {
        return [](const fs::path& path, std::error_code& ec) { fs::remove_all(path, ec); };
    }
    static NameSource defaultNames()
    {
        return [] {
            static std::atomic<unsigned> counter {0};
            return std::string(kLeafPrefix) + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(counter++);
        };
    }
    void report(const std::string& what) const noexcept
    {
        try {
            if (sink_) sink_(what);
        } catch (...) {
        }
    }
    // A failed construction: report once, then free ONLY what this object already owns (no destructor runs for a half-built object).
    void refuse(const std::string& why)
    {
        report(why);
        release();
    }

    FaultSink sink_;
    Remover remover_;
    fs::path parent_;
    bool owned_ {false};
    bool ok_ {false};
};

// Delegates to the REAL filesystem executor and only counts (and remembers) what it did.
class CountingExecutor final : public IWorkspaceToolExecutor {
public:
    common::Result<AgentToolResult> execute(const AgentToolCall& call, const WorkspaceReadPolicy& policy) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++calls;
        names.push_back(call.toolName);
        auto result = real_.execute(call, policy);
        if (result.success()) results.push_back(result.value());
        return result;
    }
    int calls {0};
    std::vector<std::string> names;
    std::vector<AgentToolResult> results;

private:
    std::mutex mutex_;
    FilesystemWorkspaceToolExecutor real_;
};

// The runner needs a ChangeProposalService; an Inspect turn must never touch it. Every access is counted and refused.
class RejectingProposalRepository final : public IChangeProposalRepository {
public:
    mutable std::atomic<int> accesses {0};

    common::Result<void> insertChangeSet(const ProposedChangeSet&) override { return refuse<void>(); }
    common::Result<ProposedChangeSet> updateChangeSetState(const ChangeSetId&, ChangeSetState) override { return refuse<ProposedChangeSet>(); }
    common::Result<void> markMissingEvidence(const ChangeSetId&, std::string, std::string) override { return refuse<void>(); }
    common::Result<std::optional<ProposedChangeSet>> findChangeSet(const ChangeSetId&) const override { return refuse<std::optional<ProposedChangeSet>>(); }
    common::Result<std::vector<ProposedChangeSet>> listForRun(const RunId&) const override { return refuse<std::vector<ProposedChangeSet>>(); }
    common::Result<std::vector<ProposedChangeSet>> listForProject(const ProjectId&) const override { return refuse<std::vector<ProposedChangeSet>>(); }
    common::Result<std::vector<ProposedFileChange>> listChanges(const ChangeSetId&) const override { return refuse<std::vector<ProposedFileChange>>(); }
    common::Result<std::vector<ValidationFinding>> listValidationFindings(const ChangeSetId&) const override { return refuse<std::vector<ValidationFinding>>(); }
    common::Result<std::unordered_map<ChangeSetId, std::vector<ProposedFileChange>>> listChangesForSets(const std::vector<ChangeSetId>&) const override
    {
        return refuse<std::unordered_map<ChangeSetId, std::vector<ProposedFileChange>>>();
    }
    common::Result<std::unordered_map<ChangeSetId, std::vector<ValidationFinding>>> listValidationFindingsForSets(const std::vector<ChangeSetId>&) const override
    {
        return refuse<std::unordered_map<ChangeSetId, std::vector<ValidationFinding>>>();
    }

private:
    template <typename T>
    common::Result<T> refuse() const
    {
        ++accesses;
        return common::Result<T>::failure({"test.unexpected_proposal_access", "An Inspect turn must not touch proposals"});
    }
};

// A real, consistent in-memory repository for the POSITIVE Propose scenario: every call is a genuine operation of the service, nothing is
// scripted to succeed. It counts the inserts so "no new proposal" is observable.
class InMemoryProposalRepository final : public IChangeProposalRepository {
public:
    std::atomic<int> inserts {0};

    common::Result<void> insertChangeSet(const ProposedChangeSet& changeSet) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (byId_.count(changeSet.changeSetId) != 0) return common::Result<void>::failure({"proposal.duplicate_id", "Duplicate changeSetId"});
        byId_[changeSet.changeSetId] = changeSet;
        byId_[changeSet.changeSetId].changes.clear();   // header only, like the SQLite repository
        byId_[changeSet.changeSetId].validationFindings.clear();
        changeLists_[changeSet.changeSetId] = changeSet.changes;
        findingLists_[changeSet.changeSetId] = changeSet.validationFindings;
        ++inserts;
        return common::Result<void>::ok();
    }
    common::Result<ProposedChangeSet> updateChangeSetState(const ChangeSetId& id, ChangeSetState state) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = byId_.find(id);
        if (it == byId_.end()) return common::Result<ProposedChangeSet>::failure({"proposal.not_found", "Change set not found"});
        it->second.state = state;
        return common::Result<ProposedChangeSet>::ok(it->second);
    }
    common::Result<void> markMissingEvidence(const ChangeSetId& id, std::string code, std::string message) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = byId_.find(id);
        if (it == byId_.end()) return common::Result<void>::failure({"proposal.not_found", "Change set not found"});
        it->second.missingEvidenceCode = std::move(code);
        it->second.missingEvidenceMessage = std::move(message);
        return common::Result<void>::ok();
    }
    common::Result<std::optional<ProposedChangeSet>> findChangeSet(const ChangeSetId& id) const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = byId_.find(id);
        if (it == byId_.end()) return common::Result<std::optional<ProposedChangeSet>>::ok(std::nullopt);
        return common::Result<std::optional<ProposedChangeSet>>::ok(it->second);
    }
    common::Result<std::vector<ProposedChangeSet>> listForRun(const RunId& runId) const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<ProposedChangeSet> out;
        for (const auto& entry : byId_) {
            if (entry.second.runId == runId) out.push_back(entry.second);
        }
        return common::Result<std::vector<ProposedChangeSet>>::ok(std::move(out));
    }
    common::Result<std::vector<ProposedChangeSet>> listForProject(const ProjectId& projectId) const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<ProposedChangeSet> out;
        for (const auto& entry : byId_) {
            if (entry.second.projectId == projectId) out.push_back(entry.second);
        }
        return common::Result<std::vector<ProposedChangeSet>>::ok(std::move(out));
    }
    common::Result<std::vector<ProposedFileChange>> listChanges(const ChangeSetId& id) const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = changeLists_.find(id);
        return common::Result<std::vector<ProposedFileChange>>::ok(it == changeLists_.end() ? std::vector<ProposedFileChange> {} : it->second);
    }
    common::Result<std::vector<ValidationFinding>> listValidationFindings(const ChangeSetId& id) const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = findingLists_.find(id);
        return common::Result<std::vector<ValidationFinding>>::ok(it == findingLists_.end() ? std::vector<ValidationFinding> {} : it->second);
    }
    common::Result<std::unordered_map<ChangeSetId, std::vector<ProposedFileChange>>> listChangesForSets(const std::vector<ChangeSetId>& ids) const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::unordered_map<ChangeSetId, std::vector<ProposedFileChange>> out;
        for (const auto& id : ids) {
            const auto it = changeLists_.find(id);
            if (it != changeLists_.end()) out[id] = it->second;
        }
        return common::Result<std::unordered_map<ChangeSetId, std::vector<ProposedFileChange>>>::ok(std::move(out));
    }
    common::Result<std::unordered_map<ChangeSetId, std::vector<ValidationFinding>>> listValidationFindingsForSets(const std::vector<ChangeSetId>& ids) const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::unordered_map<ChangeSetId, std::vector<ValidationFinding>> out;
        for (const auto& id : ids) {
            const auto it = findingLists_.find(id);
            if (it != findingLists_.end()) out[id] = it->second;
        }
        return common::Result<std::unordered_map<ChangeSetId, std::vector<ValidationFinding>>>::ok(std::move(out));
    }
    [[nodiscard]] std::size_t size() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return byId_.size();
    }

private:
    mutable std::mutex mutex_;
    std::map<ChangeSetId, ProposedChangeSet> byId_;
    std::map<ChangeSetId, std::vector<ProposedFileChange>> changeLists_;
    std::map<ChangeSetId, std::vector<ValidationFinding>> findingLists_;
};

class RecordingCredentialStore final : public ICredentialStore {
public:
    std::string expectedReference;
    std::optional<std::string> secret;
    mutable int loads {0};
    common::Result<void> store(const std::string&, const std::string&) override { return common::Result<void>::ok(); }
    common::Result<std::optional<std::string>> load(const std::string& reference) const override
    {
        ++loads;
        return common::Result<std::optional<std::string>>::ok(reference == expectedReference ? secret : std::nullopt);
    }
    common::Result<void> remove(const std::string&) override { return common::Result<void>::ok(); }
};

Provider providerRecord(const std::string& kind, const std::string& baseUrl, std::optional<std::string> reference = std::nullopt)
{
    Provider value;
    value.id = "provider-l4b";
    value.name = "Local";
    value.kind = kind;
    value.baseUrl = baseUrl;
    value.credentialReference = std::move(reference);
    return value;
}

const std::string kLiteral = "SAMPLE-LITERAL-7F3A91";
const std::string kVerification =
    R"({"schemaVersion":"manifest-task-verification.v1","summary":"sample.txt inspected.","criterionEvidence":[{"requirementId":"R1","inspectedPath":"sample.txt","observation":"The file contains )" +
    kLiteral + R"(.","status":"passed"}]})";

// The whole real stack of one Inspect run.
struct Stack {
    Leaf leaf;
    InMemoryProviderRepository providerRepository;
    RecordingCredentialStore credentials;
    std::unique_ptr<providers::RealProviderAgentSessionFactory> sessionFactory;
    CountingExecutor executor;
    InMemoryAgentToolSessionRepository toolSessions;
    InMemoryAgentToolAuditRepository toolAudits;
    RejectingProposalRepository proposalRepository;
    std::unique_ptr<ai::infrastructure::FileChangeProposalStore> proposalStore;
    std::unique_ptr<AgentToolExecutionService> toolExecution;
    std::unique_ptr<ChangeProposalService> changeProposals;
    std::unique_ptr<AgentToolTurnLoopRunner> runner;

    // No policy: the production two-argument factory (the default, strict-refusing path). A policy: the explicit three-argument overload.
    explicit Stack(const std::string& baseUrl, std::optional<providers::CompatibleToolSchemaPolicy> policy = std::nullopt)
    {
        if (policy.has_value()) {
            sessionFactory = std::make_unique<providers::RealProviderAgentSessionFactory>(credentials, providerRepository, *policy);
        } else {
            sessionFactory = std::make_unique<providers::RealProviderAgentSessionFactory>(credentials, providerRepository);
        }
        if (!leaf.ok()) return;   // the fault is already counted; no runner is built on a leaf that is not ours
        check(leaf.write("sample.txt", kLiteral + "\n"), "the test file was written");
        check(providerRepository.insert(providerRecord("local", baseUrl)).success(), "the local provider record was stored");
        auto store = ai::infrastructure::FileChangeProposalStore::open(leaf.proposals);
        check(store.success(), "the private proposal store opened");
        if (store.success()) proposalStore = std::move(store.value());
        auto registry = ToolRegistry::createDefaultReadOnly();
        check(registry.success(), "the default read-only registry");
        if (!registry.success() || !proposalStore) return;
        toolExecution = std::make_unique<AgentToolExecutionService>(std::move(registry.value()), executor, toolSessions, toolAudits, true);
        changeProposals = std::make_unique<ChangeProposalService>(proposalRepository, *proposalStore, nullptr);
        runner = std::make_unique<AgentToolTurnLoopRunner>(*sessionFactory, *toolExecution, *changeProposals);
    }

    [[nodiscard]] AgentToolTurnLoopRequest inspectRequest() const
    {
        AgentToolTurnLoopRequest request;
        request.sessionRequest.providerId = "provider-l4b";
        request.sessionRequest.modelId = "model-l4b";
        request.sessionRequest.apiModelId = "local-test-model";
        request.sessionRequest.systemPrompt = "INSPECT-SYSTEM";
        request.sessionRequest.userContent = "INSPECT-TASK: read sample.txt and verify requirement R1";
        request.sessionRequest.tools = toolExecution->toolDefinitions();
        request.sessionRequest.tools.push_back(submitTaskVerificationToolDefinition());
        request.sessionRequest.maxTurns = 2;                       // caller limit: the second turn is the last one
        request.sessionRequest.maxTotalToolCalls = kAgentToolTurnLoopMaxTotalToolCalls;
        request.sessionRequest.maxToolCallsPerTurn = kAgentToolTurnLoopMaxToolCallsPerTurn;
        request.sessionRequest.maxOutputTokens = 512;
        request.runId = "run-l4b";
        request.providerKind = "local";
        request.policy = AgentToolExecutionService::buildPolicy(leaf.workspace);
        request.mode = AgentToolTurnLoopMode::Inspect;
        request.requiredRequirementIds = {"R1"};
        request.requiredOutputsByRequirement["R1"] = {"sample.txt"};
        request.verificationKindsByRequirement["R1"] = ExecutionVerificationKind::InspectPaths;
        request.forceTerminalOnFinalTaskTurn = true;
        request.proposalTemplate.runId = "run-l4b";
        request.proposalTemplate.projectId = "project-l4b";
        request.proposalTemplate.providerId = "provider-l4b";
        request.proposalTemplate.modelId = "model-l4b";
        request.proposalTemplate.agentRole = "inspector";
        request.proposalTemplate.policy.projectRoot = leaf.workspace;
        return request;
    }
};

// ---- L1: the real Inspect cycle ---------------------------------------------------------------------------------------------------------
int l1InspectEndToEnd()
{
    StandGuard stand({
        {httpReply(toolTurn("call_read_1", "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn("call_verify_1", "submit_task_verification", kVerification, 260, 31)), false},
    });
    if (!stand.server.ready()) return 5;
    Stack stack(stand.server.base("/v1"));
    if (!stack.runner) return 1;
    const std::string before = stack.leaf.read("sample.txt");
    const auto namesBefore = stack.leaf.names();

    const AgentToolTurnLoopOutcome outcome = stack.runner->run(stack.inspectRequest(), std::stop_token {}, nullptr, nullptr);

    stand.server.finish();   // the join: counters are final from here
    check(stand.server.accepts() == 2 && stand.server.requests() == 2 && stand.server.repliesSent() == 2, "L1: exactly two POSTs, both answered");
    const auto seen = stand.server.captured();
    check(seen.size() == 2, "L1: two captured requests");
    if (seen.size() == 2) {
        for (const auto& request : seen) {
            check(request.requestLine == "POST /v1/chat/completions HTTP/1.1", "L1: the request line, got " + request.requestLine);
            check(!has(request.head, "Authorization"), "L1: no key, no Authorization");
        }
        const std::string& first = seen[0].body;
        const std::string& second = seen[1].body;
        check(has(first, "\"model\":\"local-test-model\"") && has(first, "\"stream\":false") && has(first, "\"max_tokens\":512") && has(first, "\"tool_choice\":\"required\"")
                  && !has(first, "parallel_tool_calls"),
            "L1: the first POST: model, stream false, max_tokens, required, parallel not restricted");
        check(has(toolsOf(first), "\"name\":\"workspace_read_file\"") && has(toolsOf(first), "\"name\":\"submit_task_verification\""), "L1: the first POST advertises the real read tools and the terminal");
        check(has(first, "INSPECT-SYSTEM") && has(first, "INSPECT-TASK"), "L1: the system prompt and the task reach the wire");
        check(!has(first, kLiteral), "L1: the literal is not anywhere before the real read");

        // The second POST: the unchanged instructions, the assistant tool_calls with the exact arguments and id, the REAL result.
        const std::string firstMessages = messagesOf(first);
        const std::string secondMessages = messagesOf(second);
        check(!firstMessages.empty() && secondMessages.rfind(firstMessages.substr(0, firstMessages.size() - 1), 0) == 0,
            "L1: POST 2 starts with exactly the messages of POST 1 (system and user unchanged)");
        check(has(secondMessages, R"("id":"call_read_1")") && has(secondMessages, R"("arguments":"{\"path\":\"sample.txt\"}")") && has(secondMessages, R"("role":"assistant")")
                  && has(secondMessages, R"("tool_call_id":"call_read_1")") && has(secondMessages, R"("role":"tool")"),
            "L1: the assistant tool_calls (exact id and arguments) and the role=tool message with the same id");
        check(has(secondMessages, kLiteral), "L1: the tool message carries the literal that only the real read could produce");
        check(has(toolsOf(second), "\"name\":\"submit_task_verification\"") && !has(toolsOf(second), "workspace_read_file"),
            "L1: only the permitted terminal is advertised on the second POST");
        check(has(second, R"("tool_choice":{"function":{"name":"submit_task_verification"},"type":"function"})") && has(second, R"("parallel_tool_calls":false)"),
            "L1: the second POST names the terminal and forbids parallel calls");
    }

    check(stack.executor.calls == 1 && stack.executor.names.size() == 1 && stack.executor.names[0] == "workspace_read_file", "L1: exactly one real filesystem read");
    check(stack.executor.results.size() == 1 && stack.executor.results[0].success && has(stack.executor.results[0].contentJson, kLiteral), "L1: the executor's own result holds the literal");
    check(outcome.success && outcome.errorCode.empty() && !outcome.cancelled, "L1: the outcome succeeded, got " + outcome.errorCode + " " + outcome.errorMessage);
    check(outcome.taskVerification.has_value() && outcome.taskVerification->schemaVersion == "manifest-task-verification.v1" && outcome.taskVerification->criterionEvidence.size() == 1
              && outcome.taskVerification->criterionEvidence[0].requirementId == "R1" && outcome.taskVerification->criterionEvidence[0].inspectedPath == "sample.txt"
              && outcome.taskVerification->criterionEvidence[0].status == ExecutionVerificationStatus::Passed && has(outcome.taskVerification->criterionEvidence[0].observation, kLiteral),
        "L1: the typed verification with the evidence of the real read");
    check(outcome.usage.inputTokens == 380 && outcome.usage.outputTokens == 49, "L1: usage is the sum of the scripted figures (120+260, 18+31), counted once");
    // totalToolCalls counts every call the provider REQUESTED in a ToolUse turn, the intercepted terminal included (read + terminal = 2);
    // the calls that were actually EXECUTED are successfulInspectionCalls and the executor's own counter (both 1).
    check(outcome.totalTurns == 2 && outcome.totalToolCalls == 2 && outcome.successfulInspectionCalls == 1 && outcome.inspectedRelativePaths == std::vector<std::string>({"sample.txt"}),
        "L1: two turns, two requested calls (read + terminal), one executed inspection, the inspected path; got turns=" + std::to_string(outcome.totalTurns) +
            " calls=" + std::to_string(outcome.totalToolCalls) + " inspections=" + std::to_string(outcome.successfulInspectionCalls));
    check(!outcome.proposal.has_value() && !outcome.workerNoChanges.has_value() && !outcome.repairAttempted && !outcome.nonEmptyRejected, "L1: no proposal, no no-change, no repair");
    check(stack.proposalRepository.accesses.load() == 0, "L1: the proposal repository was never touched");
    check(stack.leaf.read("sample.txt") == before && stack.leaf.names() == namesBefore, "L1: the workspace is unchanged");

    const auto sessions = stack.toolSessions.listForRun("run-l4b");
    check(sessions.success() && sessions.value().size() == 1, "L1: exactly one audited tool session");
    if (sessions.success() && sessions.value().size() == 1) {
        const auto turns = stack.toolSessions.listTurns(sessions.value()[0].sessionId);
        check(turns.success() && turns.value().size() == 2 && turns.value()[0].turnIndex == 0 && turns.value()[1].turnIndex == 1, "L1: two audited provider turns in order");
        if (turns.success() && turns.value().size() == 2) {
            check(turns.value()[0].inputTokens == 120 && turns.value()[0].outputTokens == 18 && turns.value()[1].inputTokens == 260 && turns.value()[1].outputTokens == 31,
                "L1: the audited turns carry the real per-turn usage");
        }
        const auto audits = stack.toolAudits.listForSession(sessions.value()[0].sessionId);
        check(audits.success() && audits.value().size() == 1 && audits.value()[0].toolName == "workspace_read_file" && audits.value()[0].providerCallId == "call_read_1"
                  && audits.value()[0].state == AgentToolCallState::Completed,
            "L1: exactly one audited tool call, completed, with the provider's call id");
    }
    return 0;
}

// ---- L2: compatible kind, exact key, path prefix, isolation of sessions, snapshot semantics -------------------------------------------------
int l2CompatibleKeyAndIsolation()
{
    const auto readTool = [] {
        AgentToolDefinition tool;
        tool.name = "read_file";
        tool.description = "Read a file";
        tool.inputSchemaJson = R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})";
        return tool;
    };
    const auto begin = [&](providers::IProviderAgentSession& session, const std::string& system, const std::string& task) {
        providers::ProviderAgentSessionRequest request;
        request.providerId = "provider-l4b";
        request.modelId = "m";
        request.apiModelId = "model-" + task;
        request.systemPrompt = system;
        request.userContent = task;
        request.tools = {readTool()};
        return session.beginSession(request, {});
    };
    const auto result = [](const std::string& id) {
        AgentToolResult value;
        value.callId = id;
        value.toolName = "read_file";
        value.success = true;
        value.contentJson = R"({"ok":true})";
        return value;
    };

    StandGuard stand({
        {httpReply(toolTurn("a1", "read_file", R"({"path":"A"})", 10, 5)), false},
        {httpReply(toolTurn("b1", "read_file", R"({"path":"B"})", 11, 6)), false},
        {httpReply(toolTurn("a2", "read_file", R"({"path":"A2"})", 12, 7)), false},
        {httpReply(toolTurn("c1", "read_file", R"({"path":"C"})", 13, 8)), false},
    });
    if (!stand.server.ready()) return 5;
    InMemoryProviderRepository providerRepository;
    RecordingCredentialStore credentials;
    credentials.expectedReference = "ref-l2";
    credentials.secret = "l2-OLD-KEY-123";
    check(providerRepository.insert(providerRecord("openai_compatible", stand.server.base("/prefix/v1"), std::string("ref-l2"))).success(), "L2: the compatible provider with a key reference");
    providers::RealProviderAgentSessionFactory factory(credentials, providerRepository);

    auto a = factory.createSession("provider-l4b", "openai_compatible");
    auto b = factory.createSession("provider-l4b", "openai_compatible");
    check(a.success() && b.success() && a.value().get() != b.value().get() && credentials.loads == 2, "L2: two distinct sessions, one key read each");
    if (!a.success() || !b.success()) return 1;

    const auto turnA = begin(*a.value(), "SYS-A", "TASK-A");
    const auto turnB = begin(*b.value(), "SYS-B", "TASK-B");
    check(turnA.success() && turnB.success(), "L2: both sessions began");

    // The record AND the key change after the first two sessions exist.
    check(providerRepository.update(providerRecord("openai_compatible", stand.server.base("/changed/v2"), std::string("ref-l2"))).success(), "L2: the provider record was edited");
    credentials.secret = "l2-NEW-KEY-456";
    const auto turnA2 = a.value()->submitToolResults({result("a1")}, {});
    check(turnA2.success(), "L2: the first session continues");
    auto c = factory.createSession("provider-l4b", "openai_compatible");
    check(c.success(), "L2: a session created after the edit");
    const auto turnC = c.success() ? begin(*c.value(), "SYS-C", "TASK-C") : turnA;
    check(turnC.success(), "L2: the new session began");

    stand.server.finish();
    check(stand.server.requests() == 4, "L2: four POSTs");
    const auto seen = stand.server.captured();
    if (seen.size() == 4) {
        const std::string oldAuth = "\r\nAuthorization: Bearer l2-OLD-KEY-123\r\n";
        const std::string newAuth = "\r\nAuthorization: Bearer l2-NEW-KEY-456\r\n";
        check(seen[0].requestLine == "POST /prefix/v1/chat/completions HTTP/1.1" && has(seen[0].head, oldAuth), "L2: session A on its own prefix path with the exact Bearer");
        check(seen[1].requestLine == "POST /prefix/v1/chat/completions HTTP/1.1" && has(seen[1].head, oldAuth), "L2: session B, created before the edit, keeps the old copy");
        check(seen[2].requestLine == "POST /prefix/v1/chat/completions HTTP/1.1" && has(seen[2].head, oldAuth), "L2: session A's next turn still uses its own copy of address and key");
        check(seen[3].requestLine == "POST /changed/v2/chat/completions HTTP/1.1" && has(seen[3].head, newAuth) && !has(seen[3].head, "OLD-KEY"), "L2: a session created after the edit uses the new record and the new key");
        check(has(seen[0].body, "SYS-A") && has(seen[0].body, "TASK-A") && !has(seen[0].body, "TASK-B"), "L2: A's first body");
        check(has(seen[1].body, "SYS-B") && has(seen[1].body, "TASK-B") && !has(seen[1].body, "TASK-A") && !has(seen[1].body, "a1"), "L2: B's body has none of A's dialogue");
        check(has(seen[2].body, "SYS-A") && has(seen[2].body, "TASK-A") && has(seen[2].body, R"("id":"a1")") && has(seen[2].body, R"("tool_call_id":"a1")")
                  && !has(seen[2].body, "TASK-B") && !has(seen[2].body, "b1") && !has(seen[2].body, "SYS-B"),
            "L2: A's second body continues A's own history only");
        check(has(seen[3].body, "SYS-C") && has(seen[3].body, "TASK-C") && !has(seen[3].body, "TASK-A") && !has(seen[3].body, "TASK-B") && !has(seen[3].body, "a1"), "L2: C starts a fresh dialogue");
        check(has(seen[0].body, R"("model":"model-TASK-A")") && has(seen[1].body, R"("model":"model-TASK-B")"), "L2: each session keeps its own model string");
    } else {
        check(false, "L2: the captured requests could not be compared");
    }
    return 0;
}

// ---- L3: the server ignores the terminal-only policy ---------------------------------------------------------------------------------------------
int l3ServerIgnoresTheTerminalPolicy()
{
    StandGuard stand({
        {httpReply(toolTurn("call_read_1", "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn("call_read_2", "workspace_read_file", R"({"path":"sample.txt"})", 130, 19)), false},
    });
    if (!stand.server.ready()) return 5;
    Stack stack(stand.server.base("/v1"));
    if (!stack.runner) return 1;
    const AgentToolTurnLoopOutcome outcome = stack.runner->run(stack.inspectRequest(), std::stop_token {}, nullptr, nullptr);
    stand.server.finish();

    check(stand.server.requests() == 2 && stand.server.accepts() == 2, "L3: exactly two POSTs (no retry, no repair session)");
    check(!outcome.success && !outcome.cancelled && !outcome.taskVerification.has_value() && !outcome.proposal.has_value(), "L3: an unsuccessful outcome without a verification or a proposal");
    check(outcome.errorCode == "agent_session.tool_policy_violation", "L3: the failure code of the existing chain, got '" + outcome.errorCode + "'");
    check(stack.executor.calls == 1, "L3: the disobedient second read was never executed (one filesystem call in total)");
    check(!outcome.repairAttempted && outcome.totalToolCalls == 1, "L3: no repair and one executed call");
    check(stack.proposalRepository.accesses.load() == 0, "L3: the proposal repository was never touched");
    return 0;
}

// ---- L4: a real strict tool stays refused -------------------------------------------------------------------------------------------------------------
int l4StrictStaysClosed()
{
    StandGuard stand({{httpReply(R"({"choices":[]})"), false}});
    if (!stand.server.ready()) return 5;
    InMemoryProviderRepository providerRepository;
    RecordingCredentialStore credentials;
    check(providerRepository.insert(providerRecord("local", stand.server.base("/v1"))).success(), "L4: the provider record");
    providers::RealProviderAgentSessionFactory factory(credentials, providerRepository);
    auto session = factory.createSession("provider-l4b", "local");
    check(session.success(), "L4: the session is created (creation contacts nothing)");
    if (!session.success()) return 1;
    const AgentToolDefinition propose = proposeChangeSetToolDefinition();
    check(propose.strictInputSchema, "L4: the real propose tool is strict");
    providers::ProviderAgentSessionRequest request;
    request.providerId = "provider-l4b";
    request.modelId = "m";
    request.apiModelId = "model";
    request.systemPrompt = "SYS";
    request.userContent = "TASK";
    request.tools = {propose};
    const auto turn = session.value()->beginSession(request, {});
    check(!turn.success() && turn.error()->code == "agent_session.strict_schema_unsupported", "L4: a strict tool is refused before any request, got " + (turn.success() ? std::string("success") : turn.error()->code));
    stand.server.finish();
    check(stand.server.accepts() == 0 && stand.server.requests() == 0 && stand.server.repliesSent() == 0, "L4: after the join the stand saw no connection at all");
    return 0;
}

// ---- L5: the validated Inspect (explicit policy), the same real chain ---------------------------------------------------------------------------
int l5ValidatedInspect()
{
    StandGuard stand({
        {httpReply(toolTurn("call_read_1", "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn("call_verify_1", "submit_task_verification", kVerification, 260, 31)), false},
    });
    if (!stand.server.ready()) return 5;
    Stack stack(stand.server.base("/v1"), providers::CompatibleToolSchemaPolicy::ValidateInApplication);
    if (!stack.runner) return 1;
    const AgentToolTurnLoopRequest request = stack.inspectRequest();
    const AgentToolTurnLoopOutcome outcome = stack.runner->run(request, std::stop_token {}, nullptr, nullptr);
    stand.server.finish();

    check(stand.server.requests() == 2 && stand.server.repliesSent() == 2, "L5: exactly two POSTs, both answered");
    check(outcome.success && outcome.errorCode.empty() && outcome.taskVerification.has_value() && outcome.taskVerification->criterionEvidence.size() == 1, "L5: the typed verification succeeded, got " + outcome.errorCode);
    check(stack.executor.calls == 1 && stack.executor.names == std::vector<std::string>({"workspace_read_file"}) && stack.executor.results.size() == 1 && has(stack.executor.results[0].contentJson, kLiteral),
        "L5: one real read whose result holds the literal");
    check(outcome.usage.inputTokens == 380 && outcome.usage.outputTokens == 49, "L5: usage is the scripted sum");
    const auto seen = stand.server.captured();
    check(seen.size() == 2, "L5: two captured requests");
    if (seen.size() == 2) {
        check(has(toolsOf(seen[0].body), "\"name\":\"workspace_read_file\"") && has(toolsOf(seen[0].body), "\"name\":\"submit_task_verification\""), "L5: the read tools and the terminal are on the wire");
        check(!has(seen[0].body, "\"strict\"") && !has(seen[1].body, "\"strict\""), "L5: no provider-side strict marker is claimed");
        check(has(messagesOf(seen[1].body), kLiteral) && has(messagesOf(seen[1].body), R"("id":"call_read_1")"), "L5: the second POST carries the real read result and the exact call id");
    }
    for (const auto& tool : request.sessionRequest.tools) {
        if (tool.name == "workspace_read_file") check(!tool.strictInputSchema, "L5: the read definition keeps its non-strict flag");
    }
    return 0;
}

// ---- L6: a non-strict read tool is validated too: nothing is executed ---------------------------------------------------------------------------
int l6ReadArgumentsAreValidated()
{
    StandGuard stand({
        {httpReply(toolTurn("call_read_bad", "workspace_read_file", R"({"path":1,"extra":true})", 120, 18)), false},
    });
    if (!stand.server.ready()) return 5;
    Stack stack(stand.server.base("/v1"), providers::CompatibleToolSchemaPolicy::ValidateInApplication);
    if (!stack.runner) return 1;
    const AgentToolTurnLoopOutcome outcome = stack.runner->run(stack.inspectRequest(), std::stop_token {}, nullptr, nullptr);
    stand.server.finish();
    check(stand.server.requests() == 1, "L6: exactly one POST (no repair, no retry)");
    check(!outcome.success && outcome.errorCode == "agent_session.arguments_schema_mismatch", "L6: the schema mismatch is the failure, got '" + outcome.errorCode + "'");
    check(stack.executor.calls == 0 && stack.executor.results.empty(), "L6: the invalid read was never executed");
    check(!outcome.taskVerification.has_value() && !outcome.proposal.has_value() && !outcome.repairAttempted, "L6: no verification, no proposal, no repair");
    return 0;
}

// ---- L7 / L8: a REAL Propose that stores a reviewable proposal and applies nothing ----------------------------------------------------------------
const std::string kCreatedContent = "CREATED-FROM-SAMPLE-7F3A91";
const std::string kProposeCreate =
    R"({"schemaVersion":"proposal-submission.v2","summary":"Create result.txt from sample.txt.","changes":[{"change_id":"c1","operation":"create","relative_path":"result.txt","source_path":null,"proposed_content":")" +
    kCreatedContent + R"("}]})";
const std::string kProposeBadOperation =
    R"({"schemaVersion":"proposal-submission.v2","summary":"Create result.txt from sample.txt.","changes":[{"change_id":"c1","operation":"copy","relative_path":"result.txt","source_path":null,"proposed_content":"x"}]})";

// The real chain of one Propose run: the validated factory, the real runner, the real ChangeProposalService on a real FileChangeProposalStore
// of this leaf and a private in-memory repository. The proposal policy allows exactly result.txt (the trusted write allocation).
struct ProposeStack {
    Leaf leaf;
    InMemoryProviderRepository providerRepository;
    RecordingCredentialStore credentials;
    std::unique_ptr<providers::RealProviderAgentSessionFactory> sessionFactory;
    CountingExecutor executor;
    InMemoryAgentToolSessionRepository toolSessions;
    InMemoryAgentToolAuditRepository toolAudits;
    InMemoryProposalRepository proposalRepository;
    std::unique_ptr<ai::infrastructure::FileChangeProposalStore> proposalStore;
    std::unique_ptr<AgentToolExecutionService> toolExecution;
    std::unique_ptr<ChangeProposalService> changeProposals;
    std::unique_ptr<AgentToolTurnLoopRunner> runner;

    explicit ProposeStack(const std::string& baseUrl)
    {
        sessionFactory = std::make_unique<providers::RealProviderAgentSessionFactory>(credentials, providerRepository, providers::CompatibleToolSchemaPolicy::ValidateInApplication);
        if (!leaf.ok()) return;
        check(leaf.write("sample.txt", kLiteral + "\n"), "the test file was written");
        check(providerRepository.insert(providerRecord("local", baseUrl)).success(), "the local provider record was stored");
        auto store = ai::infrastructure::FileChangeProposalStore::open(leaf.proposals);
        check(store.success(), "the private proposal store opened");
        if (store.success()) proposalStore = std::move(store.value());
        auto registry = ToolRegistry::createDefaultReadOnly();
        check(registry.success(), "the default read-only registry");
        if (!registry.success() || !proposalStore) return;
        toolExecution = std::make_unique<AgentToolExecutionService>(std::move(registry.value()), executor, toolSessions, toolAudits, true);
        changeProposals = std::make_unique<ChangeProposalService>(proposalRepository, *proposalStore, nullptr);
        runner = std::make_unique<AgentToolTurnLoopRunner>(*sessionFactory, *toolExecution, *changeProposals);
    }

    [[nodiscard]] AgentToolTurnLoopRequest proposeRequest() const
    {
        AgentToolTurnLoopRequest request;
        request.sessionRequest.providerId = "provider-l4b";
        request.sessionRequest.modelId = "model-l4b";
        request.sessionRequest.apiModelId = "local-test-model";
        request.sessionRequest.systemPrompt = "PROPOSE-SYSTEM";
        request.sessionRequest.userContent = "PROPOSE-TASK: read sample.txt, then create result.txt";
        request.sessionRequest.tools = toolExecution->toolDefinitions();
        request.sessionRequest.tools.push_back(proposeChangeSetToolDefinition({fs::path("result.txt")}));   // the REAL strict exact-path terminal
        request.sessionRequest.maxTurns = 2;
        request.sessionRequest.maxTotalToolCalls = kAgentToolTurnLoopMaxTotalToolCalls;
        request.sessionRequest.maxToolCallsPerTurn = kAgentToolTurnLoopMaxToolCallsPerTurn;
        request.sessionRequest.maxOutputTokens = 512;
        request.runId = "run-l4d";
        request.providerKind = "local";
        request.policy = AgentToolExecutionService::buildPolicy(leaf.workspace);
        request.mode = AgentToolTurnLoopMode::Propose;
        request.forceTerminalOnFinalTaskTurn = true;
        request.proposalTemplate.runId = "run-l4d";
        request.proposalTemplate.projectId = "project-l4d";
        request.proposalTemplate.providerId = "provider-l4b";
        request.proposalTemplate.modelId = "model-l4b";
        request.proposalTemplate.agentRole = "implementer";
        request.proposalTemplate.policy.projectRoot = leaf.workspace;
        request.proposalTemplate.policy.allowedRoots = {fs::path("result.txt")};
        request.proposalTemplate.policy.allowedRootsAreExactPaths = true;
        return request;
    }
};

int l7ValidatedProposeStoresAProposal()
{
    StandGuard stand({
        {httpReply(toolTurn("call_read_1", "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn("call_propose_1", "propose_change_set", kProposeCreate, 260, 31)), false},
    });
    if (!stand.server.ready()) return 5;
    ProposeStack stack(stand.server.base("/v1"));
    if (!stack.runner) return 1;
    const std::string sampleBefore = stack.leaf.read("sample.txt");
    const auto namesBefore = stack.leaf.names();
    const AgentToolTurnLoopRequest request = stack.proposeRequest();
    const bool strictBefore = request.sessionRequest.tools.back().strictInputSchema;

    const AgentToolTurnLoopOutcome outcome = stack.runner->run(request, std::stop_token {}, nullptr, nullptr);
    stand.server.finish();

    check(strictBefore && request.sessionRequest.tools.back().strictInputSchema, "L7: the real terminal is strict and its flag is untouched");
    check(stand.server.accepts() == 2 && stand.server.requests() == 2 && stand.server.repliesSent() == 2, "L7: exactly two POSTs, both answered");
    const auto seen = stand.server.captured();
    check(seen.size() == 2, "L7: two captured requests");
    if (seen.size() == 2) {
        const std::string& first = seen[0].body;
        const std::string& second = seen[1].body;
        check(has(toolsOf(first), "\"name\":\"propose_change_set\"") && has(toolsOf(first), "\"name\":\"workspace_read_file\"") && has(toolsOf(first), "\"enum\":[\"result.txt\"]"),
            "L7: the first POST advertises the read tools and the exact-path strict terminal as ordinary functions");
        check(!has(first, "\"strict\"") && !has(second, "\"strict\""), "L7: the wire never claims provider-side strict conformance");
        check(has(first, "PROPOSE-SYSTEM") && has(first, "PROPOSE-TASK"), "L7: the system prompt and the task reach the wire");
        const std::string firstMessages = messagesOf(first);
        const std::string secondMessages = messagesOf(second);
        check(!firstMessages.empty() && secondMessages.rfind(firstMessages.substr(0, firstMessages.size() - 1), 0) == 0, "L7: POST 2 starts with exactly the immutable system and user messages of POST 1");
        check(has(secondMessages, R"("id":"call_read_1")") && has(secondMessages, R"("arguments":"{\"path\":\"sample.txt\"}")") && has(secondMessages, R"("tool_call_id":"call_read_1")") && has(secondMessages, kLiteral),
            "L7: the second POST carries the exact call id/arguments and the REAL read result");
        check(has(second, R"("tool_choice":{"function":{"name":"propose_change_set"},"type":"function"})") && has(toolsOf(second), "\"name\":\"propose_change_set\"") && !has(toolsOf(second), "\"name\":\"workspace_read_file\""),
            "L7: the last turn is terminal-only (forced by the existing runner policy)");
    }
    check(stack.executor.calls == 1 && stack.executor.names == std::vector<std::string>({"workspace_read_file"}), "L7: exactly one real read");
    check(outcome.success && outcome.errorCode.empty() && !outcome.repairAttempted, "L7: the outcome succeeded, got " + outcome.errorCode + " " + outcome.errorMessage);
    check(outcome.usage.inputTokens == 380 && outcome.usage.outputTokens == 49, "L7: usage is the literal sum of the scripted figures");
    check(outcome.proposal.has_value() && outcome.proposal->state == ChangeSetState::ReadyForReview && outcome.proposal->changes.size() == 1, "L7: a ReadyForReview proposal with one change");
    if (outcome.proposal.has_value() && outcome.proposal->changes.size() == 1) {
        const auto& change = outcome.proposal->changes[0];
        check(change.operation == FileChangeOperation::Create && change.relativePath == fs::path("result.txt") && change.proposedContent.has_value() && *change.proposedContent == kCreatedContent,
            "L7: the change is a Create of result.txt with the scripted content");
        const auto stored = stack.changeProposals->listForRun("run-l4d");
        check(stored.success() && stored.value().size() == 1 && stored.value()[0].changeSetId == outcome.proposal->changeSetId, "L7: exactly one proposal is stored for the run");
        const auto content = stack.changeProposals->readProposedContent(outcome.proposal->changeSetId, change.changeId);
        check(content.success() && content.value() == kCreatedContent, "L7: the stored proposal content is readable through the real store");
    }
    check(stack.proposalRepository.inserts.load() == 1 && stack.proposalRepository.size() == 1, "L7: one repository insert");
    check(stack.leaf.read("sample.txt") == sampleBefore && stack.leaf.names() == namesBefore, "L7: the workspace is unchanged");
    check(!fs::exists(stack.leaf.workspace / "result.txt"), "L7: result.txt does not exist - no Apply was performed");
    return 0;
}

int l8InvalidTerminalStoresNothing()
{
    StandGuard stand({
        {httpReply(toolTurn("call_read_1", "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn("call_propose_1", "propose_change_set", kProposeBadOperation, 260, 31)), false},
    });
    if (!stand.server.ready()) return 5;
    ProposeStack stack(stand.server.base("/v1"));
    if (!stack.runner) return 1;
    const auto namesBefore = stack.leaf.names();
    const AgentToolTurnLoopOutcome outcome = stack.runner->run(stack.proposeRequest(), std::stop_token {}, nullptr, nullptr);
    stand.server.finish();

    check(stand.server.requests() == 2 && stand.server.accepts() == 2, "L8: exactly two POSTs (no repair session was requested)");
    check(!outcome.success && outcome.errorCode == "agent_session.arguments_schema_mismatch", "L8: the schema mismatch is the failure, got '" + outcome.errorCode + "'");
    check(stack.executor.calls == 1, "L8: the one read before the refused terminal was executed");
    check(!outcome.proposal.has_value() && !outcome.repairAttempted, "L8: no proposal and no repair");
    check(stack.proposalRepository.inserts.load() == 0 && stack.proposalRepository.size() == 0, "L8: the proposal repository received nothing");
    const auto stored = stack.changeProposals->listForRun("run-l4d");
    check(stored.success() && stored.value().empty(), "L8: nothing is stored for the run");
    check(stack.leaf.names() == namesBefore && !fs::exists(stack.leaf.workspace / "result.txt"), "L8: the workspace is unchanged");
    return 0;
}

// ======================================================================================================================================
// L4-e: the explicit runtime flag and the real Planner over a real BackendRuntime with its own SQLite file
// ======================================================================================================================================
const std::string kPlannerDraft = R"J({"schemaVersion":"execution-manifest-draft.v1","coordinationTasks":[],"workTasks":[{"id":"t1","objective":"Inspect sample.txt and verify requirement R1","role":"inspector","dependencies":[],"writePaths":[],"baselineRequiredReadPaths":["sample.txt"],"proposedDependencyReadPaths":[],"referencePaths":[],"excludedPaths":[],"deferredPaths":[],"acceptanceCriteria":["sample.txt holds the expected literal"],"acceptanceContract":{"schemaVersion":"execution-acceptance.v1","requirements":[{"id":"R1","description":"sample.txt holds the expected literal","requiredOutputs":["sample.txt"],"verificationKind":"inspect_paths","verificationProfileId":null,"verificationBuildProfileId":null,"verificationTargetId":null,"verificationArguments":[],"required":true,"verificationBootstrapPending":false}]},"contextReferences":[],"requestedCapability":"inspect"}],"requestedMaxParallelism":1,"requestedTokenBudget":null,"requestedCostMicros":null,"bootstrapDeclaration":null})J";

// One runtime of its OWN: its Leaf, its explicit absolute SQLite path under the leaf, its workspace with a harmless sample.txt. Member order is
// the destruction order reversed: the runtime goes first, the Leaf (declared before it) is released after every DB handle is gone.
struct RuntimeFixture {
    Leaf leaf;
    std::unique_ptr<ai::backend::BackendRuntime> runtime;

    // localOptIn: std::nullopt leaves the new field at its default (not assigned at all).
    RuntimeFixture(bool executionEnabled, std::optional<bool> localOptIn)
    {
        if (!leaf.ok()) return;
        check(leaf.write("sample.txt", kLiteral + "\n"), "the test file was written");
        ai::backend::BackendRuntimeConfig config;
        config.databasePath = leaf.root / "state" / "runtime.sqlite3";
        config.artifactRoot = leaf.root / "state" / "artifacts";
        config.enableAgentToolExecution = executionEnabled;
        if (localOptIn.has_value()) config.enableLocalApplicationValidatedAgentSessions = *localOptIn;
        runtime = std::make_unique<ai::backend::BackendRuntime>(config);
        check(runtime->storageAvailable(), "the runtime storage is available");
    }
    [[nodiscard]] fs::path databasePath() const { return leaf.root / "state" / "runtime.sqlite3"; }
};

struct Catalog {
    ProviderId providerId;
    ModelId modelId;
    bool ok {false};
};

Catalog createCatalog(ai::backend::BackendRuntime& runtime, const std::string& kind, const std::string& baseUrl,
    std::uint64_t contextWindowTokens = 8192, std::uint64_t maxOutputTokens = 512)
{
    Catalog catalog;
    const auto provider = runtime.providerCatalogService().createProvider({"L4-e " + kind, kind, baseUrl, true, std::nullopt});
    check(provider.success(), "L4-e: the " + kind + " provider was created, got " + (provider.success() ? std::string() : provider.error()->code));
    if (!provider.success()) return catalog;
    catalog.providerId = provider.value();
    CreateModelRequest model;
    model.providerId = catalog.providerId;
    model.apiModelId = "local-test-model";
    model.displayName = "Local test model";
    model.contextWindowTokens = contextWindowTokens;
    model.maxOutputTokens = maxOutputTokens;
    const auto created = runtime.providerCatalogService().createModel(model);
    check(created.success(), "L4-e: the " + kind + " model was created, got " + (created.success() ? std::string() : created.error()->code));
    if (!created.success()) return catalog;
    catalog.modelId = created.value();
    catalog.ok = true;
    return catalog;
}

// L4-h A2: the user's per-model permission for application-validated agent tools, granted through the REAL service command of this runtime
// (never by writing a string or SQL): with the opt-in flag true the runtime now requires it for every local / openai_compatible agent.
bool grantAgentAdmission(ai::backend::BackendRuntime& runtime, const Catalog& catalog, const std::string& label)
{
    const auto granted = runtime.providerCatalogService().setModelAgentToolAdmission(catalog.modelId, true);
    check(granted.success(), label + ": the agent permission was granted through the service, got " + (granted.success() ? std::string() : granted.error()->code));
    return granted.success();
}

providers::ProviderAgentSessionRequest runtimeSessionRequest(const Catalog& catalog, std::vector<AgentToolDefinition> tools)
{
    providers::ProviderAgentSessionRequest request;
    request.providerId = catalog.providerId;
    request.modelId = catalog.modelId;
    request.apiModelId = "local-test-model";
    request.systemPrompt = "RUNTIME-SYSTEM";
    request.userContent = "RUNTIME-TASK";
    request.tools = std::move(tools);
    request.maxTurns = 4;
    request.maxTotalToolCalls = 8;
    request.maxToolCallsPerTurn = 4;
    request.maxOutputTokens = 512;
    return request;
}

std::string codeOfTurn(const common::Result<providers::ProviderAgentTurnResponse>& result)
{
    return result.success() ? std::string {} : result.error()->code;
}

// ---- R1: the default: the new field is not set -> the strict definition is refused before any request -----------------------------------------
int r1RuntimeDefaultStaysStrictClosed()
{
    StandGuard stand({{httpReply(R"({"choices":[]})"), false}});
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, std::nullopt);
    if (!fixture.runtime) return 1;
    ai::backend::BackendRuntimeConfig untouched;
    check(!untouched.enableLocalApplicationValidatedAgentSessions, "R1: the new field defaults to false");
    for (const char* kind : {"local", "openai_compatible"}) {
        const Catalog catalog = createCatalog(*fixture.runtime, kind, stand.server.base("/v1"));
        if (!catalog.ok) return 1;
        auto session = fixture.runtime->agentSessionFactory().createSession(catalog.providerId, kind);
        check(session.success(), std::string("R1: the runtime factory creates a ") + kind + " session");
        if (!session.success()) continue;
        const auto turn = session.value()->beginSession(runtimeSessionRequest(catalog, {proposeChangeSetToolDefinition()}), {});
        check(codeOfTurn(turn) == "agent_session.strict_schema_unsupported", std::string("R1: ") + kind + ": the real strict definition keeps its refusal, got " + codeOfTurn(turn));
    }
    stand.server.finish();
    check(stand.server.accepts() == 0 && stand.server.requests() == 0, "R1: after the join the stand saw no connection at all");
    return 0;
}

// ---- R2: execution disabled keeps its priority over the new flag --------------------------------------------------------------------------------
int r2ExecutionDisabledBeatsTheLocalFlag()
{
    StandGuard stand({{httpReply(R"({"choices":[]})"), false}});
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(false, true);
    if (!fixture.runtime) return 1;
    check(fixture.runtime->storageAvailable() && !fixture.runtime->agentToolExecutionService().storageAvailable(), "R2: storage is fine, the agent tool execution subsystem is not available");
    const Catalog catalog = createCatalog(*fixture.runtime, "local", stand.server.base("/v1"));
    if (!catalog.ok) return 1;
    for (const char* kind : {"local", "openai_compatible", "openai"}) {
        const auto session = fixture.runtime->agentSessionFactory().createSession(catalog.providerId, kind);
        check(!session.success() && session.error()->code == "agent_session.unavailable", std::string("R2: the factory is unavailable for ") + kind + ", got " + (session.success() ? std::string("a session") : session.error()->code));
    }
    stand.server.finish();
    check(stand.server.accepts() == 0 && stand.server.requests() == 0, "R2: no HTTP at all");
    return 0;
}

// ---- R3: both flags true: the unchanged strict definition is accepted and the arguments are validated, for both compatible kinds -------------------
int r3OptInThroughTheRuntimeFactory()
{
    const std::string badArguments = R"({"schemaVersion":"proposal-submission.v2","summary":"s","changes":[{"change_id":"c1","operation":"copy","relative_path":"result.txt","source_path":null,"proposed_content":"x"}]})";
    StandGuard stand({
        {httpReply(toolTurn("c_ok_local", "propose_change_set", kProposeCreate, 10, 5)), false},
        {httpReply(toolTurn("c_bad_local", "propose_change_set", badArguments, 11, 6)), false},
        {httpReply(toolTurn("c_ok_compat", "propose_change_set", kProposeCreate, 12, 7)), false},
        {httpReply(toolTurn("c_bad_compat", "propose_change_set", badArguments, 13, 8)), false},
    });
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, true);
    if (!fixture.runtime) return 1;
    const AgentToolDefinition propose = proposeChangeSetToolDefinition();
    for (const char* kind : {"local", "openai_compatible"}) {
        const Catalog catalog = createCatalog(*fixture.runtime, kind, stand.server.base("/v1"));
        if (!catalog.ok) return 1;
        const std::string label = std::string("R3 ") + kind + ": ";
        const providers::AgentSessionModelRef modelRef {catalog.providerId, catalog.modelId, "local-test-model"};
        {
            // A2: the runtime factory enforces the permission. The two-argument overload is no bypass, and without the permission the
            // overload with the model reference refuses - both before any HTTP (the POST counters are checked at the end).
            const auto twoArguments = fixture.runtime->agentSessionFactory().createSession(catalog.providerId, kind);
            check(!twoArguments.success() && twoArguments.error()->code == "agent_admission.model_required",
                label + "the two-argument overload is refused with model_required, got " + (twoArguments.success() ? std::string("a session") : twoArguments.error()->code));
            const auto notAllowed = fixture.runtime->agentSessionFactory().createSession(catalog.providerId, kind, modelRef);
            check(!notAllowed.success() && notAllowed.error()->code == "agent_admission.not_admitted",
                label + "without the permission the model-reference overload is refused, got " + (notAllowed.success() ? std::string("a session") : notAllowed.error()->code));
            if (!grantAgentAdmission(*fixture.runtime, catalog, label + "grant")) return 1;
        }
        {
            auto session = fixture.runtime->agentSessionFactory().createSession(catalog.providerId, kind, modelRef);
            check(session.success(), label + "a session from the runtime factory");
            if (!session.success()) continue;
            const auto turn = session.value()->beginSession(runtimeSessionRequest(catalog, {propose}), {});
            check(turn.success() && turn.value().toolCalls.size() == 1 && turn.value().toolCalls[0].argumentsJson == kProposeCreate, label + "the unchanged strict definition is accepted and the valid arguments are released exactly, got " + codeOfTurn(turn));
        }
        {
            auto session = fixture.runtime->agentSessionFactory().createSession(catalog.providerId, kind, modelRef);
            check(session.success(), label + "a second session from the runtime factory");
            if (!session.success()) continue;
            const auto turn = session.value()->beginSession(runtimeSessionRequest(catalog, {propose}), {});
            check(codeOfTurn(turn) == "agent_session.arguments_schema_mismatch", label + "the invalid arguments are refused with the closed code, got " + codeOfTurn(turn));
            check(codeOfTurn(session.value()->submitToolResults({}, {})) == "agent_session.already_terminal", label + "the session is terminal and no call was published");
        }
    }
    stand.server.finish();
    check(stand.server.requests() == 4 && stand.server.repliesSent() == 4, "R3: exactly four POSTs, all answered");
    const auto seen = stand.server.captured();
    check(seen.size() == 4, "R3: four captured requests");
    for (const auto& request : seen) check(!has(request.body, "\"strict\""), "R3: no provider-side strict marker on the wire");
    check(propose.strictInputSchema, "R3: the caller's definition is unchanged");
    return 0;
}

// ---- P1 / P2 helpers ---------------------------------------------------------------------------------------------------------------------------
StageModelAssignment architectAssignment(const Catalog& catalog)
{
    StageModelAssignment assignment;
    assignment.stageType = "architect";
    assignment.providerId = catalog.providerId;
    assignment.modelId = catalog.modelId;
    assignment.timeout = std::chrono::milliseconds {30000};
    assignment.agentName = "Architect";
    assignment.instructions = "L4E-WORKER-INSTRUCTIONS";
    assignment.position = 0;
    assignment.leadArchitect = true;
    assignment.workspaceAccess = true;
    return assignment;
}

// The only direct writer of the test: ONE FK-valid Run row into THIS fixture's own database through the real SqliteRunRepository; the
// connection is closed before this returns.
bool seedRun(const fs::path& databasePath, const ProjectId& projectId, const RunId& runId, const StageModelAssignment& assignment, const fs::path& workspace)
{
    const auto database = ai::infrastructure::SqliteDatabase::open(databasePath);
    check(database.success(), "P: the seed connection to the fixture's own database opened");
    if (!database.success()) return false;
    ai::infrastructure::SqliteRunRepository runs(database.value());
    Run run;
    run.id = runId;
    run.projectId = projectId;
    run.title = "L4-e planning fixture";
    run.task = "L4-e planning fixture";
    run.workflowId = kExecutionManifestWorkflowId;
    run.status = RunStatus::Queued;
    run.assignmentSnapshot = {assignment};
    run.maxParallelism = 1;
    run.workspacePath = workspace;
    run.createdAt = std::chrono::system_clock::now();
    const auto inserted = runs.insertRun(run);
    check(inserted.success(), "P: the seed Run was inserted, got " + (inserted.success() ? std::string() : inserted.error()->code));
    return inserted.success();
}

ExecutionManifestPlannerRequest plannerRequest(const Catalog& catalog, const RunId& runId, const fs::path& workspace, const StageModelAssignment& assignment,
    const std::shared_ptr<ProviderSessionBudgetGuard>& guard, bool& baselineOk)
{
    ExecutionManifestPlannerRequest request;
    request.sessionRequest.providerId = catalog.providerId;
    request.sessionRequest.modelId = catalog.modelId;
    request.sessionRequest.apiModelId = "local-test-model";
    request.sessionRequest.userContent = "PLAN-TASK: inspect sample.txt";
    request.sessionRequest.maxOutputTokens = 512;
    request.sessionRequest.turnTimeout = std::chrono::milliseconds {30000};
    request.sessionRequest.maxTurns = kAgentToolTurnLoopMaxTurns;
    request.sessionRequest.maxTotalToolCalls = kAgentToolTurnLoopMaxTotalToolCalls;
    request.sessionRequest.maxToolCallsPerTurn = kAgentToolTurnLoopMaxToolCallsPerTurn;
    request.runId = runId;
    request.providerKind = "local";
    request.inspectPolicy = AgentToolExecutionService::buildPolicy(workspace);
    request.trustedManifestPolicy.maxParallelism = 1;
    request.trustedManifestPolicy.maximumCapability = WorkspaceCapability::Inspect;
    request.trustedRouting = ManifestRouting::fromAssignments({assignment});
    auto baseline = WorkspaceBaselineProvenance::capture(request.inspectPolicy);
    baselineOk = baseline.success();
    if (baseline.success()) request.baselineSnapshot = baseline.value();
    request.providerBudgetGuard = guard;
    return request;
}

std::shared_ptr<ProviderSessionBudgetGuard> makeGuard()
{
    ProviderExecutionBudgetPolicy policy;   // the defaults are explicit finite limits; set the ones this fixture relies on
    policy.maxInputTokens = 100000;
    policy.maxOutputTokens = 20000;
    policy.maxTurns = 24;
    policy.maxToolCalls = 64;
    policy.maxToolResultBytes = 1024 * 1024;
    policy.maxWallTimeMs = 5 * 60 * 1000;
    policy.maxRequestTimeMs = 60 * 1000;
    return std::make_shared<ProviderSessionBudgetGuard>(policy);
}

// ---- P1: the real Planner, two HTTP turns, a frozen and persisted Manifest, a real route ----------------------------------------------------------
int p1PlannerFreezesAManifest()
{
    StandGuard stand({
        {httpReply(toolTurn("call_plan_read_1", "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn("call_plan_manifest_1", "submit_execution_manifest_draft", kPlannerDraft, 260, 31)), false},
    });
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, true);
    if (!fixture.runtime) return 1;
    auto& runtime = *fixture.runtime;
    const Catalog catalog = createCatalog(runtime, "local", stand.server.base("/v1"));
    if (!catalog.ok) return 1;
    if (!grantAgentAdmission(runtime, catalog, "P1")) return 1;
    const auto project = runtime.projectService().createProject({"L4-e project", "planning fixture", fixture.leaf.workspace});
    check(project.success(), "P1: the project was created, got " + (project.success() ? std::string() : project.error()->code));
    if (!project.success()) return 1;
    const RunId runId = "run-l4e-p1";
    const StageModelAssignment assignment = architectAssignment(catalog);
    if (!seedRun(fixture.databasePath(), project.value().id, runId, assignment, fixture.leaf.workspace)) return 1;

    const std::string sampleBefore = fixture.leaf.read("sample.txt");
    const auto namesBefore = fixture.leaf.names();
    const auto guard = makeGuard();
    bool baselineOk = false;
    auto request = plannerRequest(catalog, runId, fixture.leaf.workspace, assignment, guard, baselineOk);
    check(baselineOk, "P1: the real baseline snapshot was captured");
    const ManifestRoutingRecord trusted = *request.trustedRouting;

    ExecutionManifestPlanner planner(runtime.agentSessionFactory(), runtime.agentToolExecutionService(), runtime.executionManifestService());
    const ExecutionManifestPlannerOutcome outcome = planner.plan(std::move(request), std::stop_token {});
    stand.server.finish();

    check(outcome.success && outcome.errorCode.empty() && outcome.disposition == PlanningDisposition::ManifestReady && outcome.manifest.has_value(),
        "P1: the Planner outcome succeeded with a Manifest, got '" + outcome.errorCode + "' " + outcome.errorMessage);
    check(outcome.repairAttempts == 0 && outcome.primaryRejectionCode.empty(), "P1: no repair");
    check(stand.server.accepts() == 2 && stand.server.requests() == 2 && stand.server.repliesSent() == 2, "P1: exactly two POSTs, both answered");
    check(outcome.usage.inputTokens == 380 && outcome.usage.outputTokens == 49, "P1: usage is the literal sum of the scripted figures");
    check(outcome.totalTurns == 2 && outcome.successfulInspectionCalls == 1, "P1: two provider turns and one successful inspection");

    const auto seen = stand.server.captured();
    check(seen.size() == 2, "P1: two captured requests");
    if (seen.size() == 2) {
        const std::string& first = seen[0].body;
        const std::string& second = seen[1].body;
        check(has(first, "\"model\":\"local-test-model\"") && has(first, "\"stream\":false"), "P1: model and stream on the first POST");
        check(has(toolsOf(first), "\"name\":\"workspace_read_file\"") && has(toolsOf(first), "\"name\":\"submit_execution_manifest_draft\""), "P1: the real read tools and the real draft terminal are advertised");
        check(!has(first, "\"strict\"") && !has(second, "\"strict\""), "P1: no provider-side strict marker is claimed");
        const auto root = nlohmann::json::parse(first, nullptr, false);
        bool sameSchema = false;
        if (!root.is_discarded() && root.contains("tools") && root["tools"].is_array()) {
            for (const auto& entry : root["tools"]) {
                if (entry["function"]["name"] == "submit_execution_manifest_draft") {
                    sameSchema = entry["function"]["parameters"] == nlohmann::json::parse(submitExecutionManifestDraftToolDefinition().inputSchemaJson);
                }
            }
        }
        check(sameSchema, "P1: the advertised draft schema is semantically the product definition's");
        check(has(first, "PLAN-TASK"), "P1: the user task reaches the wire");
        const std::string firstMessages = messagesOf(first);
        const std::string secondMessages = messagesOf(second);
        check(!firstMessages.empty() && secondMessages.rfind(firstMessages.substr(0, firstMessages.size() - 1), 0) == 0, "P1: POST 2 starts with exactly the immutable system and user messages of POST 1");
        check(has(secondMessages, R"("id":"call_plan_read_1")") && has(secondMessages, R"("arguments":"{\"path\":\"sample.txt\"}")") && has(secondMessages, R"("tool_call_id":"call_plan_read_1")") && has(secondMessages, kLiteral),
            "P1: the second POST carries the exact call id/arguments and the REAL read result of the runtime's own executor");
        check(has(toolsOf(second), "\"name\":\"submit_execution_manifest_draft\""), "P1: the terminal is still advertised on the second POST");
    }

    // the runtime's own audit
    const auto sessions = runtime.agentToolSessionRepository().listForRun(runId);
    check(sessions.success() && sessions.value().size() == 1, "P1: exactly one audited tool session");
    if (sessions.success() && sessions.value().size() == 1) {
        const auto turns = runtime.agentToolSessionRepository().listTurns(sessions.value()[0].sessionId);
        check(turns.success() && turns.value().size() == 2 && turns.value()[0].inputTokens == 120 && turns.value()[0].outputTokens == 18 && turns.value()[1].inputTokens == 260 && turns.value()[1].outputTokens == 31,
            "P1: two audited provider turns with the real per-turn usage");
        const auto audits = runtime.agentToolAuditRepository().listForSession(sessions.value()[0].sessionId);
        check(audits.success() && audits.value().size() == 1 && audits.value()[0].toolName == "workspace_read_file" && audits.value()[0].providerCallId == "call_plan_read_1" && audits.value()[0].state == AgentToolCallState::Completed,
            "P1: exactly one completed audited read, with the provider's call id");
    }

    // the real budget guard
    const auto usage = guard->usage();
    check(usage.turnsStarted == 2 && usage.turnsCompleted == 2 && usage.inputTokens == 380 && usage.outputTokens == 49 && usage.stopCode.empty() && usage.usageAuthoritative,
        "P1: the real guard counted two started/completed turns and the literal tokens, no stop code");

    // the frozen Manifest: through the runtime and through an independent connection of this fixture
    const auto stored = runtime.executionManifestService().findForRun(runId);
    check(stored.success() && stored.value().has_value(), "P1: the runtime finds the frozen Manifest");
    std::optional<ExecutionManifest> persisted;
    {
        const auto database = ai::infrastructure::SqliteDatabase::open(fixture.databasePath());
        check(database.success(), "P1: the independent read connection opened");
        if (database.success()) {
            const ai::infrastructure::SqliteExecutionManifestRepository repository(database.value());
            const auto found = repository.findForRun(runId);
            check(found.success() && found.value().has_value(), "P1: the Manifest is persisted in the fixture's own SQLite file");
            if (found.success()) persisted = found.value();
        }
    }
    if (stored.success() && stored.value().has_value() && persisted.has_value() && outcome.manifest.has_value()) {
        const ExecutionManifest& manifest = *stored.value();
        check(persisted->runId == runId && manifest.runId == runId && outcome.manifest->runId == runId, "P1: the same Run id everywhere");
        check(manifest.tasks.size() == 1 && persisted->tasks.size() == 1 && manifest.tasks[0].id == "t1" && persisted->tasks[0].id == "t1", "P1: one task t1 in both reads");
        check(manifest.tasks[0].requestedCapability == WorkspaceCapability::Inspect && manifest.tasks[0].requiredReadPaths == std::vector<fs::path>({fs::path("sample.txt")}) && manifest.tasks[0].ownedPaths.empty() && manifest.tasks[0].plannedCreatePaths.empty(),
            "P1: an Inspect task that reads sample.txt and writes nothing");
        check(manifest.tasks[0].acceptanceContract.has_value() && manifest.tasks[0].acceptanceContract->requirements.size() == 1 && manifest.tasks[0].acceptanceContract->requirements[0].id == "R1",
            "P1: the acceptance contract with the required R1");
        check(manifest.policy.maxParallelism == 1 && persisted->policy.maxParallelism == 1 && manifest.policy.maximumCapability == WorkspaceCapability::Inspect, "P1: the trusted policy, never the server's");
        check(manifest.routing.has_value() && persisted->routing.has_value() && manifest.routing->fingerprint == trusted.fingerprint && persisted->routing->fingerprint == trusted.fingerprint && manifest.routing->members.size() == 1,
            "P1: the frozen routing record is the trusted one (same fingerprint)");

        // the route from the STORED record and trusted copies of the catalog facts
        const auto provider = runtime.providerCatalogService().findProvider(catalog.providerId);
        const auto model = runtime.providerCatalogService().findModel(catalog.modelId);
        check(provider.success() && provider.value().has_value() && model.success() && model.value().has_value(), "P1: the catalog copies for the route");
        if (provider.success() && provider.value().has_value() && model.success() && model.value().has_value() && persisted->routing.has_value()) {
            TaskRouteInput input;
            input.memberId = assignment.stageType;
            input.provider = *provider.value();
            input.model = *model.value();
            input.role = ManifestRouting::effectiveRole(assignment);
            input.instructions = assignment.instructions;
            input.leadArchitect = assignment.leadArchitect;
            input.workspaceAccess = assignment.workspaceAccess;
            input.position = assignment.position;
            input.timeoutMs = ManifestRouting::effectiveTimeoutMs(assignment);
            const auto resolver = TaskRouteResolver::create(*persisted->routing, {input}, 512);
            check(resolver.success(), "P1: the route resolver was created from the persisted record, got " + (resolver.success() ? std::string() : resolver.error()->code));
            if (resolver.success()) {
                const auto route = resolver.value().resolve(persisted->tasks[0]);
                check(route.success(), "P1: the Inspect task resolves, got " + (route.success() ? std::string() : route.error()->code));
                if (route.success()) {
                    check(route.value().providerId == catalog.providerId && route.value().modelId == catalog.modelId && route.value().apiModelId == "local-test-model" && route.value().providerKind == "local"
                              && route.value().memberId == "architect" && route.value().agentRole == persisted->tasks[0].role && persisted->tasks[0].role == "inspector" && route.value().maxOutputTokens == 512,
                        "P1: the route is the local provider/model/member of the fixture, the single-assignment role is the TASK role (inspector), the output ceiling is the Run one");
                    // SingleAssignment never copies the instruction text into the route (only a Roster does); its identity is the frozen hash that
                    // TaskRouteResolver::create just verified (P2 shows a different text is refused).
                    check(route.value().workerInstructions.empty(), "P1: a single-assignment route carries no worker instruction text, as designed");
                }
            }
        }
    }

    check(fixture.leaf.read("sample.txt") == sampleBefore && fixture.leaf.names() == namesBefore, "P1: the workspace is unchanged");
    const auto proposals = runtime.changeProposalService().listForProject(project.value().id);
    check(proposals.success() && proposals.value().empty(), "P1: no proposal exists - nothing was applied");
    return 0;
}

// ---- P2: identity refusals ------------------------------------------------------------------------------------------------------------------
int p2IdentityRefusals()
{
    StandGuard stand({{httpReply(R"({"choices":[]})"), false}});
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, true);
    if (!fixture.runtime) return 1;
    auto& runtime = *fixture.runtime;
    const Catalog catalog = createCatalog(runtime, "local", stand.server.base("/v1"));
    if (!catalog.ok) return 1;
    const auto project = runtime.projectService().createProject({"L4-e project", "identity fixture", fixture.leaf.workspace});
    check(project.success(), "P2: the project was created, got " + (project.success() ? std::string() : project.error()->code));
    if (!project.success()) return 1;
    const RunId runId = "run-l4e-p2";
    const StageModelAssignment assignment = architectAssignment(catalog);
    if (!seedRun(fixture.databasePath(), project.value().id, runId, assignment, fixture.leaf.workspace)) return 1;

    bool baselineOk = false;
    auto request = plannerRequest(catalog, runId, fixture.leaf.workspace, assignment, makeGuard(), baselineOk);
    check(baselineOk, "P2: the real baseline snapshot was captured");
    request.trustedRouting->fingerprint = std::string(64, '0');   // a corrupted record
    ExecutionManifestPlanner planner(runtime.agentSessionFactory(), runtime.agentToolExecutionService(), runtime.executionManifestService());
    const auto outcome = planner.plan(std::move(request), std::stop_token {});
    check(!outcome.success && outcome.errorCode == "planner.routing_invalid" && !outcome.manifest.has_value(), "P2: a corrupted routing record is refused, got '" + outcome.errorCode + "'");
    const auto stored = runtime.executionManifestService().findForRun(runId);
    check(stored.success() && !stored.value().has_value(), "P2: no Manifest was written");
    const auto sessions = runtime.agentToolSessionRepository().listForRun(runId);
    check(sessions.success() && sessions.value().empty(), "P2: no tool session was begun");

    // a resolver over inputs that disagree with the frozen record
    const auto record = ManifestRouting::fromAssignments({assignment});
    const auto provider = runtime.providerCatalogService().findProvider(catalog.providerId);
    const auto model = runtime.providerCatalogService().findModel(catalog.modelId);
    check(provider.success() && provider.value().has_value(), "P2: the provider copy for the resolver was found");
    check(model.success() && model.value().has_value(), "P2: the model copy for the resolver was found");
    if (provider.success() && provider.value().has_value() && model.success() && model.value().has_value()) {
        const auto base = [&] {
            TaskRouteInput input;
            input.memberId = assignment.stageType;
            input.provider = *provider.value();
            input.model = *model.value();
            input.role = ManifestRouting::effectiveRole(assignment);
            input.instructions = assignment.instructions;
            input.leadArchitect = assignment.leadArchitect;
            input.workspaceAccess = assignment.workspaceAccess;
            input.position = assignment.position;
            input.timeoutMs = ManifestRouting::effectiveTimeoutMs(assignment);
            return input;
        };
        check(TaskRouteResolver::create(record, {base()}, 512).success(), "P2: control: the agreeing inputs are accepted");
        auto otherModel = base();
        otherModel.model.id = "another-model-id";
        const auto mismatchModel = TaskRouteResolver::create(record, {otherModel}, 512);
        check(!mismatchModel.success() && mismatchModel.error()->code == kRouteIdentityMismatchCode, "P2: a different model identity is refused, got " + (mismatchModel.success() ? std::string("success") : mismatchModel.error()->code));
        auto otherProvider = base();
        otherProvider.provider.id = "another-provider-id";
        const auto mismatchProvider = TaskRouteResolver::create(record, {otherProvider}, 512);
        check(!mismatchProvider.success() && mismatchProvider.error()->code == kRouteIdentityMismatchCode, "P2: a different provider identity is refused, got " + (mismatchProvider.success() ? std::string("success") : mismatchProvider.error()->code));
        auto otherInstructions = base();
        otherInstructions.instructions = "DIFFERENT-INSTRUCTIONS";
        const auto mismatchInstructions = TaskRouteResolver::create(record, {otherInstructions}, 512);
        check(!mismatchInstructions.success() && mismatchInstructions.error()->code == kRouteIdentityMismatchCode, "P2: different member instructions are refused");
    } else {
        check(false, "P2: the identity assertions could not run because the catalog copies are missing");
    }
    stand.server.finish();
    check(stand.server.accepts() == 0 && stand.server.requests() == 0, "P2: the stand saw no connection at all");
    return 0;
}

// ======================================================================================================================================
// L4-f: a complete read-only Manifest Run through the public startRun
// ======================================================================================================================================
StageModelAssignment fullRunAssignment(const Catalog& catalog)
{
    StageModelAssignment assignment;
    assignment.stageType = "architect";
    assignment.providerId = catalog.providerId;
    assignment.modelId = catalog.modelId;
    assignment.timeout = std::chrono::milliseconds {30000};
    assignment.agentName = "Architect";
    assignment.role = "lead";
    assignment.instructions = "L4F-INSTRUCTIONS";
    assignment.position = 0;
    assignment.leadArchitect = true;
    assignment.workspaceAccess = true;
    return assignment;
}

StartRunRequest fullRunRequest(const ProjectId& projectId, const StageModelAssignment& assignment)
{
    StartRunRequest request;
    request.projectId = projectId;
    request.title = "L4-f read-only audit";
    request.task = "Audit sample.txt and verify requirement R1";
    request.workflowId = kExecutionManifestWorkflowId;
    request.assignmentOverrides = {assignment};
    request.providerBudget.maxTurns = 24;
    request.providerBudget.maxInputTokens = 100000;
    request.providerBudget.maxOutputTokens = 8192;
    request.providerBudget.maxToolCalls = 64;
    request.maxParallelism = 1;
    // An audit Run: the explicit policy of THIS request (the default RequireManifest would refuse an inspect-only graph).
    request.planningCompletionPolicy = PlanningCompletionPolicy::AllowEvidenceBackedNoChanges;
    request.verificationRepairPolicy = VerificationRepairPolicy::Disabled;
    return request;
}

bool isTerminalStatus(RunStatus status)
{
    return status == RunStatus::Completed || status == RunStatus::Failed || status == RunStatus::Cancelled || status == RunStatus::Interrupted;
}

// A finite, checked wait for a terminal Run through the real findRun. The limit is the stand's budget, not a product deadline. Every read error
// and the expiry are recorded failures; on expiry the Run is cancelled (the runtime teardown joins it).
std::optional<Run> awaitTerminalRun(ai::backend::BackendRuntime& runtime, const RunId& runId, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (true) {
        const auto found = runtime.orchestrationService().findRun(runId);
        if (!found.success()) {
            check(false, "F: findRun failed: " + found.error()->code);
            return std::nullopt;
        }
        if (found.value().has_value() && isTerminalStatus(found.value()->status)) return found.value();
        if (std::chrono::steady_clock::now() >= deadline) {
            check(false, "F: the Run did not reach a terminal status in time");
            const auto cancelled = runtime.orchestrationService().cancelRun(runId);
            check(cancelled.success(), "F: the timed-out Run was asked to cancel, got " + (cancelled.success() ? std::string() : cancelled.error()->code));
            return std::nullopt;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds {10});
    }
}

std::string artifactText(ai::backend::BackendRuntime& runtime, const std::vector<Artifact>& artifacts, const std::string& name)
{
    for (const auto& artifact : artifacts) {
        if (artifact.name != name) continue;
        const auto content = runtime.artifactService().getArtifactContent(artifact.id);
        check(content.success(), "F: artifact " + name + " is readable, got " + (content.success() ? std::string() : content.error()->code));
        return content.success() ? content.value() : std::string {};
    }
    check(false, "F: artifact " + name + " exists");
    return {};
}

// Everything the F scenarios read from the Run's own SQLite file through the typed infrastructure repositories (a fresh connection).
struct DurableView {
    bool ok {false};
    std::optional<Run> run;
    std::vector<RunStage> stages;
    std::optional<ExecutionManifest> manifest;
    std::vector<ManifestTaskExecutionRecord> tasks;
    std::vector<ManifestTaskNoChangesRecord> noChanges;
    std::vector<ModelExecution> executions;
    std::optional<VerificationEnvironmentSnapshot> environment;
    std::optional<ProjectReadinessRecord> readiness;
    std::vector<AgentToolSession> sessions;
    std::vector<std::vector<AgentProviderTurn>> turns;
    std::vector<std::vector<AgentToolAuditRecord>> audits;
};

DurableView readDurable(const fs::path& databasePath, const RunId& runId)
{
    DurableView view;
    const auto database = ai::infrastructure::SqliteDatabase::open(databasePath);
    check(database.success(), "F: the durable read connection opened");
    if (!database.success()) return view;
    const ai::infrastructure::SqliteRunRepository runs(database.value());
    const ai::infrastructure::SqliteExecutionManifestRepository manifests(database.value());
    const ai::infrastructure::SqliteManifestTaskExecutionRepository taskRepository(database.value());
    const ai::infrastructure::SqliteModelExecutionRepository executions(database.value());
    const ai::infrastructure::SqliteAgentToolSessionRepository sessions(database.value());
    const ai::infrastructure::SqliteAgentToolAuditRepository audits(database.value());
    const ai::infrastructure::SqliteVerificationEnvironmentRepository environments(database.value());
    const auto environment = environments.findForRun(runId);
    check(environment.success(), "F: the discovery snapshot was read from the Run's SQLite");
    if (environment.success()) view.environment = environment.value();
    const auto run = runs.findRun(runId);
    const auto stages = runs.listStages(runId);
    const auto manifest = manifests.findForRun(runId);
    const auto tasks = taskRepository.listForRun(runId);
    const auto noChanges = taskRepository.listNoChangesForRun(runId);
    const auto executionRows = executions.listExecutions(ModelExecutionSource::Run, runId);
    const auto sessionRows = sessions.listForRun(runId);
    check(run.success() && stages.success() && manifest.success() && tasks.success() && noChanges.success() && executionRows.success() && sessionRows.success(),
        "F: every durable read succeeded");
    if (!(run.success() && stages.success() && manifest.success() && tasks.success() && noChanges.success() && executionRows.success() && sessionRows.success())) return view;
    view.run = run.value();
    if (run.value().has_value()) {
        const ai::infrastructure::SqliteProjectReadinessRepository readiness(database.value());
        const auto record = readiness.find(run.value()->projectId);
        check(record.success(), "F: the project readiness record was read from the Run's SQLite");
        if (record.success()) view.readiness = record.value();
    }
    view.stages = stages.value();
    view.manifest = manifest.value();
    view.tasks = tasks.value();
    view.noChanges = noChanges.value();
    view.executions = executionRows.value();
    view.sessions = sessionRows.value();
    for (const auto& session : view.sessions) {
        const auto turnRows = sessions.listTurns(session.sessionId);
        const auto auditRows = audits.listForSession(session.sessionId);
        check(turnRows.success() && auditRows.success(), "F: the audit rows of a session were read");
        view.turns.push_back(turnRows.success() ? turnRows.value() : std::vector<AgentProviderTurn> {});
        view.audits.push_back(auditRows.success() ? auditRows.value() : std::vector<AgentToolAuditRecord> {});
    }
    view.ok = true;
    return view;
}

// True only when `candidate` is a PROPER descendant of `root` by path COMPONENTS (never by string prefix): both must be absolute, `..` is
// resolved lexically first, a sibling that merely shares a name prefix ("leaf" / "leaf-other"), the root itself, a parent and anything relative
// or empty are refused. Pure: no file system access.
bool isProperDescendant(const fs::path& root, const fs::path& candidate)
{
    if (root.empty() || candidate.empty() || !root.is_absolute() || !candidate.is_absolute()) return false;
    const auto components = [](const fs::path& path) {
        std::vector<fs::path> parts;
        for (const fs::path& part : path.lexically_normal()) {
            if (!part.empty()) parts.push_back(part);   // a trailing separator yields one empty element
        }
        return parts;
    };
    const auto rootParts = components(root);
    const auto candidateParts = components(candidate);
    if (candidateParts.size() <= rootParts.size()) return false;
    for (std::size_t index = 0; index < rootParts.size(); ++index) {
        if (candidateParts[index] != rootParts[index]) return false;
    }
    for (std::size_t index = rootParts.size(); index < candidateParts.size(); ++index) {
        if (candidateParts[index] == "..") return false;
    }
    return true;
}

// The attributes of an entry exactly as Windows reports them; a failure is the caller's failure, never a default.
bool readWindowsAttributes(const fs::path& path, DWORD& attributes)
{
    attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES;
}

// The workspace entries of a leaf split into the SOURCE set (everything outside build/) and a verdict on the generated tree: every entry under
// build/ must be build itself or lie inside build/l4f and stay a proper component-wise descendant of the canonical workspace. NO entry (the
// root, a source, build, build/l4f or anything below) may be a reparse point or a symlink: that is judged from the entry's own attributes
// BEFORE it is classified or entered, and an entry that is refused is never descended into. Every query that can fail (iteration, attributes,
// status, canonical path) is a recorded failure of the audit (ok stays false), never a skipped entry. (An OS failure branch is not
// provoked by this test: that part is covered by code, not by a fault injection.)
struct WorkspaceLayout {
    bool ok {false};
    std::vector<std::string> sources;   // sorted relative generic paths outside build/
    bool generatedContained {true};
    std::size_t generatedEntries {0};
};

WorkspaceLayout inspectWorkspaceLayout(const fs::path& workspace)
{
    WorkspaceLayout layout;
    const auto fail = [&layout](const std::string& why) {
        check(false, "F1: the workspace audit failed: " + why);
        layout.ok = false;
        return layout;
    };
    if (!workspace.is_absolute()) return fail("the workspace path is not absolute");
    const fs::path lexicalRoot = workspace.lexically_normal();
    std::error_code ec;
    const fs::path canonicalRoot = fs::canonical(workspace, ec);
    if (ec) return fail("the workspace could not be resolved (" + ec.message() + ")");
    DWORD rootAttributes = 0;
    if (!readWindowsAttributes(workspace, rootAttributes)) return fail("the attributes of the workspace root could not be read");
    if ((rootAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return fail("the workspace root is a reparse point");

    std::vector<fs::path> pending {lexicalRoot};
    while (!pending.empty()) {
        const fs::path directory = pending.back();
        pending.pop_back();
        fs::directory_iterator it(directory, ec);   // no skip_permission_denied: a refusal is an error
        if (ec) return fail("a directory could not be opened (" + ec.message() + ")");
        for (; it != fs::directory_iterator(); it.increment(ec)) {
            if (ec) return fail("a directory could not be advanced (" + ec.message() + ")");
            const fs::path entry = it->path();   // lexical: <directory>/<name>, nothing resolved yet
            DWORD attributes = 0;
            if (!readWindowsAttributes(entry, attributes)) return fail("the attributes of an entry could not be read");
            if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return fail("an entry is a reparse point");
            const fs::file_status status = fs::symlink_status(entry, ec);
            if (ec) return fail("the status of an entry could not be read (" + ec.message() + ")");
            if (fs::is_symlink(status)) return fail("an entry is a symlink");
            const std::string text = entry.lexically_relative(lexicalRoot).generic_string();
            if (text.empty() || text == "." || text.rfind("..", 0) == 0) return fail("an entry has no valid path relative to the workspace");
            const bool underBuild = text == "build" || text.rfind("build/", 0) == 0;
            if (!underBuild) {
                layout.sources.push_back(text);
            } else {
                ++layout.generatedEntries;
                const bool insideL4f = text == "build" || text == "build/l4f" || text.rfind("build/l4f/", 0) == 0;
                const fs::path canonical = fs::canonical(entry, ec);
                if (ec) return fail("an entry could not be resolved (" + ec.message() + ")");
                if (!insideL4f || !isProperDescendant(canonicalRoot, canonical)) layout.generatedContained = false;
            }
            if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) pending.push_back(entry);
        }
        if (ec) return fail("a directory could not be listed (" + ec.message() + ")");
    }
    std::sort(layout.sources.begin(), layout.sources.end());
    layout.ok = true;
    return layout;
}

// A small pure control of the component-wise boundary rule above (no file system, no process, no link is created): this checks the ALGORITHM of the
// boundary, not the frequency of Win32 errors and not file system races.
int dControlsOfTheBoundary()
{
    const fs::path root("C:/a/leaf");
    check(isProperDescendant(root, fs::path("C:/a/leaf/build/l4f")), "D: an ordinary descendant is contained");
    check(isProperDescendant(fs::path("C:/a/leaf/"), fs::path("C:/a/leaf/x")), "D: a root with a trailing separator holds its child");
    check(isProperDescendant(root, fs::path("C:/a/leaf/x/../y")), "D: a path that stays inside after resolving .. is contained");
    check(!isProperDescendant(root, fs::path("C:/a/leaf-other/x")), "D: a sibling that shares the string prefix is not contained");
    check(!isProperDescendant(root, fs::path("C:/a/leaf-other")), "D: a sibling with the same prefix is not contained");
    check(!isProperDescendant(root, fs::path("C:/a/leaf")), "D: the root itself is not a proper descendant");
    check(!isProperDescendant(root, fs::path("C:/a")), "D: the parent is not contained");
    check(!isProperDescendant(root, fs::path("C:/a/leaf/../other")), "D: an escape through .. is not contained");
    check(!isProperDescendant(root, fs::path("C:/a/leaf/..")), "D: .. alone resolves to the parent and is not contained");
    check(!isProperDescendant(root, fs::path("leaf/x")), "D: a relative candidate is refused");
    check(!isProperDescendant(fs::path("a/leaf"), fs::path("C:/a/leaf/x")), "D: a relative root is refused");
    check(!isProperDescendant(fs::path(), fs::path("C:/a/leaf/x")) && !isProperDescendant(root, fs::path()), "D: an empty path is refused");
    return 0;
}

const std::string kF1PlanReadId = "call_f1_plan_read";
const std::string kF1PlanTerminalId = "call_f1_plan_manifest";
const std::string kF1WorkReadId = "call_f1_work_read";
const std::string kF1WorkTerminalId = "call_f1_work_verify";

// The messages array of a captured request body, parsed (never searched as raw text).
nlohmann::json messagesJson(const std::string& body)
{
    const auto root = nlohmann::json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.contains("messages") || !root["messages"].is_array()) return nlohmann::json::array();
    return root["messages"];
}

// ---- F1: opt-in true: Planner -> worker -> combined verification, all through startRun -------------------------------------------------------------
int f1FullReadOnlyRun()
{
    StandGuard stand({
        {httpReply(toolTurn(kF1PlanReadId, "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn(kF1PlanTerminalId, "submit_execution_manifest_draft", kPlannerDraft, 260, 31)), false},
        {httpReply(toolTurn(kF1WorkReadId, "workspace_read_file", R"({"path":"sample.txt"})", 100, 12)), false},
        {httpReply(toolTurn(kF1WorkTerminalId, "submit_task_verification", kVerification, 140, 16)), false},
    });
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, true);
    if (!fixture.runtime) return 1;
    auto& runtime = *fixture.runtime;
    const Catalog catalog = createCatalog(runtime, "local", stand.server.base("/v1"), 32768, 8192);
    if (!catalog.ok) return 1;
    const auto project = runtime.projectService().createProject({"L4-f project", "full run fixture", fixture.leaf.workspace});
    check(project.success(), "F1: the project was created, got " + (project.success() ? std::string() : project.error()->code));
    if (!project.success()) return 1;

    // the verification scratch: a short folder of this leaf, outside the workspace
    const fs::path scratchPath = fixture.leaf.root / "vs";
    const auto scratch = runtime.verificationScratchService().set(scratchPath);
    check(scratch.success(), "F1: the scratch folder was configured, got " + (scratch.success() ? std::string() : scratch.error()->code));
    if (!scratch.success()) return 1;
    const std::string scratchText = scratch.value().path.lexically_normal().generic_string();
    const std::string rootText = fixture.leaf.root.lexically_normal().generic_string();
    const std::string workspaceText = fixture.leaf.workspace.lexically_normal().generic_string();
    check(scratchText.rfind(rootText, 0) == 0 && scratchText.rfind(workspaceText, 0) != 0, "F1: the scratch folder is inside the leaf and outside the workspace");

    // The minimal REAL CMake profile that makes discovery see an ExistingProfile (a literal test fixture in THIS workspace, not a tracked file):
    // a language-free project with one configure preset and one linked build preset, nothing outside the workspace.
    const std::string cmakeListsText = "cmake_minimum_required(VERSION 3.21)\nproject(L4FReadOnlyFixture LANGUAGES NONE)\n";
    const std::string presetsText = R"({"version":3,"configurePresets":[{"name":"l4f-audit","generator":"Ninja","binaryDir":"${sourceDir}/build/l4f"}],"buildPresets":[{"name":"l4f-audit-build","configurePreset":"l4f-audit"}]})" "\n";
    check(fixture.leaf.write("CMakeLists.txt", cmakeListsText), "F1: CMakeLists.txt was written");
    check(fixture.leaf.write("CMakePresets.json", presetsText), "F1: CMakePresets.json was written");
    const std::string sampleBefore = fixture.leaf.read("sample.txt");
    const std::string cmakeListsBefore = fixture.leaf.read("CMakeLists.txt");
    const std::string presetsBefore = fixture.leaf.read("CMakePresets.json");
    const auto namesBefore = fixture.leaf.names();
    check(namesBefore == std::vector<std::string>({"CMakeLists.txt", "CMakePresets.json", "sample.txt"}), "F1: the prepared workspace holds exactly the three files");
    // The project is prepared ONCE, before the Run, by the real readiness service of THIS runtime with the real command runner: the real
    // "cmake --list-presets", "cmake --preset l4f-audit" and "cmake --build --preset l4f-audit-build --target help" (Ninja inside), all under this
    // leaf's workspace. No record is written by hand and no toolchain/runner is replaced. The stand sees no HTTP here.
    SystemManifestVerificationCommandRunner setupRunner;
    const auto setup = runtime.projectReadinessService().ensureReady(project.value().id, fixture.leaf.workspace, setupRunner, std::stop_token {});
    check(setup.ready, "F1: the project is ready, got " + setup.failureCode + ": " + setup.failureMessage);
    if (!setup.ready) return 1;
    check(setup.selection.configurePreset == "l4f-audit" && setup.selection.buildPreset == "l4f-audit-build" && setup.binaryDirRelative == "build/l4f" && !setup.toolchainIdentity.empty() && !setup.targets.empty(),
        "F1: the checked pair, build directory, toolchain identity and confirmed targets");
    const auto readyBefore = runtime.projectReadinessService().current(project.value().id);
    check(readyBefore.success() && readyBefore.value().has_value(), "F1: the saved readiness record was read");
    if (!readyBefore.success() || !readyBefore.value().has_value()) return 1;
    const ProjectReadinessRecord readiness = *readyBefore.value();
    check(readiness.state == ProjectReadinessState::Ready && readiness.failureCode.empty() && readiness.configurePreset == "l4f-audit" && readiness.buildPreset == "l4f-audit-build" && readiness.binaryDir == "build/l4f"
              && !readiness.toolchainIdentity.empty() && !readiness.inputsFingerprint.empty() && !readiness.targets.empty() && readiness.lastSuccessAt.has_value() && readiness.toolchainIdentity == setup.toolchainIdentity && readiness.targets == setup.targets,
        "F1: the saved record is Ready for the pair with the checked evidence");
    const auto assessed = runtime.projectReadinessService().assess(project.value().id, fixture.leaf.workspace);
    check(assessed.success() && assessed.value().fresh && assessed.value().reason.empty() && assessed.value().record.has_value() && assessed.value().record->inputsFingerprint == readiness.inputsFingerprint,
        "F1: the same service assesses the saved record as fresh");
    const WorkspaceLayout afterSetup = inspectWorkspaceLayout(fixture.leaf.workspace);
    check(afterSetup.ok && afterSetup.sources == std::vector<std::string>({"CMakeLists.txt", "CMakePresets.json", "sample.txt"}) && afterSetup.generatedContained && afterSetup.generatedEntries > 0,
        "F1: the preparation added only generated entries under build/l4f; the sources are exactly the three prepared files");
    check(stand.server.accepts() == 0 && stand.server.requests() == 0, "F1: the stand saw no HTTP during the preparation");

    // L4-h A2: without the user's permission the very same startRun is refused at plan resolution - no Run, no HTTP, no tool session, no proposal.
    {
        const auto runsBefore = runtime.orchestrationService().listRuns(project.value().id);
        const auto refused = runtime.orchestrationService().startRun(fullRunRequest(project.value().id, fullRunAssignment(catalog)));
        check(!refused.success() && refused.error()->code == "agent_admission.not_admitted",
            "F1: startRun without the permission is refused with agent_admission.not_admitted, got " + (refused.success() ? std::string("a Run id") : refused.error()->code));
        const auto runsAfter = runtime.orchestrationService().listRuns(project.value().id);
        check(runsBefore.success() && runsAfter.success() && runsBefore.value().size() == runsAfter.value().size(), "F1: the refused start created no Run");
        check(stand.server.accepts() == 0 && stand.server.requests() == 0, "F1: the refused start made no HTTP at all");
        const auto early = runtime.changeProposalService().listForProject(project.value().id);
        check(early.success() && early.value().empty(), "F1: the refused start stored no proposal");
    }
    if (!grantAgentAdmission(runtime, catalog, "F1")) return 1;

    const StageModelAssignment assignment = fullRunAssignment(catalog);
    const auto started = runtime.orchestrationService().startRun(fullRunRequest(project.value().id, assignment));
    check(started.success(), "F1: startRun accepted the request, got " + (started.success() ? std::string() : started.error()->code + ": " + started.error()->message));
    if (!started.success()) return 1;
    const RunId runId = started.value();

    const auto terminal = awaitTerminalRun(runtime, runId, std::chrono::seconds {15});
    if (!terminal.has_value()) return 1;
    check(terminal->status == RunStatus::Completed, "F1: the Run completed, got status " + std::to_string(static_cast<int>(terminal->status)) + " '" + terminal->errorMessage + "'");

    // snapshots that need the runtime's services, taken before its teardown
    const auto artifacts = runtime.artifactService().listArtifacts(runId);
    check(artifacts.success(), "F1: the artifacts were listed");
    std::string identityText;
    std::string verificationText;
    std::string baselineText;
    std::string reportText;
    if (artifacts.success()) {
        identityText = artifactText(runtime, artifacts.value(), "manifest-verification-identity.v1.json");
        verificationText = artifactText(runtime, artifacts.value(), "manifest-verification.md");
        baselineText = artifactText(runtime, artifacts.value(), "workspace-baseline.v1.json");
        reportText = artifactText(runtime, artifacts.value(), "manifest-run-report.md");
    }
    const auto proposals = runtime.changeProposalService().listForProject(project.value().id);
    check(proposals.success() && proposals.value().empty(), "F1: no proposal exists");

    // L4-h A2, the Retry path: a Retry reuses the frozen snapshot (RunManager::enqueueWithPlan) and never passes plan resolution again, so the
    // permission is checked when the Run's routing is resolved. The runtime and the stand are STILL ALIVE here (before the barrier below): the
    // permission is revoked by the explicit service command and the original Run is retried through the public OrchestrationService.
    {
        const auto revoked = runtime.providerCatalogService().setModelAgentToolAdmission(catalog.modelId, false);
        check(revoked.success(), "F1 retry: the permission was revoked through the service, got " + (revoked.success() ? std::string() : revoked.error()->code));
        const auto retried = runtime.orchestrationService().retryRun(runId);
        check(retried.success(), "F1 retry: retryRun accepted the request, got " + (retried.success() ? std::string() : retried.error()->code + ": " + retried.error()->message));
        if (retried.success()) {
            const RunId retryId = retried.value();
            const auto retryTerminal = awaitTerminalRun(runtime, retryId, std::chrono::seconds {15});
            if (retryTerminal.has_value()) {
                check(retryTerminal->status == RunStatus::Failed && has(retryTerminal->errorMessage, "agent_admission.not_admitted"),
                    "F1 retry: the retried Run failed with the admission reason, got status " + std::to_string(static_cast<int>(retryTerminal->status)) + " '" + retryTerminal->errorMessage + "'");
                check(retryTerminal->providerBudgetUsage.inputTokens == 0 && retryTerminal->providerBudgetUsage.outputTokens == 0, "F1 retry: no provider tokens were spent");
            }
            const auto retryStages = runtime.orchestrationService().listStages(retryId);
            check(retryStages.success(), "F1 retry: the stages were read");
            if (retryStages.success()) {
                for (const auto& stage : retryStages.value()) {
                    check(stage.status != StageStatus::Completed && stage.status != StageStatus::Running, "F1 retry: no stage of the refused retry ever ran");
                }
            }
            const auto retrySessions = runtime.agentToolSessionRepository().listForRun(retryId);
            check(retrySessions.success() && retrySessions.value().empty(), "F1 retry: no agent tool session was begun");
            const auto retryExecutions = runtime.modelExecutionService().listExecutions(ModelExecutionSource::Run, retryId);
            check(retryExecutions.success() && retryExecutions.value().empty(), "F1 retry: no ModelExecution was written");
        }
        check(stand.server.accepts() == 4 && stand.server.requests() == 4, "F1 retry: the stand still counts exactly the four POSTs of the original Run");
    }

    // the barrier: the runtime (its Run manager and workers) is joined while the stand is still alive; only then the durable state is final
    fixture.runtime.reset();
    stand.server.finish();

    check(stand.server.accepts() == 4 && stand.server.requests() == 4 && stand.server.repliesSent() == 4, "F1: exactly four POSTs, all answered");
    const auto seen = stand.server.captured();
    check(seen.size() == 4, "F1: four captured requests");
    if (seen.size() == 4) {
        for (const auto& request : seen) {
            check(request.requestLine == "POST /v1/chat/completions HTTP/1.1", "F1: the request line, got " + request.requestLine);
            check(!has(request.body, R"("strict")"), "F1: no provider-side strict marker on the wire");
        }
        const auto planFirst = messagesJson(seen[0].body);
        const auto planSecond = messagesJson(seen[1].body);
        const auto workFirst = messagesJson(seen[2].body);
        const auto workSecond = messagesJson(seen[3].body);
        const auto toolNames = [](const std::string& body) {
            std::vector<std::string> names;
            const auto root = nlohmann::json::parse(body, nullptr, false);
            if (!root.is_discarded() && root.contains("tools") && root["tools"].is_array()) {
                for (const auto& entry : root["tools"]) names.push_back(entry["function"]["name"].get<std::string>());
            }
            return names;
        };
        const auto contains = [](const std::vector<std::string>& names, const std::string& name) { return std::find(names.begin(), names.end(), name) != names.end(); };
        const auto planTools = toolNames(seen[0].body);
        const auto workTools = toolNames(seen[2].body);
        check(contains(planTools, "workspace_read_file") && contains(planTools, "submit_execution_manifest_draft"), "F1: POST 1 advertises the read tools and the draft terminal");
        check(contains(workTools, "workspace_read_file") && contains(workTools, "submit_task_verification") && !contains(workTools, "submit_execution_manifest_draft"), "F1: POST 3 advertises the worker's read tools and verification terminal, not the Planner's");
        check(planFirst.size() == 2 && planFirst[0]["role"] == "system" && planFirst[1]["role"] == "user", "F1: POST 1 is the system and user message only");
        // each session's second request: the exact assistant call and the REAL tool result
        for (const auto& [messages, callId, label] : {std::make_tuple(planSecond, kF1PlanReadId, std::string("planner")), std::make_tuple(workSecond, kF1WorkReadId, std::string("worker"))}) {
            const bool shape = messages.size() == 4 && messages[2]["role"] == "assistant" && messages[2]["tool_calls"].size() == 1 && messages[2]["tool_calls"][0]["id"] == callId
                && messages[2]["tool_calls"][0]["function"]["name"] == "workspace_read_file" && messages[2]["tool_calls"][0]["function"]["arguments"] == R"({"path":"sample.txt"})"
                && messages[3]["role"] == "tool" && messages[3]["tool_call_id"] == callId && messages[3]["content"].is_string() && has(messages[3]["content"].get<std::string>(), kLiteral);
            check(shape, "F1: the " + label + "'s second request carries its exact assistant call and the real read result");
        }
        // the worker starts its own history
        check(workFirst.size() == 2 && workFirst[0]["role"] == "system" && workFirst[1]["role"] == "user", "F1: the worker begins with its own system and user message");
        check(!has(seen[2].body, kF1PlanReadId) && !has(seen[2].body, kF1PlanTerminalId) && !has(seen[3].body, kF1PlanReadId), "F1: the worker's requests do not inherit the Planner's transcript");
        check(!has(seen[0].body, kLiteral) && !has(seen[2].body, kLiteral), "F1: no literal before the sessions' own real reads");
    }

    const DurableView view = readDurable(fixture.databasePath(), runId);
    check(view.ok, "F1: the durable view was read");
    check(view.run.has_value(), "F1: the durable Run row exists");
    if (view.ok && view.run.has_value()) {
        check(view.run->status == RunStatus::Completed && view.run->workflowId == kExecutionManifestWorkflowId && view.run->planningCompletionPolicy == PlanningCompletionPolicy::AllowEvidenceBackedNoChanges,
            "F1: the durable Run is Completed under the requested policy");
        check(view.run->usage.inputTokens == 620 && view.run->usage.outputTokens == 77, "F1: the Run's aggregate usage is 620/77, got " + std::to_string(view.run->usage.inputTokens) + "/" + std::to_string(view.run->usage.outputTokens));
        const auto& budget = view.run->providerBudgetUsage;
        check(budget.turnsStarted == 4 && budget.turnsCompleted == 4 && budget.inputTokens == 620 && budget.outputTokens == 77 && budget.usageAuthoritative && budget.stopCode.empty(),
            "F1: the durable guard usage: four started/completed turns, 620/77, authoritative, no stop code");
        check(view.stages.size() == 2 && view.stages[0].status == StageStatus::Completed && view.stages[1].status == StageStatus::Completed, "F1: the planning and execution stages are Completed");
    }
    // the precondition itself: the REAL recorded discovery of this Run saw an existing profile (the gate passed on it, not on a skipped snapshot)
    check(view.environment.has_value(), "F1: the Run has a recorded verification environment snapshot");
    if (view.environment.has_value()) {
        const auto& environment = *view.environment;
        check(environment.runId == runId && environment.projectId == project.value().id && !environment.baselineFingerprint.empty(), "F1: the snapshot belongs to this Run and project and carries a baseline fingerprint");
        check(has(baselineText, environment.baselineFingerprint) && has(baselineText, "CMakePresets.json") && has(baselineText, "CMakeLists.txt") && has(baselineText, "sample.txt"),
            "F1: the snapshot is bound to the persisted baseline that lists the three prepared files");
        check(environment.state == VerificationEnvironmentState::ExistingProfile, "F1: the discovery state is ExistingProfile, got " + std::string(toString(environment.state)) + " '" + environment.diagnostic + "'");
        check(environment.profiles.size() == 1 && environment.profiles[0].configurePresetName == "l4f-audit" && environment.profiles[0].buildPresetsConfirmed && environment.profiles[0].buildPresets.size() == 1,
            "F1: exactly one profile with the configure preset l4f-audit and one confirmed build preset");
        if (environment.profiles.size() == 1 && environment.profiles[0].buildPresets.size() == 1) {
            const auto& build = environment.profiles[0].buildPresets[0];
            check(build.name == "l4f-audit-build" && build.declaredConfigurePreset == "l4f-audit" && build.allowedTargetsConfirmed && !build.allowedTargets.empty(),
                "F1: the build preset l4f-audit-build is linked to l4f-audit with a confirmed non-empty target catalog");
        }
        // With a selected pair discovery records ONE informational note (the restriction to that pair), not an error: no other diagnostic is acceptable.
        check(environment.diagnostic == "Restricted to the project's selected presets \"l4f-audit\" / \"l4f-audit-build\"", "F1: discovery recorded only the selected-pair note, got '" + environment.diagnostic + "'");
        check(!has(baselineText, "build/l4f") && !has(baselineText, "CMakeCache"), "F1: the source baseline holds no generated build entry");
    }
    check(view.readiness.has_value(), "F1: the readiness record is durable after the Run");
    if (view.readiness.has_value()) {
        const auto& after = *view.readiness;
        check(after.state == ProjectReadinessState::Ready && after.configurePreset == readiness.configurePreset && after.buildPreset == readiness.buildPreset && after.binaryDir == readiness.binaryDir
                  && after.inputsFingerprint == readiness.inputsFingerprint && after.toolchainIdentity == readiness.toolchainIdentity && after.targets == readiness.targets && after.checkedAt == readiness.checkedAt
                  && after.lastSuccessAt == readiness.lastSuccessAt,
            "F1: the Run reused the very same Ready evidence (same fingerprint, toolchain, targets and checkedAt) and made no new proof");
    }
    check(view.manifest.has_value() && view.manifest->tasks.size() == 1 && view.manifest->tasks[0].id == "t1" && view.manifest->tasks[0].requestedCapability == WorkspaceCapability::Inspect, "F1: a frozen Manifest with the Inspect task t1");
    if (view.manifest.has_value() && view.manifest->routing.has_value()) {
        check(view.manifest->routing->fingerprint == ManifestRouting::fromAssignments({assignment}).fingerprint && view.manifest->routing->members.size() == 1
                  && view.manifest->routing->members[0].providerId == catalog.providerId && view.manifest->routing->members[0].modelId == catalog.modelId,
            "F1: the frozen routing is the Run's own assignment");
    } else {
        check(false, "F1: the Manifest carries its routing record");
    }
    check(view.tasks.size() == 1 && view.tasks[0].taskId == "t1" && view.tasks[0].state.status == ManifestTaskStatus::Completed && view.tasks[0].state.attempts == 1
              && !view.tasks[0].state.changeSetId.has_value() && view.tasks[0].state.inspectedRelativePaths == std::vector<std::string>({"sample.txt"}),
        "F1: task t1 was executed (Completed, one attempt, read sample.txt, no proposal)");
    check(view.noChanges.empty(), "F1: the task is not a no-changes resolution");
    check(view.executions.size() == 2, "F1: two ModelExecution rows (Planner and worker), got " + std::to_string(view.executions.size()));
    std::uint64_t inputSum = 0;
    std::uint64_t outputSum = 0;
    for (const auto& execution : view.executions) {
        inputSum += execution.inputTokens;
        outputSum += execution.outputTokens;
        check(execution.status == ModelExecutionStatus::Completed && execution.providerId == catalog.providerId && execution.modelId == catalog.modelId, "F1: a completed ModelExecution of the local model");
        check(!execution.costPriceKnown, "F1: zero rates with positive tokens are NOT a known price");
    }
    check(inputSum == 620 && outputSum == 77, "F1: the executions sum to 620/77 once, got " + std::to_string(inputSum) + "/" + std::to_string(outputSum));
    check(view.sessions.size() == 2 && view.turns.size() == 2 && view.audits.size() == 2, "F1: two audited tool sessions");
    std::vector<std::string> auditedIds;
    if (view.sessions.size() == 2 && view.turns.size() == 2 && view.audits.size() == 2) {
        for (std::size_t index = 0; index < 2; ++index) {
            check(view.turns[index].size() == 2, "F1: two audited turns in session " + std::to_string(index));
            check(view.audits[index].size() == 1 && view.audits[index][0].toolName == "workspace_read_file" && view.audits[index][0].state == AgentToolCallState::Completed,
                "F1: exactly one completed audited read in session " + std::to_string(index));
            if (view.audits[index].size() == 1) auditedIds.push_back(view.audits[index][0].providerCallId);
        }
        std::sort(auditedIds.begin(), auditedIds.end());
        std::vector<std::string> expectedIds = {kF1PlanReadId, kF1WorkReadId};
        std::sort(expectedIds.begin(), expectedIds.end());
        check(auditedIds == expectedIds, "F1: the two audited reads carry the two provider call ids");
    }

    // the Backend-authored combined verification (typed identity, not a scripted status)
    const auto identity = parseManifestProposalSetVerificationJson(identityText);
    check(identity.success(), "F1: the verification identity artifact parses, got " + (identity.success() ? std::string() : identity.error()->code));
    if (identity.success()) {
        const auto& v = identity.value();
        check(!v.baselineFingerprint.empty() && has(baselineText, v.baselineFingerprint) && has(baselineText, "sample.txt"), "F1: the identity is bound to the persisted baseline snapshot");
        check(v.orderedProposalIds.empty(), "F1: no proposal is part of the combined candidate");
        check(v.acceptanceStatus == ExecutionVerificationStatus::Passed && requiredAcceptancePassed(v), "F1: required acceptance passed");
        check(v.criteria.size() == 1 && v.criteria[0].requirementId == "R1" && v.criteria[0].required && v.criteria[0].status == ExecutionVerificationStatus::Passed, "F1: criterion R1 (required) Passed");
        bool noFailedCheck = true;
        bool anyInspect = false;
        for (const auto& check_ : v.checks) {
            if (check_.status == ExecutionVerificationStatus::Failed || check_.status == ExecutionVerificationStatus::NotRun) noFailedCheck = false;
            if (check_.kind == ExecutionVerificationKind::InspectPaths) anyInspect = true;
        }
        check(noFailedCheck && anyInspect, "F1: an inspect_paths check ran and none failed or is pending");
        check(v.proposalSafetyStatus != ExecutionVerificationStatus::Failed && v.buildLintTestStatus != ExecutionVerificationStatus::Failed, "F1: no failed safety/build status");
    }
    check(!verificationText.empty() && !reportText.empty(), "F1: the verification report and the run report exist");
    const WorkspaceLayout afterRun = inspectWorkspaceLayout(fixture.leaf.workspace);
    check(fixture.leaf.read("sample.txt") == sampleBefore && fixture.leaf.read("CMakeLists.txt") == cmakeListsBefore && fixture.leaf.read("CMakePresets.json") == presetsBefore
              && afterRun.ok && afterRun.sources == namesBefore && afterRun.generatedContained && !fs::exists(fixture.leaf.workspace / "result.txt"),
        "F1: the three source files are byte-for-byte unchanged, no source file appeared and everything generated stays inside build/l4f");
    return 0;
}

// ---- D3-1/D3-2: the request-size lines of the Planner AND the worker reach their saved reports, after the attempt, and change nothing else -----------
// The F1 chain (Planner -> worker -> combined verification through startRun) with ONE difference: the model declares a small context window
// (9000 tokens) next to its 8192-token output, so the REAL POSTs are Near/Exceeds by the heuristic. Every expectation is derived from the
// bytes the stand really received (the body length, max_tokens) - nothing is read from the code under test. The worker's lines land in
// manifest-run-report.md (D3-1); the Planner's two POSTs are one fresh session and its lines land in manifest-planning-diagnostics.md - written
// although the planning was clean - and in the planner ModelExecution (D3-2).
int d32PlannerAndWorkerRequestSizeLinesReachTheSavedReports()
{
    StandGuard stand({
        {httpReply(toolTurn(kF1PlanReadId, "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn(kF1PlanTerminalId, "submit_execution_manifest_draft", kPlannerDraft, 260, 31)), false},
        {httpReply(toolTurn(kF1WorkReadId, "workspace_read_file", R"({"path":"sample.txt"})", 100, 12)), false},
        {httpReply(toolTurn(kF1WorkTerminalId, "submit_task_verification", kVerification, 140, 16)), false},
    });
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, true);
    if (!fixture.runtime) return 1;
    auto& runtime = *fixture.runtime;
    constexpr std::uint64_t kD3Window = 9000;
    constexpr std::uint64_t kD3Output = 8192;
    const Catalog catalog = createCatalog(runtime, "local", stand.server.base("/v1"), kD3Window, kD3Output);
    if (!catalog.ok) return 1;
    const auto project = runtime.projectService().createProject({"D3-1 project", "request size fixture", fixture.leaf.workspace});
    check(project.success(), "D3: the project was created, got " + (project.success() ? std::string() : project.error()->code));
    if (!project.success()) return 1;
    const auto scratch = runtime.verificationScratchService().set(fixture.leaf.root / "vs");
    check(scratch.success(), "D3: the scratch folder was configured, got " + (scratch.success() ? std::string() : scratch.error()->code));
    if (!scratch.success()) return 1;

    // the same minimal REAL CMake profile as F1, prepared ONCE before the Run by the real readiness service (real cmake and Ninja, this leaf only)
    const std::string cmakeListsText = "cmake_minimum_required(VERSION 3.21)\nproject(L4FReadOnlyFixture LANGUAGES NONE)\n";
    const std::string presetsText = R"({"version":3,"configurePresets":[{"name":"l4f-audit","generator":"Ninja","binaryDir":"${sourceDir}/build/l4f"}],"buildPresets":[{"name":"l4f-audit-build","configurePreset":"l4f-audit"}]})" "\n";
    check(fixture.leaf.write("CMakeLists.txt", cmakeListsText) && fixture.leaf.write("CMakePresets.json", presetsText), "D3: the CMake fixture files were written");
    const std::string sampleBefore = fixture.leaf.read("sample.txt");
    const std::string cmakeListsBefore = fixture.leaf.read("CMakeLists.txt");
    const std::string presetsBefore = fixture.leaf.read("CMakePresets.json");
    const auto namesBefore = fixture.leaf.names();
    SystemManifestVerificationCommandRunner setupRunner;
    const auto setup = runtime.projectReadinessService().ensureReady(project.value().id, fixture.leaf.workspace, setupRunner, std::stop_token {});
    check(setup.ready, "D3: the project is ready, got " + setup.failureCode + ": " + setup.failureMessage);
    if (!setup.ready) return 1;
    check(stand.server.accepts() == 0 && stand.server.requests() == 0, "D3: the stand saw no HTTP during the preparation");
    if (!grantAgentAdmission(runtime, catalog, "D3")) return 1;

    const StageModelAssignment assignment = fullRunAssignment(catalog);
    const auto started = runtime.orchestrationService().startRun(fullRunRequest(project.value().id, assignment));
    check(started.success(), "D3: startRun accepted the request, got " + (started.success() ? std::string() : started.error()->code + ": " + started.error()->message));
    if (!started.success()) return 1;
    const RunId runId = started.value();
    const auto terminal = awaitTerminalRun(runtime, runId, std::chrono::seconds {15});
    if (!terminal.has_value()) return 1;
    check(terminal->status == RunStatus::Completed, "D3: the Run completed (the advisory blocks nothing), got status " + std::to_string(static_cast<int>(terminal->status)) + " '" + terminal->errorMessage + "'");
    check(terminal->usage.inputTokens == 620 && terminal->usage.outputTokens == 77, "D3: the Run's usage is the same 620/77 as without the advisory, got " + std::to_string(terminal->usage.inputTokens) + "/" + std::to_string(terminal->usage.outputTokens));

    const auto artifacts = runtime.artifactService().listArtifacts(runId);
    check(artifacts.success(), "D3: the artifacts were listed");
    std::string reportText;
    std::string plannerReportText;
    if (artifacts.success()) {
        reportText = artifactText(runtime, artifacts.value(), "manifest-run-report.md");
        plannerReportText = artifactText(runtime, artifacts.value(), "manifest-planning-diagnostics.md");
    }
    const auto proposals = runtime.changeProposalService().listForProject(project.value().id);
    check(proposals.success() && proposals.value().empty(), "D3: no proposal exists");

    // the barrier: the runtime is joined while the stand is alive
    fixture.runtime.reset();
    stand.server.finish();
    check(stand.server.accepts() == 4 && stand.server.requests() == 4 && stand.server.repliesSent() == 4, "D3: exactly four POSTs, all answered (the advisory sends nothing)");
    const auto seen = stand.server.captured();
    check(seen.size() == 4, "D3: four captured requests");
    if (seen.size() != 4) return 1;

    // what the heuristic must say for the two REAL worker POSTs, from the bytes the stand received
    ai::application::AgentRequestSizeAdvisor replay;
    std::vector<std::string> expected;
    for (std::size_t index = 2; index < 4; ++index) {
        const auto body = nlohmann::json::parse(seen[index].body, nullptr, false);
        const bool hasOutput = !body.is_discarded() && body.contains("max_tokens") && body["max_tokens"].is_number_unsigned();
        check(hasOutput, "D3: worker POST " + std::to_string(index - 1) + " carries its max_tokens");
        if (!hasOutput) return 1;
        check(body["max_tokens"].get<std::uint64_t>() == kD3Output, "D3: the worker reserves the model's 8192 output tokens, got " + std::to_string(body["max_tokens"].get<std::uint64_t>()));
        const providers::RequestSizeFacts fact {true, static_cast<std::uint64_t>(seen[index].body.size()), index - 2};
        if (const auto line = replay.observe(fact, body["max_tokens"].get<std::uint64_t>(), kD3Window)) expected.push_back(*line);
    }
    check(!expected.empty() && expected.size() <= 2, "D3: by construction the worker's POSTs are at least Near, got " + std::to_string(expected.size()) + " expected lines");
    check(!expected.empty() && has(expected.front(), "input ~" + std::to_string(ai::application::estimateChatTokensForBytes(seen[2].body.size())) + " tokens + reserved output 8192"),
        "D3: the first expected line is built from the length of the worker's real first POST");

    check(has(reportText, "## Diagnostic warnings"), "D3: the saved run report has its Diagnostic warnings section");
    for (const auto& line : expected) check(has(reportText, "- t1: attempt 1: " + line), "D3: the report carries the worker's line: " + line);
    std::size_t lineCount = 0;
    for (std::size_t at = reportText.find("Estimated request size"); at != std::string::npos; at = reportText.find("Estimated request size", at + 1)) ++lineCount;
    check(lineCount == expected.size(), "D3: the run report holds exactly the worker's lines (the Planner's are in its own report), got " + std::to_string(lineCount));
    check(has(reportText, "not measured") && has(reportText, "Not blocked") && has(reportText, "the server window may differ"), "D3: the line says approximate, configured-not-measured and not blocked");

    // ---- D3-2: the Planner. Requests 0 and 1 are the Planner's ONE fresh session (the Run's first provider session); 2 and 3 stay the worker's.
    // Its lines are derived the same way from what the stand really received, behind the Planner's own prefix.
    ai::application::AgentRequestSizeAdvisor plannerReplay;
    std::vector<std::string> plannerExpected;
    for (std::size_t index = 0; index < 2; ++index) {
        const auto body = nlohmann::json::parse(seen[index].body, nullptr, false);
        const bool hasOutput = !body.is_discarded() && body.contains("max_tokens") && body["max_tokens"].is_number_unsigned();
        check(hasOutput, "D3-2: Planner POST " + std::to_string(index + 1) + " carries its max_tokens");
        if (!hasOutput) return 1;
        check(body["max_tokens"].get<std::uint64_t>() == kD3Output, "D3-2: the Planner reserves its actual 8192 output tokens, got " + std::to_string(body["max_tokens"].get<std::uint64_t>()));
        const providers::RequestSizeFacts fact {true, static_cast<std::uint64_t>(seen[index].body.size()), index};
        if (const auto line = plannerReplay.observe(fact, body["max_tokens"].get<std::uint64_t>(), kD3Window)) plannerExpected.push_back("planner attempt 1: " + *line);
    }
    check(!plannerExpected.empty() && plannerExpected.size() <= 2, "D3-2: by construction the Planner's POSTs are at least Near, got " + std::to_string(plannerExpected.size()) + " expected lines");
    check(!plannerExpected.empty() && has(plannerExpected.front(), "planner attempt 1: Estimated request size") && has(plannerExpected.front(), "input ~" + std::to_string(ai::application::estimateChatTokensForBytes(seen[0].body.size())) + " tokens + reserved output 8192"),
        "D3-2: the first Planner line is built from the length of the Planner's real first POST");
    check(ai::application::estimateChatTokensForBytes(seen[0].body.size()) != ai::application::estimateChatTokensForBytes(seen[2].body.size()), "D3-2: the Planner's and the worker's first POSTs differ, so the two sets of lines can be told apart");

    check(has(plannerReportText, "# Manifest planner diagnostics") && has(plannerReportText, "Result: manifest_ready") && has(plannerReportText, "## Diagnostic warnings"),
        "D3-2: a CLEAN Planner success saved manifest-planning-diagnostics.md with its Diagnostic warnings section");
    for (const auto& line : plannerExpected) check(has(plannerReportText, "- " + line), "D3-2: the Planner's report carries: " + line);
    std::size_t plannerLineCount = 0;
    for (std::size_t at = plannerReportText.find("Estimated request size"); at != std::string::npos; at = plannerReportText.find("Estimated request size", at + 1)) ++plannerLineCount;
    check(plannerLineCount == plannerExpected.size(), "D3-2: the Planner's report holds exactly the Planner's lines, got " + std::to_string(plannerLineCount));
    check(has(plannerReportText, "not measured") && has(plannerReportText, "Not blocked"), "D3-2: the Planner's line says approximate and not blocked");
    check(!has(reportText, "planner attempt"), "D3-2: the worker's run report carries no Planner line");
    for (const auto& line : expected) check(!has(plannerReportText, line) && !has(plannerReportText, "- t1: attempt"), "D3-2: the Planner's report carries no worker line");
    check(has(plannerReportText, "Error code: \n") && has(plannerReportText, "Repair attempts: 0"), "D3-2: the advisory is no error and no repair");

    check(fixture.leaf.read("sample.txt") == sampleBefore && fixture.leaf.read("CMakeLists.txt") == cmakeListsBefore && fixture.leaf.read("CMakePresets.json") == presetsBefore
              && !fs::exists(fixture.leaf.workspace / "result.txt"),
        "D3: the source files are byte-for-byte unchanged and nothing was proposed or written");
    check(namesBefore == std::vector<std::string>({"CMakeLists.txt", "CMakePresets.json", "sample.txt"}), "D3: the prepared workspace held exactly the three files");

    // the Planner's and the worker's ModelExecution rows from the Run's own SQLite (after the runtime was joined): the Planner's outputContent
    // carries its lines, the worker's none, and the numbers are the stand's scripted 120+260 / 18+31 and 100+140 / 12+16
    const DurableView durable = readDurable(fixture.databasePath(), runId);
    check(durable.ok, "D3-2: the durable view was read");
    if (durable.ok) {
        const ModelExecution* plannerRow = nullptr;
        const ModelExecution* otherRow = nullptr;
        std::size_t plannerRows = 0;
        std::size_t otherRows = 0;
        for (const auto& execution : durable.executions) {
            if (execution.role == "planner") { plannerRow = &execution; ++plannerRows; }
            else { otherRow = &execution; ++otherRows; }
        }
        check(plannerRows == 1 && otherRows == 1 && plannerRow != nullptr && otherRow != nullptr, "D3-2: one planner row and one worker row");
        if (plannerRow != nullptr && otherRow != nullptr) {
            check(plannerRow->status == ModelExecutionStatus::Completed && plannerRow->inputTokens == 380 && plannerRow->outputTokens == 49 && plannerRow->unrecordedUsageTurns == 0,
                "D3-2: the Planner's row is Completed with its own 380/49, unchanged by the advisory");
            check(otherRow->inputTokens == 240 && otherRow->outputTokens == 28, "D3-2: the worker's row keeps its own 240/28");
            check(has(plannerRow->outputContent, "## Diagnostic warnings"), "D3-2: the Planner's saved outputContent has the Diagnostic warnings section");
            for (const auto& line : plannerExpected) check(has(plannerRow->outputContent, "- " + line), "D3-2: the Planner's outputContent carries: " + line);
            check(!has(otherRow->outputContent, "planner attempt") && !has(otherRow->outputContent, "Estimated request size"), "D3-2: the worker's row carries no Planner line");
        }
    }
    return 0;
}

// ---- F2: the default (opt-in not set): the same chain fails closed at planning, before any HTTP ---------------------------------------------------
int f2DefaultFailsClosedAtPlanning()
{
    StandGuard stand({{httpReply(R"({"choices":[]})"), false}});
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, std::nullopt);
    if (!fixture.runtime) return 1;
    auto& runtime = *fixture.runtime;
    const Catalog catalog = createCatalog(runtime, "local", stand.server.base("/v1"), 32768, 8192);
    if (!catalog.ok) return 1;
    const auto project = runtime.projectService().createProject({"L4-f project", "default run fixture", fixture.leaf.workspace});
    check(project.success(), "F2: the project was created, got " + (project.success() ? std::string() : project.error()->code));
    if (!project.success()) return 1;
    const auto scratch = runtime.verificationScratchService().set(fixture.leaf.root / "vs");
    check(scratch.success(), "F2: the scratch folder was configured");
    if (!scratch.success()) return 1;
    const auto namesBefore = fixture.leaf.names();
    const auto started = runtime.orchestrationService().startRun(fullRunRequest(project.value().id, fullRunAssignment(catalog)));
    check(started.success(), "F2: startRun accepted the request, got " + (started.success() ? std::string() : started.error()->code + ": " + started.error()->message));
    if (!started.success()) return 1;
    const RunId runId = started.value();
    const auto terminal = awaitTerminalRun(runtime, runId, std::chrono::seconds {15});
    if (!terminal.has_value()) return 1;
    check(terminal->status == RunStatus::Failed && has(terminal->errorMessage, "agent_session.strict_schema_unsupported"),
        "F2: the Run failed with the typed refusal in its error, got status " + std::to_string(static_cast<int>(terminal->status)) + " '" + terminal->errorMessage + "'");
    const auto proposals = runtime.changeProposalService().listForProject(project.value().id);
    check(proposals.success() && proposals.value().empty(), "F2: no proposal exists");

    fixture.runtime.reset();
    stand.server.finish();
    check(stand.server.accepts() == 0 && stand.server.requests() == 0 && stand.server.repliesSent() == 0, "F2: the stand saw no connection and no POST at all");

    const DurableView view = readDurable(fixture.databasePath(), runId);
    check(view.ok, "F2: the durable view was read");
    check(view.run.has_value(), "F2: the durable Run row exists");
    if (view.ok && view.run.has_value()) {
        check(view.run->status == RunStatus::Failed && has(view.run->errorMessage, "agent_session.strict_schema_unsupported"), "F2: the durable Run is Failed with the typed refusal");
        check(view.stages.size() == 2 && view.stages[0].status == StageStatus::Failed && view.stages[1].status == StageStatus::Skipped, "F2: planning Failed, execution Skipped");
        check(view.run->providerBudgetUsage.inputTokens == 0 && view.run->providerBudgetUsage.outputTokens == 0, "F2: no provider tokens were spent");
    }
    check(!view.manifest.has_value() && view.tasks.empty() && view.noChanges.empty(), "F2: no frozen Manifest, no task, no no-changes record");
    for (const auto& execution : view.executions) {
        check(execution.status != ModelExecutionStatus::Completed && execution.inputTokens == 0 && execution.outputTokens == 0, "F2: the only ModelExecution (the Planner's) is not a completed paid one");
    }
    for (const auto& turns : view.turns) check(turns.empty(), "F2: no provider turn was audited");
    check(fixture.leaf.names() == namesBefore, "F2: the workspace is unchanged");
    return 0;
}

// ======================================================================================================================================
// L4-h B1: the accounting of a REFUSED answer and of an answer without usage, through the public startRun of a real BackendRuntime
// ======================================================================================================================================
// The first Planner answer is refused after ONE POST. (a) It is complete and reports its usage 37/11 but answers in prose although a tool call
// is required: the usage was paid for, so it is counted exactly once in the Run and in the Planner's ModelExecution, audited as a content-free
// "refused" turn, with no gap. (b) It carries NO usage: the request may have been paid for and nothing is known, so the Run and the
// ModelExecution record ONE unrecorded turn and only the (zero) known tokens - never a measured zero. The numbers are read back by an
// independent SQLite connection after the runtime is gone.
struct B1Expectation {
    const char* label;
    std::string answer;
    const char* errorCode;
    bool knownUsage;
};

int b1RefusedPlannerAnswer(const B1Expectation& expected)
{
    const std::string label = std::string("B1 ") + expected.label + ": ";
    StandGuard stand({{httpReply(expected.answer), false}});
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, true);
    if (!fixture.runtime) return 1;
    auto& runtime = *fixture.runtime;
    const Catalog catalog = createCatalog(runtime, "local", stand.server.base("/v1"), 32768, 8192);
    if (!catalog.ok) return 1;
    if (!grantAgentAdmission(runtime, catalog, label + "grant")) return 1;
    const auto project = runtime.projectService().createProject({"L4-h project", "refused answer fixture", fixture.leaf.workspace});
    check(project.success(), label + "the project was created, got " + (project.success() ? std::string() : project.error()->code));
    if (!project.success()) return 1;
    const auto scratch = runtime.verificationScratchService().set(fixture.leaf.root / "vs");
    check(scratch.success(), label + "the scratch folder was configured");
    if (!scratch.success()) return 1;
    const auto namesBefore = fixture.leaf.names();
    const auto started = runtime.orchestrationService().startRun(fullRunRequest(project.value().id, fullRunAssignment(catalog)));
    check(started.success(), label + "startRun accepted the request, got " + (started.success() ? std::string() : started.error()->code + ": " + started.error()->message));
    if (!started.success()) return 1;
    const RunId runId = started.value();
    const auto terminal = awaitTerminalRun(runtime, runId, std::chrono::seconds {15});
    if (!terminal.has_value()) return 1;
    check(terminal->status == RunStatus::Failed && has(terminal->errorMessage, expected.errorCode),
        label + "the Run failed with the typed refusal, got status " + std::to_string(static_cast<int>(terminal->status)) + " '" + terminal->errorMessage + "'");
    const auto proposals = runtime.changeProposalService().listForProject(project.value().id);
    check(proposals.success() && proposals.value().empty(), label + "no proposal exists");

    fixture.runtime.reset();
    stand.server.finish();
    check(stand.server.accepts() == 1 && stand.server.requests() == 1 && stand.server.repliesSent() == 1, label + "exactly ONE POST, answered (no retry, no repair)");

    const DurableView view = readDurable(fixture.databasePath(), runId);
    check(view.ok && view.run.has_value(), label + "the durable view and the Run row were read by an independent connection");
    if (view.ok && view.run.has_value()) {
        const auto& usage = view.run->providerBudgetUsage;
        check(view.run->status == RunStatus::Failed && has(view.run->errorMessage, expected.errorCode), label + "the durable Run is Failed with the typed refusal");
        check(view.stages.size() == 2 && view.stages[0].status == StageStatus::Failed && view.stages[1].status == StageStatus::Skipped, label + "planning Failed, execution Skipped");
        if (expected.knownUsage) {
            check(usage.inputTokens == 37 && usage.outputTokens == 11 && usage.turnsCompleted == 1 && usage.usageAuthoritative && usage.unrecordedUsageTurns == 0,
                label + "the Run holds the reported 37/11 once, one completed turn, authoritative, no gap");
        } else {
            check(usage.unrecordedUsageTurns == 1 && !usage.usageAuthoritative && usage.inputTokens == 0 && usage.outputTokens == 0 && usage.turnsCompleted == 0,
                label + "the Run records ONE unrecorded turn, is not authoritative and holds only zero known tokens");
        }
    }
    check(!view.manifest.has_value() && view.tasks.empty() && view.noChanges.empty(), label + "no Manifest, no task, no no-changes record");
    check(view.executions.size() == 1, label + "exactly the Planner's ModelExecution exists, got " + std::to_string(view.executions.size()));
    for (const auto& execution : view.executions) {
        check(execution.status == ModelExecutionStatus::Failed && execution.providerId == catalog.providerId && execution.modelId == catalog.modelId, label + "the Planner's ModelExecution is Failed");
        if (expected.knownUsage) {
            check(execution.inputTokens == 37 && execution.outputTokens == 11 && execution.unrecordedUsageTurns == 0, label + "the ModelExecution holds the reported 37/11 and no gap");
        } else {
            check(execution.inputTokens == 0 && execution.outputTokens == 0 && execution.unrecordedUsageTurns == 1, label + "the ModelExecution records ONE unrecorded turn and no invented tokens");
        }
    }
    if (expected.knownUsage) {
        check(view.turns.size() == 1 && view.turns[0].size() == 1 && view.turns[0][0].finishReason == "refused" && view.turns[0][0].callCount == 0
                  && view.turns[0][0].inputTokens == 37 && view.turns[0][0].outputTokens == 11,
            label + "one audited turn: 'refused', no calls, the known 37/11");
    } else {
        for (const auto& turns : view.turns) check(turns.empty(), label + "no audited turn: an unknown spend is not written as known zeros");
    }
    check(fixture.leaf.names() == namesBefore, label + "the workspace is unchanged");
    return 0;
}

int b1PlannerRefusedAnswerKeepsItsReportedUsage()
{
    return b1RefusedPlannerAnswer({"refused answer with usage",
        R"({"id":"x","choices":[{"index":0,"message":{"role":"assistant","content":"prose, although a tool call was required"},"finish_reason":"stop"}],)"
        R"("usage":{"prompt_tokens":37,"completion_tokens":11,"total_tokens":48}})",
        "agent_session.tool_policy_violation", true});
}

int b1PlannerAnswerWithoutUsageIsAnUnrecordedTurn()
{
    return b1RefusedPlannerAnswer({"answer without usage",
        R"({"id":"x","choices":[{"index":0,"message":{"role":"assistant","content":"prose, with no usage member"},"finish_reason":"stop"}]})",
        "provider.usage_unavailable", false});
}

// ======================================================================================================================================
// L4-g: a complete Propose Run through the public startRun, then the real approval and the real Apply inside this test's own leaf
// ======================================================================================================================================
const std::string kG1PlanReadId = "call_g1_plan_read";
const std::string kG1PlanTerminalId = "call_g1_plan_manifest";
const std::string kG1WorkReadId = "call_g1_work_read";
const std::string kG1WorkTerminalId = "call_g1_work_propose";

// A literal Propose draft against the UNCHANGED real draft schema: one task, requested capability propose, one write path that does not exist yet,
// one required inspect_paths criterion. (kPlannerDraft above stays the read-only one.)
const std::string kProposePlannerDraft = R"J({"schemaVersion":"execution-manifest-draft.v1","coordinationTasks":[],"workTasks":[{"id":"t1","objective":"Create result.txt from sample.txt and verify requirement R1","role":"implementer","dependencies":[],"writePaths":["result.txt"],"baselineRequiredReadPaths":["sample.txt"],"proposedDependencyReadPaths":[],"referencePaths":[],"excludedPaths":[],"deferredPaths":[],"acceptanceCriteria":["result.txt is created from sample.txt"],"acceptanceContract":{"schemaVersion":"execution-acceptance.v1","requirements":[{"id":"R1","description":"result.txt is created from sample.txt","requiredOutputs":["result.txt"],"verificationKind":"inspect_paths","verificationProfileId":null,"verificationBuildProfileId":null,"verificationTargetId":null,"verificationArguments":[],"required":true,"verificationBootstrapPending":false}]},"contextReferences":[],"requestedCapability":"propose"}],"requestedMaxParallelism":1,"requestedTokenBudget":null,"requestedCostMicros":null,"bootstrapDeclaration":null})J";

// The exact bound of the read-only wait for the Work Ledger row (the terminal Run is saved before the ledger is written). It is a bound of local
// bookkeeping, not of any provider call.
constexpr std::chrono::milliseconds kG1LedgerWaitLimit {5000};

// What G1 reads from the Run's own SQLite file through the typed infrastructure repositories (a fresh connection every time).
struct ProposalView {
    bool ok {false};
    std::vector<ProposedChangeSet> proposals;
    std::vector<ProposedFileChange> changes;                  // the changes of proposals[0]
    std::optional<ApprovalRecord> approval;                   // the approval of proposals[0]
    std::optional<ManifestWorkLedgerEntry> ledger;
    std::vector<ManifestWorkLedgerReviewTransition> transitions;
    std::optional<RunWorkspaceScope> scope;
};

ProposalView readProposalView(const fs::path& databasePath, const RunId& runId)
{
    ProposalView view;
    const auto database = ai::infrastructure::SqliteDatabase::open(databasePath);
    check(database.success(), "G: the proposal read connection opened");
    if (!database.success()) return view;
    const ai::infrastructure::SqliteChangeProposalRepository proposals(database.value());
    const ai::infrastructure::SqliteChangeApprovalRepository approvals(database.value());
    const ai::infrastructure::SqliteManifestWorkLedgerRepository ledger(database.value());
    const ai::infrastructure::SqliteRunWorkspaceScopeRepository scopes(database.value());
    const auto listed = proposals.listForRun(runId);
    const auto entry = ledger.findEntry(runId);
    const auto transitions = ledger.listTransitionsForRun(runId);
    const auto scope = scopes.findForRun(runId);
    check(listed.success() && entry.success() && transitions.success() && scope.success(), "G: the proposal, ledger and scope reads of the Run's SQLite succeeded");
    if (!(listed.success() && entry.success() && transitions.success() && scope.success())) return view;
    view.proposals = listed.value();
    view.ledger = entry.value();
    view.transitions = transitions.value();
    view.scope = scope.value();
    if (!view.proposals.empty()) {
        const auto changes = proposals.listChanges(view.proposals[0].changeSetId);
        const auto approval = approvals.findApproval(view.proposals[0].changeSetId);
        check(changes.success() && approval.success(), "G: the change and approval reads of the Run's SQLite succeeded");
        if (!(changes.success() && approval.success())) return view;
        view.changes = changes.value();
        view.approval = approval.value();
    }
    view.ok = true;
    return view;
}

// The read-only wait for the Work Ledger row of a Run, on the Run's own SQLite file. Every read error and the expiry are recorded failures;
// nothing is retried on the provider side.
std::optional<ManifestWorkLedgerEntry> awaitLedgerEntry(const fs::path& databasePath, const RunId& runId, std::chrono::milliseconds limit)
{
    const auto database = ai::infrastructure::SqliteDatabase::open(databasePath);
    check(database.success(), "G1: the ledger read connection opened");
    if (!database.success()) return std::nullopt;
    const ai::infrastructure::SqliteManifestWorkLedgerRepository ledger(database.value());
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (true) {
        const auto found = ledger.findEntry(runId);
        if (!found.success()) {
            check(false, "G1: reading the Work Ledger failed: " + found.error()->code);
            return std::nullopt;
        }
        if (found.value().has_value()) return found.value();
        if (std::chrono::steady_clock::now() >= deadline) {
            check(false, "G1: the Work Ledger row of the terminal Run did not appear within the bound");
            return std::nullopt;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds {20});
    }
}

// A canonical text of everything an entry carries, to prove that it is the same row before and after the review actions.
std::string ledgerSignature(const ManifestWorkLedgerEntry& entry)
{
    std::ostringstream text;
    text << entry.schemaVersion << '|' << entry.runId << '|' << entry.projectId << '|' << toString(entry.terminalStatus) << '|' << entry.terminalReason << '|' << entry.baselineFingerprint << '|'
         << entry.manifestSchemaVersion << '|' << toString(entry.disposition) << '|';
    for (const auto& task : entry.taskDispositions) text << task.taskId << ':' << task.status << ':' << task.changeSetId.value_or("-") << ';';
    text << '|';
    for (const auto& id : entry.proposalIds) text << id << ';';
    text << '|';
    for (const auto& lineage : entry.proposalLineage) text << lineage.changeSetId << ':' << lineage.state << ':' << lineage.supersedesChangeSetId.value_or("-") << ';';
    text << '|';
    for (const auto& path : entry.affectedRelativePaths) text << path << ';';
    text << '|' << (entry.verification.has_value() ? renderManifestProposalSetVerificationJson(*entry.verification) : std::string("no-verification")) << '|' << entry.verificationSummary << '|'
         << entry.remainingWorkNote << '|' << entry.workspaceScopeSchemaVersion << '|' << entry.workspaceScopeSummary << '|' << entry.createdAt.time_since_epoch().count();
    return text.str();
}

// ---- G1: opt-in true: Planner -> worker Propose -> combined verification -> refused Apply -> approval -> Apply, all through the product services ----
int g1ProposeApplyRun()
{
    StandGuard stand({
        {httpReply(toolTurn(kG1PlanReadId, "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn(kG1PlanTerminalId, "submit_execution_manifest_draft", kProposePlannerDraft, 260, 31)), false},
        {httpReply(toolTurn(kG1WorkReadId, "workspace_read_file", R"({"path":"sample.txt"})", 100, 12)), false},
        {httpReply(toolTurn(kG1WorkTerminalId, "propose_change_set", kProposeCreate, 140, 16)), false},
    });
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, true);
    if (!fixture.runtime) return 1;
    auto& runtime = *fixture.runtime;
    const Catalog catalog = createCatalog(runtime, "local", stand.server.base("/v1"), 32768, 8192);
    if (!catalog.ok) return 1;
    const auto project = runtime.projectService().createProject({"L4-g project", "propose and apply fixture", fixture.leaf.workspace});
    check(project.success(), "G1: the project was created, got " + (project.success() ? std::string() : project.error()->code));
    if (!project.success()) return 1;
    const fs::path scratchPath = fixture.leaf.root / "vs";
    const auto scratch = runtime.verificationScratchService().set(scratchPath);
    check(scratch.success(), "G1: the scratch folder was configured, got " + (scratch.success() ? std::string() : scratch.error()->code));
    if (!scratch.success()) return 1;
    const std::string scratchText = scratch.value().path.lexically_normal().generic_string();
    const std::string rootText = fixture.leaf.root.lexically_normal().generic_string();
    const std::string workspaceText = fixture.leaf.workspace.lexically_normal().generic_string();
    check(scratchText.rfind(rootText, 0) == 0 && scratchText.rfind(workspaceText, 0) != 0, "G1: the scratch folder is inside the leaf and outside the workspace");

    // The same real minimal CMake project and preset pair as F1 (literals of this scenario; nothing outside the workspace).
    const std::string cmakeListsText = "cmake_minimum_required(VERSION 3.21)\nproject(L4FReadOnlyFixture LANGUAGES NONE)\n";
    const std::string presetsText = R"({"version":3,"configurePresets":[{"name":"l4f-audit","generator":"Ninja","binaryDir":"${sourceDir}/build/l4f"}],"buildPresets":[{"name":"l4f-audit-build","configurePreset":"l4f-audit"}]})" "\n";
    check(fixture.leaf.write("CMakeLists.txt", cmakeListsText), "G1: CMakeLists.txt was written");
    check(fixture.leaf.write("CMakePresets.json", presetsText), "G1: CMakePresets.json was written");
    const std::string sampleBefore = fixture.leaf.read("sample.txt");
    const std::string cmakeListsBefore = fixture.leaf.read("CMakeLists.txt");
    const std::string presetsBefore = fixture.leaf.read("CMakePresets.json");
    const auto namesBefore = fixture.leaf.names();
    check(namesBefore == std::vector<std::string>({"CMakeLists.txt", "CMakePresets.json", "sample.txt"}), "G1: the prepared workspace holds exactly the three files");
    SystemManifestVerificationCommandRunner setupRunner;
    const auto setup = runtime.projectReadinessService().ensureReady(project.value().id, fixture.leaf.workspace, setupRunner, std::stop_token {});
    check(setup.ready, "G1: the project is ready, got " + setup.failureCode + ": " + setup.failureMessage);
    if (!setup.ready) return 1;
    const auto readyBefore = runtime.projectReadinessService().current(project.value().id);
    check(readyBefore.success() && readyBefore.value().has_value(), "G1: the saved readiness record was read");
    if (!readyBefore.success() || !readyBefore.value().has_value()) return 1;
    const ProjectReadinessRecord readiness = *readyBefore.value();
    check(readiness.state == ProjectReadinessState::Ready && readiness.failureCode.empty() && readiness.configurePreset == "l4f-audit" && readiness.buildPreset == "l4f-audit-build" && readiness.binaryDir == "build/l4f"
              && !readiness.toolchainIdentity.empty() && !readiness.inputsFingerprint.empty() && !readiness.targets.empty() && readiness.lastSuccessAt.has_value(),
        "G1: the saved record is Ready for the pair with the checked evidence");
    const auto assessed = runtime.projectReadinessService().assess(project.value().id, fixture.leaf.workspace);
    check(assessed.success() && assessed.value().fresh && assessed.value().reason.empty() && assessed.value().record.has_value() && assessed.value().record->inputsFingerprint == readiness.inputsFingerprint,
        "G1: the same service assesses the saved record as fresh");
    const WorkspaceLayout afterSetup = inspectWorkspaceLayout(fixture.leaf.workspace);
    check(afterSetup.ok && afterSetup.sources == namesBefore && afterSetup.generatedContained && afterSetup.generatedEntries > 0, "G1: the preparation added only generated entries under build/l4f");
    check(stand.server.accepts() == 0 && stand.server.requests() == 0, "G1: the stand saw no HTTP during the preparation");

    const StageModelAssignment assignment = fullRunAssignment(catalog);
    StartRunRequest request = fullRunRequest(project.value().id, assignment);
    request.title = "L4-g propose and apply";
    request.task = "Create result.txt from sample.txt and verify requirement R1";
    request.planningCompletionPolicy = PlanningCompletionPolicy::RequireManifest;   // the product default, stated: this graph has a real write scope
    if (!grantAgentAdmission(runtime, catalog, "G1")) return 1;
    const auto started = runtime.orchestrationService().startRun(request);
    check(started.success(), "G1: startRun accepted the request, got " + (started.success() ? std::string() : started.error()->code + ": " + started.error()->message));
    if (!started.success()) return 1;
    const RunId runId = started.value();

    const auto terminal = awaitTerminalRun(runtime, runId, std::chrono::seconds {15});
    if (!terminal.has_value()) return 1;
    check(terminal->status == RunStatus::Completed, "G1: the Run completed, got status " + std::string(toString(terminal->status)) + " '" + terminal->errorMessage + "'");
    if (terminal->status != RunStatus::Completed) return 1;

    // The terminal Run is saved before the Work Ledger row: wait (read only) for the row that the product itself writes.
    const auto ledgerEntry = awaitLedgerEntry(fixture.databasePath(), runId, kG1LedgerWaitLimit);
    if (!ledgerEntry.has_value()) return 1;
    const std::string ledgerBefore = ledgerSignature(*ledgerEntry);

    // ---- before the approval: the proposal, the verification, the ledger, the gate ----
    const ProposalView before = readProposalView(fixture.databasePath(), runId);
    check(before.ok, "G1: the proposal view before the approval was read");
    if (!before.ok) return 1;
    check(before.proposals.size() == 1, "G1: exactly one proposal for the Run, got " + std::to_string(before.proposals.size()));
    if (before.proposals.size() != 1) return 1;
    const ProposedChangeSet& proposal = before.proposals[0];
    const ChangeSetId proposalId = proposal.changeSetId;
    check(!proposalId.empty() && proposal.state == ChangeSetState::ReadyForReview && proposal.runId == runId && proposal.projectId == project.value().id && proposal.providerId == catalog.providerId
              && proposal.modelId == catalog.modelId && proposal.agentRole == "implementer" && !proposal.supersedesChangeSetId.has_value(),
        "G1: the proposal is ReadyForReview, owned by this Run/project/model, role implementer, not a repair");
    check(before.changes.size() == 1 && before.changes[0].operation == FileChangeOperation::Create && before.changes[0].relativePath == fs::path("result.txt") && !before.changes[0].sourcePath.has_value()
              && !before.changes[0].expectedOriginalHash.has_value(),
        "G1: the one change is a Create of result.txt");
    const ChangeId changeId = before.changes.empty() ? ChangeId {} : before.changes[0].changeId;
    const auto storedContent = runtime.changeProposalService().readProposedContent(proposalId, changeId);
    check(storedContent.success() && storedContent.value() == kCreatedContent, "G1: the product proposal store holds exactly the scripted content");
    check(!fs::exists(fixture.leaf.workspace / "result.txt"), "G1: result.txt does not exist before the Apply");
    check(!before.approval.has_value(), "G1: there is no ApprovalRecord before the approval");
    check(before.transitions.empty(), "G1: the ledger has no review transition before the approval");

    const auto artifacts = runtime.artifactService().listArtifacts(runId);
    check(artifacts.success(), "G1: the artifacts were listed");
    std::string identityText;
    std::string verificationText;
    std::string baselineBeforeText;
    std::string reportText;
    if (artifacts.success()) {
        identityText = artifactText(runtime, artifacts.value(), "manifest-verification-identity.v1.json");
        verificationText = artifactText(runtime, artifacts.value(), "manifest-verification.md");
        baselineBeforeText = artifactText(runtime, artifacts.value(), "workspace-baseline.v1.json");
        reportText = artifactText(runtime, artifacts.value(), "manifest-run-report.md");
    }
    check(!verificationText.empty() && !reportText.empty(), "G1: the verification report and the run report exist");

    const auto identity = parseManifestProposalSetVerificationJson(identityText);
    check(identity.success(), "G1: the verification identity artifact parses, got " + (identity.success() ? std::string() : identity.error()->code));
    if (identity.success()) {
        const auto& v = identity.value();
        const std::string expectedHash = computeManifestProposalContentHash(proposalId, {{FileChangeOperation::Create, fs::path("result.txt"), std::nullopt, sha256Hex(kCreatedContent)}});
        check(v.orderedProposalIds == std::vector<ChangeSetId>({proposalId}) && v.orderedProposalContentHashes == std::vector<std::string>({expectedHash}),
            "G1: the identity names exactly this proposal and its canonical content hash");
        check(!v.workspaceIdentity.empty() && !v.overlayFingerprint.empty() && v.baselineFingerprint == ledgerEntry->baselineFingerprint && has(baselineBeforeText, v.baselineFingerprint),
            "G1: the identity is bound to the project, the overlay and the persisted baseline");
        check(v.acceptanceStatus == ExecutionVerificationStatus::Passed && requiredAcceptancePassed(v), "G1: required acceptance passed");
        check(v.criteria.size() == 1 && v.criteria[0].requirementId == "R1" && v.criteria[0].required && v.criteria[0].status == ExecutionVerificationStatus::Passed, "G1: criterion R1 (required) Passed");
        bool noFailedCheck = true;
        bool inspectPassed = false;
        for (const auto& check_ : v.checks) {
            if (check_.status == ExecutionVerificationStatus::Failed || check_.status == ExecutionVerificationStatus::NotRun) noFailedCheck = false;
            if (check_.kind == ExecutionVerificationKind::InspectPaths && check_.status == ExecutionVerificationStatus::Passed) inspectPassed = true;
        }
        check(noFailedCheck && inspectPassed, "G1: an inspect_paths check Passed and none failed or is pending");
        check(v.proposalSafetyStatus != ExecutionVerificationStatus::Failed && v.buildLintTestStatus != ExecutionVerificationStatus::Failed, "G1: no failed safety/build status");
    }

    // the ledger row, typed
    check(ledgerEntry->runId == runId && ledgerEntry->projectId == project.value().id && ledgerEntry->terminalStatus == RunStatus::Completed && ledgerEntry->disposition == ManifestWorkLedgerDisposition::ManifestReady
              && !ledgerEntry->baselineFingerprint.empty() && ledgerEntry->proposalIds == std::vector<ChangeSetId>({proposalId}),
        "G1: the Work Ledger row is Completed/ManifestReady for this Run and project and names this proposal");
    check(ledgerEntry->taskDispositions.size() == 1 && ledgerEntry->taskDispositions[0].taskId == "t1" && ledgerEntry->taskDispositions[0].changeSetId == std::optional<ChangeSetId>(proposalId),
        "G1: the ledger task disposition links t1 to the proposal");
    check(ledgerEntry->verification.has_value() && identity.success() && renderManifestProposalSetVerificationJson(*ledgerEntry->verification) == renderManifestProposalSetVerificationJson(identity.value()),
        "G1: the ledger's typed verification equals the persisted identity artifact exactly");

    const auto gateBefore = runtime.manifestApplyVerificationGate().evaluate(proposalId);
    check(gateBefore.allowed && gateBefore.reasonCode == ManifestApplyVerificationGate::kEligibleCode, "G1: the Apply gate is eligible before the approval, got " + gateBefore.reasonCode + ": " + gateBefore.reasonMessage);

    // the post-apply fingerprint policy of the Run itself: the recorded baseline policy of this very Run (before the Apply it must reproduce the recorded fingerprint)
    const auto capturePolicy = RecordedBaselinePolicy::forRun(runtime.artifactService(), runId, std::optional<std::string>(ledgerEntry->baselineFingerprint), fixture.leaf.workspace);
    check(capturePolicy.success(), "G1: the Run's recorded baseline policy was resolved, got " + (capturePolicy.success() ? std::string() : capturePolicy.error()->code));
    if (!capturePolicy.success()) return 1;
    const auto captureBefore = WorkspaceBaselineProvenance::capture(capturePolicy.value());
    check(captureBefore.success() && captureBefore.value().fingerprint == ledgerEntry->baselineFingerprint, "G1: before the Apply the live workspace still has the recorded baseline fingerprint");

    const WorkspaceLayout beforeApply = inspectWorkspaceLayout(fixture.leaf.workspace);
    check(beforeApply.ok && beforeApply.sources == namesBefore && beforeApply.generatedContained, "G1: before the Apply the sources are exactly the three prepared files and everything generated is inside build/l4f");

    // ---- the refused Apply (no approval) ----
    const auto namesAtApply = fixture.leaf.names();   // sources and the generated build/l4f tree, exactly as they are right before the refused call
    const auto early = runtime.changeSetApplyService().apply(proposalId);
    check(!early.success() && early.error()->code == "proposal.no_approval", "G1: Apply before the approval is refused with proposal.no_approval, got " + (early.success() ? std::string("success") : early.error()->code));
    const ProposalView afterRefusal = readProposalView(fixture.databasePath(), runId);
    check(afterRefusal.ok && afterRefusal.proposals.size() == 1 && afterRefusal.proposals[0].state == ChangeSetState::ReadyForReview && !afterRefusal.approval.has_value() && afterRefusal.transitions.empty(),
        "G1: after the refusal the proposal is still ReadyForReview, there is no approval and no transition");
    check(!fs::exists(fixture.leaf.workspace / "result.txt") && fixture.leaf.read("sample.txt") == sampleBefore && fixture.leaf.read("CMakeLists.txt") == cmakeListsBefore && fixture.leaf.read("CMakePresets.json") == presetsBefore
              && fixture.leaf.names() == namesAtApply,
        "G1: the refused Apply changed nothing on the disk");

    // ---- the approval ----
    const auto approved = runtime.changeSetApplyService().approve(proposalId, std::string("L4G fixture"));
    check(approved.success(), "G1: approve succeeded, got " + (approved.success() ? std::string() : approved.error()->code + ": " + approved.error()->message));
    if (!approved.success()) return 1;
    check(approved.value().changeSetId == proposalId && !approved.value().snapshotHash.empty() && approved.value().approvedBy == std::optional<std::string>("L4G fixture") && !approved.value().appliedAt.has_value()
              && !approved.value().applyResult.has_value(),
        "G1: the returned approval is for this proposal, carries a snapshot hash and the fixture's actor, and has no apply outcome yet");
    const ProposalView afterApproval = readProposalView(fixture.databasePath(), runId);
    check(afterApproval.ok && afterApproval.approval.has_value() && afterApproval.approval->changeSetId == proposalId && afterApproval.approval->snapshotHash == approved.value().snapshotHash
              && !afterApproval.approval->appliedAt.has_value() && !afterApproval.approval->applyResult.has_value(),
        "G1: the durable approval equals the returned one and still has no apply outcome");
    check(afterApproval.ok && afterApproval.proposals.size() == 1 && afterApproval.proposals[0].state == ChangeSetState::ReadyForReview && !fs::exists(fixture.leaf.workspace / "result.txt"),
        "G1: the approval alone changed neither the proposal state nor the workspace");

    // ---- the Apply ----
    const auto applied = runtime.changeSetApplyService().apply(proposalId);
    check(applied.success(), "G1: apply succeeded, got " + (applied.success() ? std::string() : applied.error()->code + ": " + applied.error()->message));
    if (!applied.success()) return 1;
    check(applied.value().appliedCount == 1 && !applied.value().provenanceErrorCode.has_value(),
        "G1: one operation was applied and the provenance step reported no error, got " + std::to_string(applied.value().appliedCount) + " '" + applied.value().provenanceErrorCode.value_or("") + "'");
    check(fixture.leaf.read("result.txt") == kCreatedContent, "G1: result.txt holds exactly the proposed content");
    check(fixture.leaf.read("sample.txt") == sampleBefore && fixture.leaf.read("CMakeLists.txt") == cmakeListsBefore && fixture.leaf.read("CMakePresets.json") == presetsBefore,
        "G1: the three source files are byte-for-byte unchanged");
    const WorkspaceLayout afterApply = inspectWorkspaceLayout(fixture.leaf.workspace);
    check(afterApply.ok && afterApply.sources == std::vector<std::string>({"CMakeLists.txt", "CMakePresets.json", "result.txt", "sample.txt"}) && afterApply.generatedContained,
        "G1: the source set is exactly the three files plus result.txt and everything generated stays inside build/l4f");

    // the post-apply fingerprint, taken again by the real capture under the Run's own recorded policy
    const auto captureAfter = WorkspaceBaselineProvenance::capture(capturePolicy.value());
    check(captureAfter.success(), "G1: the post-apply workspace capture succeeded");
    std::string capturedFingerprint;
    if (captureAfter.success()) {
        capturedFingerprint = captureAfter.value().fingerprint;
        check(!capturedFingerprint.empty() && capturedFingerprint != ledgerEntry->baselineFingerprint, "G1: the post-apply workspace fingerprint differs from the initial baseline");
        bool hasResult = false;
        for (const auto& file : captureAfter.value().files) {
            if (file.relativePath == "result.txt") hasResult = file.sha256 == sha256Hex(kCreatedContent) && file.byteSize == kCreatedContent.size();
        }
        check(hasResult, "G1: the post-apply capture includes result.txt with the hash of the proposed content");
    }

    // snapshots that need the runtime's services, taken before its teardown
    const auto artifactsAfter = runtime.artifactService().listArtifacts(runId);
    check(artifactsAfter.success(), "G1: the artifacts were listed after the Apply");
    std::string provenanceText;
    std::string baselineAfterText;
    std::size_t provenanceCount = 0;
    std::size_t baselineCount = 0;
    if (artifactsAfter.success()) {
        provenanceText = artifactText(runtime, artifactsAfter.value(), "manifest-workspace-apply-provenance.md");
        baselineAfterText = artifactText(runtime, artifactsAfter.value(), "workspace-baseline.v1.json");
        for (const auto& artifact : artifactsAfter.value()) {
            if (artifact.name == "manifest-workspace-apply-provenance.md") {
                ++provenanceCount;
                check(artifact.runId == runId && artifact.kind == ArtifactKind::Report && artifact.mediaType == "text/markdown", "G1: the provenance artifact is a markdown Report owned by this Run");
            }
            if (artifact.name == "workspace-baseline.v1.json") ++baselineCount;
        }
    }
    check(provenanceCount == 1 && baselineCount == 1, "G1: exactly one provenance artifact and one (historical) baseline artifact");
    check(baselineAfterText == baselineBeforeText && !has(baselineAfterText, "result.txt"), "G1: the initial verification baseline is unchanged by the Apply and does not list result.txt");
    check(has(provenanceText, "Classification: applied_proposal_set") && has(provenanceText, "Current fingerprint: " + capturedFingerprint) && has(provenanceText, "Baseline fingerprint: " + ledgerEntry->baselineFingerprint)
              && has(provenanceText, "- " + proposalId),
        "G1: the provenance report classifies the workspace as exactly the applied proposal set, with both fingerprints and the proposal id");
    const auto gateAfter = runtime.manifestApplyVerificationGate().evaluate(proposalId);
    check(!gateAfter.allowed, "G1: after the Apply the gate no longer allows another Apply of the same proposal (it is not ReadyForReview any more), got " + gateAfter.reasonCode);

    // the barrier: the runtime (its Run manager and workers) is joined while the stand is still alive; only then the durable state is final
    fixture.runtime.reset();
    stand.server.finish();

    check(stand.server.accepts() == 4 && stand.server.requests() == 4 && stand.server.repliesSent() == 4, "G1: exactly four POSTs, all answered (the approval and the Apply called no model)");
    const auto seen = stand.server.captured();
    check(seen.size() == 4, "G1: four captured requests");
    if (seen.size() == 4) {
        for (const auto& captured : seen) {
            check(captured.requestLine == "POST /v1/chat/completions HTTP/1.1", "G1: the request line, got " + captured.requestLine);
            check(!has(captured.body, R"("strict")"), "G1: no provider-side strict marker on the wire");
        }
        const auto planFirst = messagesJson(seen[0].body);
        const auto planSecond = messagesJson(seen[1].body);
        const auto workFirst = messagesJson(seen[2].body);
        const auto workSecond = messagesJson(seen[3].body);
        const auto toolNames = [](const std::string& body) {
            std::vector<std::string> names;
            const auto root = nlohmann::json::parse(body, nullptr, false);
            if (!root.is_discarded() && root.contains("tools") && root["tools"].is_array()) {
                for (const auto& entry : root["tools"]) names.push_back(entry["function"]["name"].get<std::string>());
            }
            return names;
        };
        const auto contains = [](const std::vector<std::string>& names, const std::string& name) { return std::find(names.begin(), names.end(), name) != names.end(); };
        const auto planTools = toolNames(seen[0].body);
        const auto workTools = toolNames(seen[2].body);
        const auto finalTools = toolNames(seen[3].body);
        check(contains(planTools, "workspace_read_file") && contains(planTools, "submit_execution_manifest_draft"), "G1: POST 1 advertises the read tools and the draft terminal");
        check(contains(workTools, "workspace_read_file") && contains(workTools, "propose_change_set") && !contains(workTools, "submit_execution_manifest_draft") && !contains(workTools, "submit_task_verification"),
            "G1: POST 3 advertises the worker's read tools and the propose terminal, neither the Planner's terminal nor the verification terminal");
        check(has(toolsOf(seen[2].body), "\"enum\":[\"result.txt\"]"), "G1: POST 3's propose terminal is the exact-path one (only result.txt is allowed)");
        // The worker's second turn is NOT its session-local final turn (the Run's turn allowance is far from exhausted), so the existing runner policy
        // does not restrict it to the terminal: it offers the same tools as POST 3 with the ordinary "required" tool choice.
        check(finalTools == workTools && has(toolsOf(seen[3].body), "\"enum\":[\"result.txt\"]"), "G1: POST 4 offers exactly the tool set of POST 3, with the exact-path propose terminal");
        check(has(seen[3].body, R"("tool_choice":"required")") && has(seen[2].body, R"("tool_choice":"required")") && !has(seen[3].body, R"("tool_choice":{)"),
            "G1: the worker turns use the ordinary required tool choice (no forced terminal: the final-turn restriction is not reached)");
        check(planFirst.size() == 2 && planFirst[0]["role"] == "system" && planFirst[1]["role"] == "user", "G1: POST 1 is the system and user message only");
        for (const auto& [messages, callId, label] : {std::make_tuple(planSecond, kG1PlanReadId, std::string("planner")), std::make_tuple(workSecond, kG1WorkReadId, std::string("worker"))}) {
            const bool shape = messages.size() == 4 && messages[2]["role"] == "assistant" && messages[2]["tool_calls"].size() == 1 && messages[2]["tool_calls"][0]["id"] == callId
                && messages[2]["tool_calls"][0]["function"]["name"] == "workspace_read_file" && messages[2]["tool_calls"][0]["function"]["arguments"] == R"({"path":"sample.txt"})"
                && messages[3]["role"] == "tool" && messages[3]["tool_call_id"] == callId && messages[3]["content"].is_string() && has(messages[3]["content"].get<std::string>(), kLiteral);
            check(shape, "G1: the " + label + "'s second request carries its exact assistant call and the real read result");
        }
        check(workFirst.size() == 2 && workFirst[0]["role"] == "system" && workFirst[1]["role"] == "user", "G1: the worker begins with its own system and user message");
        check(!has(seen[2].body, kG1PlanReadId) && !has(seen[2].body, kG1PlanTerminalId) && !has(seen[3].body, kG1PlanReadId), "G1: the worker's requests do not inherit the Planner's transcript");
        check(!has(seen[0].body, kLiteral) && !has(seen[2].body, kLiteral), "G1: no literal before the sessions' own real reads");
        check(!has(seen[2].body, kCreatedContent) && !has(seen[3].body, kCreatedContent), "G1: the created content is on no request: it is only the scripted terminal answer");
    }

    // ---- the final durable reconciliation ----
    const DurableView view = readDurable(fixture.databasePath(), runId);
    check(view.ok, "G1: the durable view was read");
    check(view.run.has_value(), "G1: the durable Run row exists");
    if (view.ok && view.run.has_value()) {
        check(view.run->status == RunStatus::Completed && view.run->workflowId == kExecutionManifestWorkflowId && view.run->planningCompletionPolicy == PlanningCompletionPolicy::RequireManifest,
            "G1: the durable Run is Completed under the default policy");
        check(view.run->usage.inputTokens == 620 && view.run->usage.outputTokens == 77, "G1: the Run's aggregate usage is 620/77, got " + std::to_string(view.run->usage.inputTokens) + "/" + std::to_string(view.run->usage.outputTokens));
        const auto& budget = view.run->providerBudgetUsage;
        check(budget.turnsStarted == 4 && budget.turnsCompleted == 4 && budget.inputTokens == 620 && budget.outputTokens == 77 && budget.usageAuthoritative && budget.stopCode.empty(),
            "G1: the durable guard usage: four started/completed turns, 620/77, authoritative, no stop code");
        check(view.stages.size() == 2 && view.stages[0].status == StageStatus::Completed && view.stages[1].status == StageStatus::Completed, "G1: the planning and execution stages are Completed");
    }
    check(view.environment.has_value() && view.environment->state == VerificationEnvironmentState::ExistingProfile && view.environment->runId == runId, "G1: the Run recorded an ExistingProfile verification environment");
    check(view.readiness.has_value() && view.readiness->state == ProjectReadinessState::Ready && view.readiness->inputsFingerprint == readiness.inputsFingerprint && view.readiness->checkedAt == readiness.checkedAt
              && view.readiness->toolchainIdentity == readiness.toolchainIdentity,
        "G1: the Run reused the very same Ready evidence and made no new proof");
    check(view.manifest.has_value() && view.manifest->tasks.size() == 1, "G1: a frozen Manifest with one task");
    if (view.manifest.has_value() && view.manifest->tasks.size() == 1) {
        const auto& task = view.manifest->tasks[0];
        check(task.id == "t1" && task.role == "implementer" && task.requestedCapability == WorkspaceCapability::Propose, "G1: the frozen task t1 is a Propose task of the implementer");
        check(task.ownedPaths.empty() && task.plannedCreatePaths == std::vector<fs::path>({fs::path("result.txt")}) && task.requiredReadPaths == std::vector<fs::path>({fs::path("sample.txt")}),
            "G1: result.txt is a planned create (it is absent from the baseline), sample.txt the required read, nothing owned");
        check(task.acceptanceContract.has_value() && task.acceptanceContract->requirements.size() == 1 && task.acceptanceContract->requirements[0].id == "R1" && task.acceptanceContract->requirements[0].required
                  && task.acceptanceContract->requirements[0].verificationKind == ExecutionVerificationKind::InspectPaths && task.acceptanceContract->requirements[0].requiredOutputs.size() == 1
                  && fs::path(task.acceptanceContract->requirements[0].requiredOutputs[0]) == fs::path("result.txt"),
            "G1: the frozen contract is the required inspect_paths R1 over result.txt");
        check(view.manifest->routing.has_value() && view.manifest->routing->fingerprint == ManifestRouting::fromAssignments({assignment}).fingerprint && view.manifest->routing->members.size() == 1
                  && view.manifest->routing->members[0].providerId == catalog.providerId && view.manifest->routing->members[0].modelId == catalog.modelId,
            "G1: the frozen routing is the Run's own assignment");
    }
    check(view.tasks.size() == 1 && view.tasks[0].taskId == "t1" && view.tasks[0].state.status == ManifestTaskStatus::Completed && view.tasks[0].state.attempts == 1
              && view.tasks[0].state.changeSetId == std::optional<ChangeSetId>(proposalId) && view.tasks[0].state.inspectedRelativePaths == std::vector<std::string>({"sample.txt"}),
        "G1: task t1 was executed (Completed, one attempt, read sample.txt, produced exactly the proposal)");
    check(view.noChanges.empty(), "G1: the task is not a no-changes resolution");
    check(view.executions.size() == 2, "G1: two ModelExecution rows (Planner and worker), got " + std::to_string(view.executions.size()));
    std::uint64_t inputSum = 0;
    std::uint64_t outputSum = 0;
    for (const auto& execution : view.executions) {
        inputSum += execution.inputTokens;
        outputSum += execution.outputTokens;
        check(execution.status == ModelExecutionStatus::Completed && execution.providerId == catalog.providerId && execution.modelId == catalog.modelId, "G1: a completed ModelExecution of the local model");
        check(!execution.costPriceKnown, "G1: zero rates with positive tokens are NOT a known price");
    }
    check(inputSum == 620 && outputSum == 77, "G1: the executions sum to 620/77 once, got " + std::to_string(inputSum) + "/" + std::to_string(outputSum));
    check(view.sessions.size() == 2 && view.turns.size() == 2 && view.audits.size() == 2, "G1: two audited tool sessions");
    if (view.sessions.size() == 2 && view.turns.size() == 2 && view.audits.size() == 2) {
        std::vector<std::string> auditedIds;
        for (std::size_t index = 0; index < 2; ++index) {
            check(view.turns[index].size() == 2, "G1: two audited turns in session " + std::to_string(index));
            check(view.audits[index].size() == 1 && view.audits[index][0].toolName == "workspace_read_file" && view.audits[index][0].state == AgentToolCallState::Completed,
                "G1: exactly one completed audited read in session " + std::to_string(index));
            if (view.audits[index].size() == 1) auditedIds.push_back(view.audits[index][0].providerCallId);
        }
        std::sort(auditedIds.begin(), auditedIds.end());
        std::vector<std::string> expectedIds = {kG1PlanReadId, kG1WorkReadId};
        std::sort(expectedIds.begin(), expectedIds.end());
        check(auditedIds == expectedIds, "G1: the two audited reads carry the two provider call ids");
    }

    const ProposalView finalView = readProposalView(fixture.databasePath(), runId);
    check(finalView.ok, "G1: the final proposal view was read");
    if (finalView.ok && finalView.proposals.size() == 1) {
        const auto& done = finalView.proposals[0];
        check(done.changeSetId == proposalId && done.state == ChangeSetState::Applied && done.runId == runId && done.projectId == project.value().id, "G1: the single proposal of the Run is Applied");
        bool linkedToExecution = false;
        for (const auto& execution : view.executions) {
            if (done.modelExecutionId.has_value() && *done.modelExecutionId == execution.id) linkedToExecution = true;
        }
        check(linkedToExecution, "G1: the proposal is linked to one of the Run's ModelExecution rows");
        check(finalView.changes.size() == 1 && finalView.changes[0].changeId == changeId && finalView.changes[0].operation == FileChangeOperation::Create && finalView.changes[0].relativePath == fs::path("result.txt"),
            "G1: the stored change is still the same Create of result.txt");
        check(finalView.approval.has_value(), "G1: the ApprovalRecord is durable");
        if (finalView.approval.has_value()) {
            const auto& approval = *finalView.approval;
            check(approval.changeSetId == proposalId && approval.snapshotHash == approved.value().snapshotHash && approval.approvedBy == std::optional<std::string>("L4G fixture"),
                "G1: the approval is the original one (same snapshot hash and actor)");
            check(approval.applyResult == std::optional<std::string>("applied") && approval.appliedAt.has_value() && !approval.applyErrorCode.has_value(), "G1: the approval records an applied outcome without an error code");
            check(approval.applyHashLog.size() == 1 && approval.applyHashLog[0].changeId == changeId && approval.applyHashLog[0].relativePath == fs::path("result.txt") && !approval.applyHashLog[0].originalHash.has_value()
                      && approval.applyHashLog[0].newHash == std::optional<std::string>(sha256Hex(kCreatedContent)),
                "G1: one Create hash-log entry: no original, the new hash is the hash of the proposed content");
            check(approval.postApplyWorkspaceFingerprint.has_value() && !approval.postApplyWorkspaceFingerprint->empty() && *approval.postApplyWorkspaceFingerprint == capturedFingerprint,
                "G1: the durable post-apply fingerprint is the one a real capture under the Run's own policy gives");
            std::size_t approvedCount = 0;
            std::size_t appliedCountTransitions = 0;
            for (const auto& transition : finalView.transitions) {
                check(transition.runId == runId && transition.changeSetId == proposalId, "G1: a review transition belongs to this Run and proposal");
                if (transition.kind == ManifestWorkLedgerTransitionKind::Approved) ++approvedCount;
                if (transition.kind == ManifestWorkLedgerTransitionKind::Applied) {
                    ++appliedCountTransitions;
                    check(transition.postActionWorkspaceFingerprint == approval.postApplyWorkspaceFingerprint, "G1: the Applied transition carries the same post-apply fingerprint as the approval");
                }
            }
            check(finalView.transitions.size() == 2 && approvedCount == 1 && appliedCountTransitions == 1, "G1: the transitions of the Run are exactly Approved and Applied (no Rejected), got " + std::to_string(finalView.transitions.size()));
        }
        check(finalView.ledger.has_value() && ledgerSignature(*finalView.ledger) == ledgerBefore, "G1: the Work Ledger entry is exactly the one read before the review actions");
        check(finalView.scope.has_value(), "G1: the frozen workspace scope of the Run exists");
        if (finalView.scope.has_value()) {
            bool resultCreate = false;
            bool sampleRead = false;
            for (const auto& entry : finalView.scope->entries) {
                if (entry.relativePath == "result.txt") resultCreate = entry.role == WorkspaceScopeRole::PlannedCreate && !entry.baselineHash.has_value() && entry.taskId == "t1";
                if (entry.relativePath == "sample.txt") sampleRead = entry.role == WorkspaceScopeRole::RequiredRead && entry.baselineHash.has_value() && entry.taskId == "t1";
            }
            check(resultCreate && sampleRead, "G1: the frozen scope has result.txt as a planned create without a baseline hash and sample.txt as a required read");
        }
    } else {
        check(false, "G1: the final proposal view holds exactly one proposal");
    }
    const WorkspaceLayout afterAll = inspectWorkspaceLayout(fixture.leaf.workspace);
    check(afterAll.ok && afterAll.sources == std::vector<std::string>({"CMakeLists.txt", "CMakePresets.json", "result.txt", "sample.txt"}) && afterAll.generatedContained && fixture.leaf.read("result.txt") == kCreatedContent
              && fixture.leaf.read("sample.txt") == sampleBefore && fixture.leaf.read("CMakeLists.txt") == cmakeListsBefore && fixture.leaf.read("CMakePresets.json") == presetsBefore,
        "G1: after the teardown the workspace is still exactly the three sources plus result.txt, generated only inside build/l4f");
    return 0;
}

// ======================================================================================================================================
// L6-F1: what the verification reports of a Run say about a check that only looks at a path. Two full scripted Runs through the product
// services: the worker proposes (a) the whole tool-result envelope that a live model once copied instead of the file text, (b) the exact text.
// The Backend verification (inspect_paths = the required output exists in the candidate) does not look at the content, so BOTH proposals reach
// ReadyForReview with the same typed result; what must differ from the old reports is what they CLAIM. The comparison of the bytes below is made by
// this test on its own, independently of every report. It is not a product validation and says nothing about a live model.
// ======================================================================================================================================
const std::string kF1ScopeSentence = "These results cover the declared Backend checks only; they do not prove every natural-language acceptance criterion.";
const std::string kF1ExistenceOnly = "Path existence only; file contents were not checked.";
const std::string kF1NoCommandChecks = "No build or lint command checks were declared.";
int l6f1RunsExecuted = 0;

int l6f1ReportScopeRun(const std::string& label, const bool proposeTheToolEnvelope)
{
    ++l6f1RunsExecuted;
    // Independent expectations: the seed is what the leaf wrote to sample.txt; the envelope is built here, never taken from the product.
    const std::string seed = kLiteral + "\n";
    const std::string envelope = nlohmann::json {{"content", seed}, {"encoding", "utf-8"}, {"relativePath", "sample.txt"}, {"sizeBytes", seed.size()}, {"truncated", false}}.dump();
    const std::string proposedText = proposeTheToolEnvelope ? envelope : seed;
    const std::string proposeArguments = nlohmann::json {{"schemaVersion", "proposal-submission.v2"}, {"summary", "Create result.txt from sample.txt."},
        {"changes", nlohmann::json::array({nlohmann::json {{"change_id", "c1"}, {"operation", "create"}, {"relative_path", "result.txt"}, {"source_path", nullptr}, {"proposed_content", proposedText}}})}}.dump();
    StandGuard stand({
        {httpReply(toolTurn("call_f1r_plan_read", "workspace_read_file", R"({"path":"sample.txt"})", 120, 18)), false},
        {httpReply(toolTurn("call_f1r_plan_manifest", "submit_execution_manifest_draft", kProposePlannerDraft, 260, 31)), false},
        {httpReply(toolTurn("call_f1r_work_read", "workspace_read_file", R"({"path":"sample.txt"})", 100, 12)), false},
        {httpReply(toolTurn("call_f1r_work_propose", "propose_change_set", proposeArguments, 140, 16)), false},
    });
    if (!stand.server.ready()) return 5;
    RuntimeFixture fixture(true, true);
    if (!fixture.runtime) return 1;
    auto& runtime = *fixture.runtime;
    const Catalog catalog = createCatalog(runtime, "local", stand.server.base("/v1"), 32768, 8192);
    if (!catalog.ok) return 1;
    const auto project = runtime.projectService().createProject({"L6-F1 project", "report scope fixture", fixture.leaf.workspace});
    check(project.success(), label + ": the project was created");
    if (!project.success()) return 1;
    const auto scratch = runtime.verificationScratchService().set(fixture.leaf.root / "vs");
    check(scratch.success(), label + ": the scratch folder was configured");
    if (!scratch.success()) return 1;
    // The same real minimal CMake project and preset pair as F1/G1: the real readiness runs in this leaf only.
    check(fixture.leaf.write("CMakeLists.txt", "cmake_minimum_required(VERSION 3.21)\nproject(L4FReadOnlyFixture LANGUAGES NONE)\n"), label + ": CMakeLists.txt was written");
    check(fixture.leaf.write("CMakePresets.json",
              R"({"version":3,"configurePresets":[{"name":"l4f-audit","generator":"Ninja","binaryDir":"${sourceDir}/build/l4f"}],"buildPresets":[{"name":"l4f-audit-build","configurePreset":"l4f-audit"}]})" "\n"),
        label + ": CMakePresets.json was written");
    SystemManifestVerificationCommandRunner setupRunner;
    const auto setup = runtime.projectReadinessService().ensureReady(project.value().id, fixture.leaf.workspace, setupRunner, std::stop_token {});
    check(setup.ready, label + ": the project is ready, got " + setup.failureCode + ": " + setup.failureMessage);
    if (!setup.ready) return 1;

    const StageModelAssignment assignment = fullRunAssignment(catalog);
    StartRunRequest request = fullRunRequest(project.value().id, assignment);
    request.title = "L6-F1 report scope " + label;
    request.task = "Create result.txt from sample.txt and verify requirement R1";
    request.planningCompletionPolicy = PlanningCompletionPolicy::RequireManifest;
    if (!grantAgentAdmission(runtime, catalog, label)) return 1;
    const auto started = runtime.orchestrationService().startRun(request);
    check(started.success(), label + ": startRun accepted the request");
    if (!started.success()) return 1;
    const RunId runId = started.value();
    const auto terminal = awaitTerminalRun(runtime, runId, std::chrono::seconds {15});
    if (!terminal.has_value()) return 1;
    check(terminal->status == RunStatus::Completed, label + ": the Run completed, got status " + std::string(toString(terminal->status)) + " '" + terminal->errorMessage + "'");
    if (terminal->status != RunStatus::Completed) return 1;
    const auto ledgerEntry = awaitLedgerEntry(fixture.databasePath(), runId, kG1LedgerWaitLimit);
    if (!ledgerEntry.has_value()) return 1;

    // ---- the proposal: stored bytes, compared independently of any report ----
    const ProposalView view = readProposalView(fixture.databasePath(), runId);
    check(view.ok && view.proposals.size() == 1, label + ": exactly one proposal for the Run");
    if (!view.ok || view.proposals.size() != 1) return 1;
    const ChangeSetId proposalId = view.proposals[0].changeSetId;
    check(view.proposals[0].state == ChangeSetState::ReadyForReview && view.changes.size() == 1 && view.changes[0].operation == FileChangeOperation::Create
              && view.changes[0].relativePath == fs::path("result.txt"),
        label + ": the proposal is ReadyForReview with one Create of result.txt");
    if (view.changes.size() != 1) return 1;
    const auto stored = runtime.changeProposalService().readProposedContent(proposalId, view.changes[0].changeId);
    check(stored.success() && stored.value() == proposedText && stored.value().size() == proposedText.size(), label + ": the product store holds exactly the scripted bytes");
    if (!stored.success()) return 1;
    const std::string seedOnDisk = fixture.leaf.read("sample.txt");
    check(seedOnDisk == seed, label + ": the seed on disk is the independently built expectation");
    const bool equalToSeed = stored.value() == seedOnDisk;
    if (proposeTheToolEnvelope) {
        check(stored.value().size() == envelope.size() && envelope.size() > seed.size() && !equalToSeed, label + ": the envelope proposal is longer than the seed and is NOT equal to it (independent byte comparison)");
    } else {
        check(stored.value().size() == seed.size() && equalToSeed && !stored.value().empty() && stored.value().back() == '\n', label + ": the exact-copy proposal is byte-equal to the seed and keeps its LF");
    }
    check(!fs::exists(fixture.leaf.workspace / "result.txt"), label + ": result.txt does not exist (Apply is never called here)");
    check(!view.approval.has_value() && view.transitions.empty(), label + ": no approval and no review transition");

    // ---- the typed result is the same for both contents: existence passed, nothing about the content ----
    const auto artifacts = runtime.artifactService().listArtifacts(runId);
    check(artifacts.success(), label + ": the artifacts were listed");
    if (!artifacts.success()) return 1;
    const std::string identityText = artifactText(runtime, artifacts.value(), "manifest-verification-identity.v1.json");
    const std::string verificationText = artifactText(runtime, artifacts.value(), "manifest-verification.md");
    const std::string reportText = artifactText(runtime, artifacts.value(), "manifest-run-report.md");
    const auto identity = parseManifestProposalSetVerificationJson(identityText);
    check(identity.success(), label + ": the verification identity parses");
    if (identity.success()) {
        const auto& v = identity.value();
        check(v.acceptanceStatus == ExecutionVerificationStatus::Passed && v.criteria.size() == 1 && v.criteria[0].status == ExecutionVerificationStatus::Passed && v.checks.size() == 1
                  && v.checks[0].kind == ExecutionVerificationKind::InspectPaths && v.checks[0].status == ExecutionVerificationStatus::Passed,
            label + ": the typed result is unchanged: one inspect_paths check Passed and the required criterion Passed");
    }
    const auto gate = runtime.manifestApplyVerificationGate().evaluate(proposalId);
    check(gate.allowed && gate.reasonCode == ManifestApplyVerificationGate::kEligibleCode, label + ": the Apply gate disposition is unchanged (eligible), got " + gate.reasonCode);

    // ---- the claim of both saved reports ----
    for (const auto& [name, text] : {std::make_pair(std::string("manifest-verification.md"), verificationText), std::make_pair(std::string("manifest-run-report.md"), reportText)}) {
        const std::string where = label + ": " + name;
        check(!text.empty(), where + " exists");
        check(has(text, "## Declared Backend check results") && has(text, kF1ScopeSentence), where + " names its results the declared Backend checks and limits them (no natural-language proof)");
        check(!has(text, "## Acceptance-criteria verification"), where + " no longer makes the blanket Acceptance-criteria verification claim");
        check(has(text, kF1ExistenceOnly), where + " says that inspect_paths is path existence only and the contents were not checked");
        check(has(text, "## Build and lint check results\n\nStatus: not_run") && has(text, kF1NoCommandChecks) && !has(text, "## Combined build, lint, and test verification"),
            where + " does not present an empty build/lint set as an executed build, lint or test");
    }
    fixture.runtime.reset();
    stand.server.finish();
    check(stand.server.requests() == 4 && stand.server.repliesSent() == 4, label + ": the scripted stand saw four POSTs (a count of the script, not a quality of any model)");
    return 0;
}

int l6f1ReportOfAnEnvelopeProposal() { return l6f1ReportScopeRun("H1", true); }
int l6f1ReportOfAnExactCopyProposal() { return l6f1ReportScopeRun("H2", false); }

// ---- C: short controls of the leaf's ownership and cleanup ------------------------------------------------------------------------------------
// Control data lives ONLY in an exclusively created area of its own (a real Leaf). Test-only faults go to a LOCAL sink and never touch the
// process totals; the area itself is released for real at the end and any fault of THAT is a real fixture fault.
std::string slurp(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

int cControlsOfTheLeaf()
{
    fs::path areaRoot;
    {
        Leaf area;
        check(area.ok(), "C: the control area was created exclusively");
        if (!area.ok()) return 1;
        areaRoot = area.root;
        const fs::path tmp = area.workspace;   // the "temp parent" of every control leaf

        // C1: a candidate that is already taken is never adopted, entered, changed or removed.
        const fs::path occupied = tmp / (std::string(kLeafPrefix) + "taken");
        std::error_code ec;
        check(fs::create_directory(occupied, ec) && !ec, "C1: the occupied candidate was prepared");
        {
            std::ofstream sentinel(occupied / "sentinel.txt", std::ios::binary);
            sentinel << "KEEP-ME";
        }
        check(slurp(occupied / "sentinel.txt") == "KEEP-ME", "C1: the sentinel was written");
        std::vector<std::string> localFaults;
        const FaultSink local = [&localFaults](const std::string& what) { localFaults.push_back(what); };
        const Remover real = [](const fs::path& path, std::error_code& error) { fs::remove_all(path, error); };

        fs::path retried;
        {
            int calls = 0;
            Leaf leaf(tmp, local, real, [&calls] { return std::string(kLeafPrefix) + (calls++ == 0 ? "taken" : "free"); });
            check(leaf.ok() && leaf.root == tmp / (std::string(kLeafPrefix) + "free"), "C1: the next candidate is used when the first is taken");
            retried = leaf.root;
            check(fs::exists(leaf.workspace) && fs::exists(leaf.proposals), "C1: its own subdirectories exist");
        }
        check(!fs::exists(retried), "C1: the leaf's own cleanup removed it");
        check(fs::exists(occupied) && slurp(occupied / "sentinel.txt") == "KEEP-ME" && !fs::exists(occupied / "workspace") && !fs::exists(occupied / "proposals"),
            "C1: the taken candidate, its sentinel and its (lack of) subdirectories are untouched");
        check(localFaults.empty(), "C1: a retry is not a fault");

        {
            Leaf refused(tmp, local, real, [] { return std::string(kLeafPrefix) + "taken"; });
            check(!refused.ok() && refused.root.empty(), "C1: when every candidate is taken the construction refuses");
        }
        check(localFaults.size() == 1, "C1: the refusal is reported exactly once, got " + std::to_string(localFaults.size()));
        check(fs::exists(occupied) && slurp(occupied / "sentinel.txt") == "KEEP-ME" && !fs::exists(occupied / "workspace") && !fs::exists(occupied / "proposals"),
            "C1: the refusal did not touch the taken leaf");
        localFaults.clear();

        // C2: the own leaf is cleaned at a normal exit and at an exceptional exit.
        fs::path normalRoot;
        {
            Leaf leaf(tmp, local, real);
            normalRoot = leaf.root;
            check(leaf.ok() && leaf.write("f.txt", "x") && leaf.read("f.txt") == "x" && leaf.names() == std::vector<std::string>({"f.txt"}), "C2: the leaf is usable");
        }
        check(!normalRoot.empty() && !fs::exists(normalRoot), "C2: cleaned at a normal exit");
        fs::path thrownRoot;
        try {
            Leaf leaf(tmp, local, real);
            thrownRoot = leaf.root;
            throw std::runtime_error("scenario failed");
        } catch (const std::runtime_error&) {
        }
        check(!thrownRoot.empty() && !fs::exists(thrownRoot), "C2: cleaned at an exceptional exit");
        check(localFaults.empty(), "C2: no fault at a clean cleanup");

        // C3: a cleanup failure is never silent and is recorded exactly once.
        const int faultsBeforeC3 = fixtureFaults;
        int removerCalls = 0;
        const Remover failing = [&removerCalls](const fs::path&, std::error_code& error) {
            ++removerCalls;
            error = std::make_error_code(std::errc::permission_denied);
        };
        fs::path stuck;
        {
            Leaf leaf(tmp, local, failing);
            stuck = leaf.root;
            leaf.release();
            leaf.release();
        }   // the destructor is a third release
        check(removerCalls == 1, "C3: the removal was attempted once, got " + std::to_string(removerCalls));
        check(localFaults.size() == 1 && localFaults[0].rfind("leaf cleanup failed", 0) == 0, "C3: the failed cleanup is reported exactly once, got " + std::to_string(localFaults.size()));
        check(!stuck.empty() && fs::exists(stuck), "C3: the injected failure left the data (the area cleanup below removes it)");
        check(fixtureFaults == faultsBeforeC3, "C3: the local fault stayed out of the process totals");

        // C4: the removal guard.
        const fs::path parent = tmp;
        check(Leaf::mayRemove(parent / (std::string(kLeafPrefix) + "x"), parent), "C4: an own leaf is removable");
        check(!Leaf::mayRemove(fs::path {}, parent) && !Leaf::mayRemove(parent, parent) && !Leaf::mayRemove(parent.parent_path(), parent)
                  && !Leaf::mayRemove(parent / "other-name", parent) && !Leaf::mayRemove(fs::path(std::string(kLeafPrefix) + "x"), parent)
                  && !Leaf::mayRemove(parent / (std::string(kLeafPrefix) + "x") / "child", parent) && !Leaf::mayRemove(parent / (std::string(kLeafPrefix) + "x"), fs::path {}),
            "C4: empty, the parent itself, its parent, a foreign name, a relative path, a grandchild and an empty parent are all refused");
    }   // the area is released for REAL here: a fault of this cleanup is a real fixture fault
    check(!areaRoot.empty() && !fs::exists(areaRoot), "C: the control area, including the injected leftover, is gone");
    return 0;
}

// The ONE driver of the suite: runs the scenarios in order and stops at the first one that returns ANY nonzero code (1 = the scenario could not
// continue, 5 = the fixture could not start) - a nonzero code is never swallowed, even when the scenario did not touch the global counters.
// The code is returned as it is; it never reads or changes the global failure counters (the final verdict is scenario() below).
int runSequence(const std::vector<std::function<int()>>& scenarios)
{
    for (const auto& run : scenarios) {
        const int code = run();
        if (code != 0) return code;
    }
    return 0;
}

// Controls of the driver itself, with LOCAL callbacks only (no child process, no fault injected into a real fixture, no counter reset): a
// callback that returns 1 without recording any failure still gives code 1 and stops the sequence; the fixture code 5 is not turned into
// success either; a clean sequence runs completely and returns 0.
int dControlsOfTheDriver()
{
    const int failuresBefore = failures;
    const int faultsBefore = fixtureFaults;
    int ran = 0;
    const auto ok = [&ran] { ++ran; return 0; };
    const auto stopOne = [&ran] { ++ran; return 1; };
    const auto stopFive = [&ran] { ++ran; return 5; };

    check(runSequence({ok, stopOne, ok}) == 1 && ran == 2, "D: a scenario returning 1 gives code 1 and the next scenario does not run, ran=" + std::to_string(ran));
    ran = 0;
    check(runSequence({stopOne}) == 1 && ran == 1, "D: a single scenario returning 1 is not success");
    ran = 0;
    check(runSequence({ok, stopFive, ok}) == 5 && ran == 2, "D: the fixture code 5 is returned and stops the sequence, ran=" + std::to_string(ran));
    ran = 0;
    check(runSequence({ok, ok, ok}) == 0 && ran == 3, "D: a clean sequence runs completely and returns 0, ran=" + std::to_string(ran));
    check(runSequence({}) == 0, "D: an empty sequence is a clean one");
    check(failures == failuresBefore && fixtureFaults == faultsBefore, "D: the control left the global failure counters exactly as they were");
    return 0;
}

int scenario()
{
    const int code = runSequence({dControlsOfTheDriver, dControlsOfTheBoundary, cControlsOfTheLeaf, l6f1ReportOfAnEnvelopeProposal, l6f1ReportOfAnExactCopyProposal, l1InspectEndToEnd, l2CompatibleKeyAndIsolation, l3ServerIgnoresTheTerminalPolicy,
        l4StrictStaysClosed, l5ValidatedInspect, l6ReadArgumentsAreValidated, l7ValidatedProposeStoresAProposal, l8InvalidTerminalStoresNothing,
        r1RuntimeDefaultStaysStrictClosed, r2ExecutionDisabledBeatsTheLocalFlag, r3OptInThroughTheRuntimeFactory, p1PlannerFreezesAManifest,
        p2IdentityRefusals, f1FullReadOnlyRun, d32PlannerAndWorkerRequestSizeLinesReachTheSavedReports, f2DefaultFailsClosedAtPlanning, g1ProposeApplyRun, b1PlannerRefusedAnswerKeepsItsReportedUsage,
        b1PlannerAnswerWithoutUsageIsAnUnrecordedTurn});
    if (code != 0) return code;
    check(l6f1RunsExecuted == 2, "L6-F1: both report-scope scenarios (envelope and exact copy) were executed in this process, got " + std::to_string(l6f1RunsExecuted));
    return failures == 0 && fixtureFaults == 0 ? 0 : 1;
}

} // namespace

int main()
{
    WinsockSession winsock;   // outlives every stand
    if (!winsock.ok()) {
        std::cerr << "Winsock could not start" << std::endl;
        return 5;
    }
    try {
        const int code = scenario();
        std::cout << "checks=" << checks << " failures=" << failures << " fixtureFaults=" << fixtureFaults << '\n';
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
