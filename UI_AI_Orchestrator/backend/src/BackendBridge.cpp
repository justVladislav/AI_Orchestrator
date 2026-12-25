#include <ai/ui/BackendBridge.hpp>

#include <ai/ui/LocalRequestLimitController.hpp>
#include <ai/ui/RoleLoopProbeController.hpp>

#include <QCoreApplication>
#include <QStandardPaths>

#include <utility>

std::filesystem::path BackendBridge::resolveDatabasePath(const QString& databasePathOverride)
{
    if (!databasePathOverride.isEmpty()) {
        // Tests pass an isolated path explicitly; production callers leave it
        // empty and use the stable per-user application data location below.
        return std::filesystem::path(databasePathOverride.toStdWString());
    }

    // Path resolution is a desktop concern. Opening, directory creation,
    // migrations, repositories, and failure handling all belong to the
    // backend-owned Runtime and remain invisible to this Qt adapter.
    const QString appDataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return std::filesystem::path(appDataDir.toStdWString()) / "orchestrator.sqlite";
}

BackendBridge::BackendBridge(QObject* parent)
    : BackendBridge(QString(), parent)
{
}

BackendBridge::BackendBridge(const QString& databasePathOverride, QObject* parent)
    : BackendBridge(databasePathOverride, nullptr, parent)
{
}

BackendBridge::BackendBridge(const QString& databasePathOverride,
    std::shared_ptr<ai::application::IMockWorkflowGate> mockWorkflowGate, QObject* parent)
    : BackendBridge(databasePathOverride, std::move(mockWorkflowGate), nullptr, parent)
{
}

BackendBridge::BackendBridge(
    const QString& databasePathOverride, ai::application::IModelDiscovery& discoveryOverride, QObject* parent)
    : BackendBridge(databasePathOverride, nullptr, &discoveryOverride, parent)
{
}

BackendBridge::BackendBridge(const QString& databasePathOverride,
    std::shared_ptr<ai::application::IMockWorkflowGate> mockWorkflowGate,
    ai::application::IModelDiscovery* discoveryOverride, QObject* parent)
    : QObject(parent)
    // Runtime must be initialized before every controller that references it.
    // enableAgentToolExecution defaults to false in BackendRuntimeConfig
    // (see its own doc comment: "Set to true only ... in future production
    // compositions that have passed the full workspace-security audit").
    // Turned on here for the desktop composition now that Stage 1-7 have
    // shipped and tested that audit: WorkspacePathGuard adversarial path
    // tests, FilesystemWorkspaceToolExecutor's read-only-only tool surface,
    // secret scanning before any content leaves the workspace, and the
    // fail-closed AgentToolExecutionService storage gate itself.
    , runtime_(ai::backend::BackendRuntimeConfig {
          .databasePath = resolveDatabasePath(databasePathOverride),
          .enableAgentToolExecution = true,
          .mockWorkflowGate = std::move(mockWorkflowGate),
          // C2: the desktop opt-in of the finished local agent mode (application-validated sessions, A2 per-model admission, L2 price
          // declaration). It only chooses the composition: in a build with the real agent adapters the effective readiness
          // (BackendRuntime::agentAdmissionAvailable) is true, otherwise it stays false. No model is admitted, free or enabled by it - every local
          // model stays "not admitted" until its owner grants the permission explicitly.
          .enableLocalApplicationValidatedAgentSessions = true})
    , settingsController_(runtime_.applicationSettingsService(),
          runtime_.executionProfileService(), runtime_.providerCatalogService(),
          runtime_.verificationScratchService(), this)
    // BackendRuntime performs startup recovery before its constructor returns,
    // so every controller's constructor-time refresh sees recovered state.
    , workspaceContextController_(runtime_.workspaceContextService(), this)
    , providerCatalogController_(runtime_.providerCatalogService(), runtime_.agentAdmissionAvailable(), this)
    , executionProfileController_(runtime_.executionProfileService(), this)
    , runDraftController_(runtime_.runDraftService(), this)
    , credentialController_(
          runtime_.credentialManagementService(), providerCatalogController_, this)
    , executionAnalyticsController_(
          runtime_.executionAnalyticsService(), runtime_.providerCatalogService(), this)
    , comparisonController_(
          runtime_.comparisonService(), runtime_.comparisonReadModelService(),
          runtime_.providerCatalogService(),
          runtime_.comparisonExecutionManager(), this)
    , agentSessionController_(
          runtime_.agentToolReadModelService(), runtime_.changeProposalService(),
          runtime_.changeSetApplyService(), runtime_.proposalReviewService(),
          runtime_.manifestApplyVerificationGate(), this)
    , manifestController_(
          runtime_.manifestReadModelService(), runtime_.verificationBootstrapRetryService(),
          runtime_.manifestVerificationContinuationReadModelService(),
          runtime_.manifestVerificationContinuationPreparationService(),
          runtime_.manifestVerificationContinuationRepairService(), this)
    , manualHandoffController_(std::make_unique<ManifestVerificationManualHandoffController>(
          runtime_.manifestVerificationManualHandoffReadModelService(),
          runtime_.manifestVerificationManualHandoffService(),
          runtime_.changeProposalService(), runtime_.changeSetApplyService(),
          runtime_.proposalReviewService(), runtime_.manifestApplyVerificationGate(), this))
    , projectContextController_(std::make_unique<ProjectContextController>(
          runtime_.projectContextSnapshotService(), this))
    , chatController_(runtime_.chatService(), runtime_.providerCatalogService(), *projectContextController_,
          &runtime_.executionAnalyticsService(), this)
    , projectMemoryController_(runtime_.projectMemoryService(),
          runtime_.projectMemoryCompactionService(), runtime_.providerCatalogService(), runtime_.compactionIntentReadModel(), this)
    , projectController_(runtime_.projectService(), this)
    , projectVerificationSetupController_(
          std::make_unique<ProjectVerificationSetupController>(this))
    , promptWorkshopController_(std::make_unique<PromptWorkshopController>(
          runtime_.runDraftPlanService(), this))
    , outcomeBriefController_(std::make_unique<OutcomeBriefController>(runtime_.outcomeBriefReadModelService(), this))
    , followUpPlanController_(std::make_unique<FollowUpPlanController>(
          runtime_.followUpPlanService(), runtime_.followUpPlanReadModel(), this))
    , projectOutputApprovalController_(std::make_unique<ProjectOutputApprovalController>(
          runtime_.projectOutputApprovalService(), this))
    , projectCostController_(std::make_unique<ProjectCostController>(
          runtime_.projectCostService(), runtime_.providerCatalogService(), this))
    , compactionIntentRecoveryController_(std::make_unique<CompactionIntentRecoveryController>(
          runtime_.compactionIntentRecoveryReport(), runtime_.compactionIntentRecoveryError(), this))
    , providerConnectionController_(std::make_unique<ProviderConnectionController>(
          discoveryOverride != nullptr ? *discoveryOverride : runtime_.modelDiscovery(), runtime_.providerCatalogService(), this))
    , providerModelBrowser_(std::make_unique<ProviderModelBrowser>(
          *providerConnectionController_, runtime_.providerCatalogService(), this))
    , providerAddressAdvisor_(std::make_unique<ProviderAddressAdvisor>(this))
    // P2-2: the SAME limit service, catalog and (read-only) queue snapshot of this runtime; the controller adds no second writer.
    , localRequestLimitController_(std::make_unique<LocalRequestLimitController>(
          runtime_.localRequestLimitService(), runtime_.providerCatalogService(),
          [&runtime = runtime_](const std::string& resourceKey) { return runtime.localRequestSlotSnapshot(resourceKey); }, this))
    // R1-B/C 4b: the runtime's SAME catalog and admission-checking session factory; the controller writes nothing and starts no timer.
    , roleLoopProbeController_(std::make_unique<RoleLoopProbeController>(
          runtime_.providerCatalogService(), runtime_.agentSessionFactory(), this))
    , taskController_(runtime_.taskService(), this)
    , runController_(runtime_.orchestrationService(), runtime_.artifactService(),
          runtime_.providerCatalogService(),
          runtime_.manifestVerificationManualHandoffReadModelService(), runtime_.agentAdmissionAvailable(), this)
{
    // AG-18.4B-R1: the selected project's durable verification readiness (status, "check again", the user's choice of a pair).
    projectVerificationSetupController_->setReadinessService(&runtime_.projectReadinessService());
    // PC-4C: brings the Outcome Briefs of older Runs up to date on a worker thread (bounded; it never delays the window and writes
    // only the brief repository). The runtime stops and joins it when it is destroyed.
    runtime_.startOutcomeBriefBackfill();

    // Archiving can invalidate the globally active project. Re-read through
    // WorkspaceContextService so its stale-reference self-healing is
    // immediately reflected in QML instead of waiting for an app restart.
    connect(
        &projectController_, &ProjectController::projectArchived,
        &workspaceContextController_, &WorkspaceContextController::refresh);
    connect(&projectController_, &ProjectController::projectCreated,
            &chatController_, &ChatController::notifyChoicesChanged);
    connect(&projectController_, &ProjectController::projectArchived,
            &chatController_, &ChatController::notifyChoicesChanged);
    connect(&projectController_, &ProjectController::projectRestored,
            &chatController_, &ChatController::notifyChoicesChanged);
    // A successfully completed run closes its linked open tasks, which also
    // removes them from the Overview Needs Attention panel.
    connect(&runController_, &RunController::runFinished,
            &taskController_, &TaskController::completeTasksForRun);
    // Run selection is application state, not a side effect of whether a
    // particular QML detail component happens to be visible. In particular,
    // a Prepared continuation child has no ordinary Manifest of its own yet;
    // gating ManifestPanel visibility on ManifestController state while QML
    // was also responsible for selecting that controller created a bootstrap
    // cycle and hid the paid-repair action. Synchronize both detail
    // controllers directly from the authoritative RunController selection.
    connect(&runController_, &RunController::selectedRunIdChanged, this, [this] {
        const QString runId = runController_.selectedRunId();
        // PC-4D: FIRST. The other controllers announce state changes while they switch (the agent session controller does so
        // synchronously), and the Outcome block listens to those announcements: if it were still on the PREVIOUS Run, the first one
        // would read that Run's brief with a synchronous SQLite lookup on the UI thread - exactly while the worker of the Run that has
        // just been started is writing. Switched first, the block is already empty and on the new Run, so those announcements read
        // nothing (it reads nothing while no block is shown). The read for the new Run follows later, see selectRunSoon().
        outcomeBriefController_->selectRunSoon(runId);
        // PC-5D: the follow-up status of the new Run is read later too (never synchronously while the worker of a Run that has just
        // been started is writing), and the previous Run's status is dropped at once.
        followUpPlanController_->selectRunSoon(runId);
        static_cast<void>(agentSessionController_.selectRun(runId));
        static_cast<void>(manifestController_.selectRun(runId));
        static_cast<void>(manualHandoffController_->selectRun(runId));
    });
    // PC-4D: the read-only Outcome block re-reads when something that can change the brief happens to the selected Run: it finishes,
    // a proposal is reviewed or applied, a handoff is created. The reconciler's own hook runs a moment AFTER these events, so the
    // controller reads now and once more shortly after. Progress events of a running Run deliberately do NOT read (a read is a
    // synchronous SQLite lookup on the UI thread that contends with the worker). It never writes and never asks the reconciler to run.
    connect(&runController_, &RunController::runFinished, this, [this](const QString& runId, const QString&) {
        outcomeBriefController_->onRunFinished(runId);
    });
    connect(&agentSessionController_, &AgentSessionController::stateChanged,
        outcomeBriefController_.get(), &OutcomeBriefController::scheduleRefresh);
    connect(manualHandoffController_.get(), &ManifestVerificationManualHandoffController::durableStateChanged,
        outcomeBriefController_.get(), [this](const QString&) { outcomeBriefController_->scheduleRefresh(); });
    // PC-5D: the follow-up block depends on the brief (the gate reads it), so it re-reads when the shown brief changes - and only then.
    connect(outcomeBriefController_.get(), &OutcomeBriefController::briefChanged,
        followUpPlanController_.get(), &FollowUpPlanController::refresh);
    // Drafts saved by a follow-up Confirm appear in the Drafts list without a restart (only a Confirm that really wrote them).
    connect(followUpPlanController_.get(), &FollowUpPlanController::draftsCreated,
        &runDraftController_, [this](const QString&, int) { runDraftController_.refresh(); });
    // Manual verification never rewrites the original Failed Run. Refresh
    // the separate Backend-owned resolution projection after every durable
    // handoff mutation (create/reverify/discard/review/apply), so RunsPage
    // updates immediately rather than only after an application restart.
    connect(manualHandoffController_.get(),
        &ManifestVerificationManualHandoffController::durableStateChanged,
        this, [this](const QString&) {
            runController_.refreshManualHandoffResolutions();
        });
    connect(&providerCatalogController_, &ProviderCatalogController::catalogChanged,
            &chatController_, &ChatController::notifyChoicesChanged);
    connect(&providerCatalogController_, &ProviderCatalogController::catalogChanged,
            &comparisonController_, &ComparisonController::notifyCatalogChanged);
    connect(&providerCatalogController_, &ProviderCatalogController::catalogChanged,
            &runController_, &RunController::refreshAgentChoices);
    connect(&providerCatalogController_, &ProviderCatalogController::catalogChanged,
            &settingsController_, &SettingsController::refreshChoices);
    // L1-5c: all four signals are ONLY a trigger for the coordinator's comparison with the provider gate. None of them carries a provider
    // id, and operationFailed can arrive after a side effect: the gate, not the signal, decides what is stale. A model-only refresh (no
    // provider scope was opened) therefore cancels nothing. No code or text of the other controller's error is passed on.
    connect(&providerCatalogController_, &ProviderCatalogController::catalogChanged,
            providerConnectionController_.get(), &ProviderConnectionController::onConfigurationSignal);
    connect(&providerCatalogController_, &ProviderCatalogController::operationFailed,
            providerConnectionController_.get(), &ProviderConnectionController::onConfigurationSignal);
    connect(&credentialController_, &CredentialController::credentialChanged,
            providerConnectionController_.get(), &ProviderConnectionController::onConfigurationSignal);
    connect(&credentialController_, &CredentialController::operationFailed,
            providerConnectionController_.get(), &ProviderConnectionController::onConfigurationSignal);
    // L1-6b: the model browser only FORWARDS "something may differ" as browseChanged; it never caches, so the order of its slots relative to
    // the connection slots above is not a precondition of correctness (browse() always re-reads the live state).
    connect(providerConnectionController_.get(), &ProviderConnectionController::viewChanged,
            providerModelBrowser_.get(), &ProviderModelBrowser::onViewChanged);
    connect(&providerCatalogController_, &ProviderCatalogController::catalogChanged,
            providerModelBrowser_.get(), &ProviderModelBrowser::onCatalogChanged);
    // P2-2: a saved address can move a provider to another port: the read-only limit views read again. Only a notification - it never
    // reloads the service and never writes a limit.
    connect(&providerCatalogController_, &ProviderCatalogController::catalogChanged,
            localRequestLimitController_.get(), &LocalRequestLimitController::notifyCatalogChanged);
    // R1-B/C 4b: an accepted Run never waits for a role check: the check is only asked to stop (non-blocking).
    connect(&runController_, &RunController::runAccepted, roleLoopProbeController_.get(), [this](const QString&) { roleLoopProbeController_->cancelAll(); });
    connect(&executionProfileController_, &ExecutionProfileController::profilesChanged,
            &settingsController_, &SettingsController::refresh);
    // PC-3C: Drafts written by the Prompt Workshop appear in the Drafts list without a restart. Only a create that
    // really wrote drafts announces itself (a repeated create does not).
    connect(promptWorkshopController_.get(), &PromptWorkshopController::draftsCreated,
            &runDraftController_, [this](const QString&, int) { runDraftController_.refresh(); });
}

// Defined here, where LocalRequestLimitController is complete (the member is a std::unique_ptr of a forward-declared type).
BackendBridge::~BackendBridge() = default;

QString BackendBridge::applicationVersion() const
{
    return QCoreApplication::applicationVersion();
}

QString BackendBridge::status() const
{
    if (runtime_.storageError().has_value()) {
        return QStringLiteral("SQLite storage unavailable: %1")
            .arg(QString::fromStdString(runtime_.storageError()->message));
    }
    if (runtime_.recoveryError().has_value()) {
        return QStringLiteral("Application Layer and Qt Adapter are ready; startup recovery failed: %1")
            .arg(QString::fromStdString(runtime_.recoveryError()->message));
    }
    return QStringLiteral("Application Layer and Qt Adapter are ready");
}

QObject* BackendBridge::projects() noexcept { return &projectController_; }
QObject* BackendBridge::projectVerificationSetup() noexcept
{
    return projectVerificationSetupController_.get();
}
QObject* BackendBridge::projectOutputApprovals() noexcept { return projectOutputApprovalController_.get(); }
QObject* BackendBridge::tasks() noexcept { return &taskController_; }
QObject* BackendBridge::runs() noexcept { return &runController_; }
QObject* BackendBridge::workspace() noexcept { return &workspaceContextController_; }
QObject* BackendBridge::providerCatalog() noexcept { return &providerCatalogController_; }
QObject* BackendBridge::executionProfiles() noexcept { return &executionProfileController_; }
QObject* BackendBridge::runDrafts() noexcept { return &runDraftController_; }
QObject* BackendBridge::credentials() noexcept { return &credentialController_; }
QObject* BackendBridge::providerConnection() noexcept { return providerConnectionController_.get(); }
QObject* BackendBridge::providerModels() noexcept { return providerModelBrowser_.get(); }
QObject* BackendBridge::providerAddress() noexcept { return providerAddressAdvisor_.get(); }
QObject* BackendBridge::localRequestLimits() noexcept { return localRequestLimitController_.get(); }
QObject* BackendBridge::chats() noexcept { return &chatController_; }
QObject* BackendBridge::executionAnalytics() noexcept { return &executionAnalyticsController_; }
QObject* BackendBridge::projectCost() noexcept { return projectCostController_.get(); }
QObject* BackendBridge::compactionRecovery() noexcept { return compactionIntentRecoveryController_.get(); }
QObject* BackendBridge::comparisons() noexcept { return &comparisonController_; }
QObject* BackendBridge::agentSessions() noexcept { return &agentSessionController_; }
QObject* BackendBridge::manifest() noexcept { return &manifestController_; }
QObject* BackendBridge::manualHandoff() noexcept { return manualHandoffController_.get(); }
QObject* BackendBridge::outcomeBrief() noexcept { return outcomeBriefController_.get(); }
QObject* BackendBridge::settings() noexcept { return &settingsController_; }
QObject* BackendBridge::projectMemory() noexcept { return &projectMemoryController_; }

QObject* BackendBridge::projectContext() noexcept { return projectContextController_.get(); }
QObject* BackendBridge::promptWorkshop() noexcept { return promptWorkshopController_.get(); }
QObject* BackendBridge::followUpPlan() noexcept { return followUpPlanController_.get(); }
ProjectController& BackendBridge::projectController() noexcept { return projectController_; }
ProjectVerificationSetupController& BackendBridge::projectVerificationSetupController() noexcept
{
    return *projectVerificationSetupController_;
}
ProjectOutputApprovalController& BackendBridge::projectOutputApprovalController() noexcept
{
    return *projectOutputApprovalController_;
}
TaskController& BackendBridge::taskController() noexcept { return taskController_; }
RunController& BackendBridge::runController() noexcept { return runController_; }
WorkspaceContextController& BackendBridge::workspaceContextController() noexcept
{
    return workspaceContextController_;
}
bool BackendBridge::agentAdmissionAvailable() const noexcept { return runtime_.agentAdmissionAvailable(); }

ProviderCatalogController& BackendBridge::providerCatalogController() noexcept
{
    return providerCatalogController_;
}
ExecutionProfileController& BackendBridge::executionProfileController() noexcept
{
    return executionProfileController_;
}
RunDraftController& BackendBridge::runDraftController() noexcept
{
    return runDraftController_;
}
CredentialController& BackendBridge::credentialController() noexcept
{
    return credentialController_;
}
ProviderConnectionController& BackendBridge::providerConnectionController() noexcept
{
    return *providerConnectionController_;
}
ProviderModelBrowser& BackendBridge::providerModelBrowser() noexcept
{
    return *providerModelBrowser_;
}
ProviderAddressAdvisor& BackendBridge::providerAddressAdvisor() noexcept
{
    return *providerAddressAdvisor_;
}
LocalRequestLimitController& BackendBridge::localRequestLimitController() noexcept
{
    return *localRequestLimitController_;
}
RoleLoopProbeController& BackendBridge::roleLoopProbeController() noexcept
{
    return *roleLoopProbeController_;
}
ChatController& BackendBridge::chatController() noexcept { return chatController_; }
ExecutionAnalyticsController& BackendBridge::executionAnalyticsController() noexcept
{
    return executionAnalyticsController_;
}
ProjectCostController& BackendBridge::projectCostController() noexcept
{
    return *projectCostController_;
}
ComparisonController& BackendBridge::comparisonController() noexcept
{
    return comparisonController_;
}
AgentSessionController& BackendBridge::agentSessionController() noexcept
{
    return agentSessionController_;
}
ManifestController& BackendBridge::manifestController() noexcept
{
    return manifestController_;
}
ManifestVerificationManualHandoffController& BackendBridge::manualHandoffController() noexcept
{
    return *manualHandoffController_;
}
OutcomeBriefController& BackendBridge::outcomeBriefController() noexcept
{
    return *outcomeBriefController_;
}
SettingsController& BackendBridge::settingsController() noexcept
{
    return settingsController_;
}
ProjectMemoryController& BackendBridge::projectMemoryController() noexcept
{
    return projectMemoryController_;
}

ProjectContextController& BackendBridge::projectContextController() noexcept
{
    return *projectContextController_;
}

PromptWorkshopController& BackendBridge::promptWorkshopController() noexcept
{
    return *promptWorkshopController_;
}

FollowUpPlanController& BackendBridge::followUpPlanController() noexcept
{
    return *followUpPlanController_;
}

bool BackendBridge::storageAvailable() const noexcept { return runtime_.storageAvailable(); }
