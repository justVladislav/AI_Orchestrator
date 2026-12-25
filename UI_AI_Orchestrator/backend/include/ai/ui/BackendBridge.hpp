#pragma once

#include <ai/backend/BackendRuntime.hpp>
#include <ai/ui/AgentSessionController.hpp>
#include <ai/ui/CredentialController.hpp>
#include <ai/ui/ChatController.hpp>
#include <ai/ui/ComparisonController.hpp>
#include <ai/ui/ExecutionProfileController.hpp>
#include <ai/ui/ExecutionAnalyticsController.hpp>
#include <ai/ui/FollowUpPlanController.hpp>
#include <ai/ui/ManifestController.hpp>
#include <ai/ui/ManifestVerificationManualHandoffController.hpp>
#include <ai/ui/OutcomeBriefController.hpp>
#include <ai/ui/ProjectContextController.hpp>
#include <ai/ui/CompactionIntentRecoveryController.hpp>
#include <ai/ui/ProjectCostController.hpp>
#include <ai/ui/ProjectController.hpp>
#include <ai/ui/ProjectMemoryController.hpp>
#include <ai/ui/ProjectOutputApprovalController.hpp>
#include <ai/ui/ProjectVerificationSetupController.hpp>
#include <ai/ui/PromptWorkshopController.hpp>
#include <ai/ui/TaskController.hpp>
#include <ai/ui/ProviderAddressAdvisor.hpp>
#include <ai/ui/ProviderCatalogController.hpp>
#include <ai/ui/ProviderConnectionController.hpp>
#include <ai/ui/ProviderModelBrowser.hpp>
#include <ai/ui/RunController.hpp>
#include <ai/ui/RunDraftController.hpp>
#include <ai/ui/SettingsController.hpp>
#include <ai/ui/WorkspaceContextController.hpp>

#include <QObject>
#include <QString>

#include <filesystem>
#include <memory>

// P2-2: only a pointer is held here, so the full definition is not needed by every file that includes this header (see ~BackendBridge).
class LocalRequestLimitController;
// R1-B/C 4b: heap-owned and forward-declared like the controller above (see ~BackendBridge).
class RoleLoopProbeController;

/**
 * Thin Qt adapter and the only root object injected into QML.
 *
 * BackendRuntime owns persistence, repositories, workers, and Application
 * Services. This class only resolves the desktop-specific data path, exposes
 * QObject controllers, and translates backend startup state to QString.
 */
class BackendBridge final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString status READ status CONSTANT)
    // The version the executable was built as ("1.0.0-rc.1"): what main() set with
    // QCoreApplication::setApplicationVersion(). Empty when nothing set it (tests, embedding), and QML then
    // says so instead of inventing a number.
    Q_PROPERTY(QString applicationVersion READ applicationVersion CONSTANT)
    Q_PROPERTY(QObject* projects READ projects CONSTANT)
    Q_PROPERTY(QObject* projectVerificationSetup READ projectVerificationSetup CONSTANT)
    Q_PROPERTY(QObject* projectOutputApprovals READ projectOutputApprovals CONSTANT)
    Q_PROPERTY(QObject* tasks READ tasks CONSTANT)
    Q_PROPERTY(QObject* runs READ runs CONSTANT)
    Q_PROPERTY(QObject* workspace READ workspace CONSTANT)
    Q_PROPERTY(QObject* providerCatalog READ providerCatalog CONSTANT)
    // L4-h C1: the immutable readiness of the runtime composition for local agent runs, read from the runtime (production config: false).
    Q_PROPERTY(bool agentAdmissionAvailable READ agentAdmissionAvailable CONSTANT)
    Q_PROPERTY(QObject* executionProfiles READ executionProfiles CONSTANT)
    Q_PROPERTY(QObject* runDrafts READ runDrafts CONSTANT)
    Q_PROPERTY(QObject* credentials READ credentials CONSTANT)
    // L1-5c: the connection check of a provider (always present, also when storage is unavailable; never created lazily).
    Q_PROPERTY(QObject* providerConnection READ providerConnection CONSTANT)
    // L1-6b: the read-only model browser of the connection check (always present, also when storage is unavailable; never created lazily).
    Q_PROPERTY(QObject* providerModels READ providerModels CONSTANT)
    // L1-6c: the stateless address hint of the provider form (always present, also when storage is unavailable; never created lazily).
    Q_PROPERTY(QObject* providerAddress READ providerAddress CONSTANT)
    // P2-2: the owner's control of the limit of simultaneous local requests (always present, also when storage is unavailable; never created lazily).
    Q_PROPERTY(QObject* localRequestLimits READ localRequestLimits CONSTANT)
    Q_PROPERTY(QObject* chats READ chats CONSTANT)
    Q_PROPERTY(QObject* executionAnalytics READ executionAnalytics CONSTANT)
    // A1-min: the project cost estimate (execution ledger + stored memory compactions). executionAnalytics stays as it was.
    Q_PROPERTY(QObject* projectCost READ projectCost CONSTANT)
    // B3-III: the read-only startup recovery report of the compaction intents (whole database, one moment).
    Q_PROPERTY(QObject* compactionRecovery READ compactionRecovery CONSTANT)
    Q_PROPERTY(QObject* comparisons READ comparisons CONSTANT)
    Q_PROPERTY(QObject* agentSessions READ agentSessions CONSTANT)
    Q_PROPERTY(QObject* manifest READ manifest CONSTANT)
    Q_PROPERTY(QObject* manualHandoff READ manualHandoff CONSTANT)
    Q_PROPERTY(QObject* outcomeBrief READ outcomeBrief CONSTANT)
    Q_PROPERTY(QObject* settings READ settings CONSTANT)
    Q_PROPERTY(QObject* projectMemory READ projectMemory CONSTANT)
    Q_PROPERTY(QObject* projectContext READ projectContext CONSTANT)
    Q_PROPERTY(QObject* promptWorkshop READ promptWorkshop CONSTANT)
    Q_PROPERTY(QObject* followUpPlan READ followUpPlan CONSTANT)

public:
    // Opens (or creates) the SQLite database at the default per-user
    // application data location. See resolveDatabasePath().
    explicit BackendBridge(QObject* parent = nullptr);
    // Opens (or creates) the SQLite database at an explicit path instead of
    // the default location. Tests use this so they read and write an
    // isolated, disposable database and never touch the real user's data.
    explicit BackendBridge(const QString& databasePathOverride, QObject* parent = nullptr);
    // TEST-ONLY composition: the same wiring, with a barrier the Mock workflow calls before every step
    // (ai::application::IMockWorkflowGate), so that a test can hold a Mock Run at a known step instead of racing its clock.
    // Nothing else of the runtime is configurable from here. `parent` is deliberately required, so that a call with two arguments
    // can only ever mean the constructor above; the constructors above pass no gate.
    BackendBridge(const QString& databasePathOverride,
        std::shared_ptr<ai::application::IMockWorkflowGate> mockWorkflowGate, QObject* parent);
    // TEST-ONLY composition (L1-5c): the same wiring, but the connection controller is built over `discoveryOverride` instead of the
    // runtime's own discovery port, so that a test can drive the REAL bridge (catalog/credential controllers, signals, shutdown)
    // with a controllable fake and without any network or OS credential store. It changes nothing else: the runtime, its factories,
    // its credential store and its catalog are untouched. The fake MUST outlive the bridge. No product code uses this constructor.
    BackendBridge(const QString& databasePathOverride, ai::application::IModelDiscovery& discoveryOverride, QObject* parent);
    // Out of line: it destroys a std::unique_ptr of a type that is only forward-declared here (P2-2). The destruction order is unchanged.
    ~BackendBridge() override;

    [[nodiscard]] QString status() const;
    [[nodiscard]] QString applicationVersion() const;
    [[nodiscard]] QObject* projects() noexcept;
    [[nodiscard]] QObject* projectVerificationSetup() noexcept;
    [[nodiscard]] QObject* projectOutputApprovals() noexcept;
    [[nodiscard]] QObject* tasks() noexcept;
    [[nodiscard]] QObject* runs() noexcept;
    [[nodiscard]] QObject* workspace() noexcept;
    [[nodiscard]] QObject* providerCatalog() noexcept;
    [[nodiscard]] QObject* executionProfiles() noexcept;
    [[nodiscard]] QObject* runDrafts() noexcept;
    [[nodiscard]] QObject* credentials() noexcept;
    [[nodiscard]] QObject* providerConnection() noexcept;
    [[nodiscard]] QObject* providerModels() noexcept;
    [[nodiscard]] QObject* providerAddress() noexcept;
    [[nodiscard]] QObject* localRequestLimits() noexcept;
    [[nodiscard]] QObject* chats() noexcept;
    [[nodiscard]] QObject* executionAnalytics() noexcept;
    [[nodiscard]] QObject* projectCost() noexcept;
    [[nodiscard]] QObject* compactionRecovery() noexcept;
    [[nodiscard]] QObject* comparisons() noexcept;
    [[nodiscard]] QObject* agentSessions() noexcept;
    [[nodiscard]] QObject* manifest() noexcept;
    [[nodiscard]] QObject* manualHandoff() noexcept;
    [[nodiscard]] QObject* outcomeBrief() noexcept;
    [[nodiscard]] QObject* settings() noexcept;
    [[nodiscard]] QObject* projectMemory() noexcept;
    [[nodiscard]] QObject* projectContext() noexcept;
    [[nodiscard]] QObject* promptWorkshop() noexcept;
    [[nodiscard]] QObject* followUpPlan() noexcept;

    // Typed accessors support C++ integration tests; QML uses the properties.
    [[nodiscard]] ProjectController& projectController() noexcept;
    [[nodiscard]] ProjectVerificationSetupController& projectVerificationSetupController() noexcept;
    [[nodiscard]] ProjectOutputApprovalController& projectOutputApprovalController() noexcept;
    [[nodiscard]] TaskController& taskController() noexcept;
    [[nodiscard]] RunController& runController() noexcept;
    [[nodiscard]] WorkspaceContextController& workspaceContextController() noexcept;
    [[nodiscard]] ProviderCatalogController& providerCatalogController() noexcept;
    [[nodiscard]] bool agentAdmissionAvailable() const noexcept;
    [[nodiscard]] ExecutionProfileController& executionProfileController() noexcept;
    [[nodiscard]] RunDraftController& runDraftController() noexcept;
    [[nodiscard]] CredentialController& credentialController() noexcept;
    [[nodiscard]] ProviderConnectionController& providerConnectionController() noexcept;
    [[nodiscard]] ProviderModelBrowser& providerModelBrowser() noexcept;
    [[nodiscard]] ProviderAddressAdvisor& providerAddressAdvisor() noexcept;
    // Needs <ai/ui/LocalRequestLimitController.hpp> in the caller (only a forward declaration is visible here).
    [[nodiscard]] LocalRequestLimitController& localRequestLimitController() noexcept;
    // Needs <ai/ui/RoleLoopProbeController.hpp> in the caller (only a forward declaration is visible here).
    [[nodiscard]] RoleLoopProbeController& roleLoopProbeController() noexcept;
    [[nodiscard]] ChatController& chatController() noexcept;
    [[nodiscard]] ExecutionAnalyticsController& executionAnalyticsController() noexcept;
    [[nodiscard]] ProjectCostController& projectCostController() noexcept;
    [[nodiscard]] ComparisonController& comparisonController() noexcept;
    [[nodiscard]] AgentSessionController& agentSessionController() noexcept;
    [[nodiscard]] ManifestController& manifestController() noexcept;
    [[nodiscard]] ManifestVerificationManualHandoffController& manualHandoffController() noexcept;
    [[nodiscard]] OutcomeBriefController& outcomeBriefController() noexcept;
    [[nodiscard]] SettingsController& settingsController() noexcept;
    [[nodiscard]] ProjectMemoryController& projectMemoryController() noexcept;
    [[nodiscard]] ProjectContextController& projectContextController() noexcept;
    [[nodiscard]] PromptWorkshopController& promptWorkshopController() noexcept;
    [[nodiscard]] FollowUpPlanController& followUpPlanController() noexcept;

    // False after a controlled storage-open/migration failure (see status()
    // for the reason). Not exposed to QML - only C++ tests need to assert
    // that persistence actually engaged rather than the safe-failure path.
    [[nodiscard]] bool storageAvailable() const noexcept;

private:
    // The one real constructor; `discoveryOverride` is null in every product composition.
    BackendBridge(const QString& databasePathOverride, std::shared_ptr<ai::application::IMockWorkflowGate> mockWorkflowGate,
        ai::application::IModelDiscovery* discoveryOverride, QObject* parent);

    [[nodiscard]] static std::filesystem::path resolveDatabasePath(const QString& databasePathOverride);

    // Runtime is declared before the controllers and therefore destroyed
    // after them. It owns every backend dependency the controllers reference,
    // including the worker thread and native SQLite persistence stack.
    ai::backend::BackendRuntime runtime_;
    SettingsController settingsController_;
    WorkspaceContextController workspaceContextController_;
    ProviderCatalogController providerCatalogController_;
    ExecutionProfileController executionProfileController_;
    RunDraftController runDraftController_;
    CredentialController credentialController_;
    ExecutionAnalyticsController executionAnalyticsController_;
    ComparisonController comparisonController_;
    AgentSessionController agentSessionController_;
    ManifestController manifestController_;
    // Heap-owned, unlike this class's other controller members: this
    // controller grew a whole second command surface (post-P4R.6 human
    // review/Apply hardening: reviewMembers/selectMember/
    // approveAndApplyMember/rejectMember, four additional held application-
    // service references) on top of its original Create/Reverify/Discard
    // shape - the same reasoning that already made
    // ProjectVerificationSetupController heap-owned in this class (see its
    // own member doc comment): BackendBridge is already a large, Windows-
    // stack-layout-sensitive object in several fixtures that construct it as
    // a plain stack-local variable.
    std::unique_ptr<ManifestVerificationManualHandoffController> manualHandoffController_;
    // Created before ChatController: it owns the in-memory reviewed snapshot that Chat may explicitly attach.
    std::unique_ptr<ProjectContextController> projectContextController_;
    ChatController chatController_;
    ProjectMemoryController projectMemoryController_;
    ProjectController projectController_;
    // Heap-owned, unlike this class's other controller members: BackendBridge
    // is already a large, Windows-stack-layout-sensitive object in several
    // fixtures that construct it as a plain stack-local variable (see
    // QtAdapterTests.cpp's own many `BackendBridge bridge(...)` locals, and
    // QML_PROJECT_CONTEXT.md's own account of the historical
    // stack-layout-sensitive destructor crash this exact pattern caused
    // before). Adding this controller as a plain stack-resident member
    // reproduced that crash (AIOrchestrator_QtAdapter_tests segfaulting
    // immediately on construction); a single pointer-sized member does not.
    std::unique_ptr<ProjectVerificationSetupController> projectVerificationSetupController_;
    // PC-3C: heap-owned like the controllers above (BackendBridge is stack-layout sensitive). Holds a reference to
    // the runtime's RunDraftPlanService only; declared after runtime_, so it is destroyed before it.
    std::unique_ptr<PromptWorkshopController> promptWorkshopController_;
    // PC-4D: heap-owned like the controllers above (BackendBridge is stack-layout sensitive). Holds a const reference to the
    // runtime's OutcomeBriefReadModelService only; declared after runtime_, so it is destroyed before it.
    std::unique_ptr<OutcomeBriefController> outcomeBriefController_;
    // PC-5D: heap-owned like the controllers above (BackendBridge is stack-layout sensitive). Holds the runtime's FollowUpPlanService
    // and FollowUpPlanReadModel only; declared after runtime_, so it is destroyed before it (and waits for a running call).
    std::unique_ptr<FollowUpPlanController> followUpPlanController_;
    // P3d: heap-owned like the controllers above (BackendBridge is stack-layout sensitive; this one holds a QFutureWatcher). Holds a
    // pointer to the runtime's approval service (null without durable storage: then it is unavailable); declared after runtime_, so it
    // is destroyed - and its worker stopped and awaited - before the service goes away.
    std::unique_ptr<ProjectOutputApprovalController> projectOutputApprovalController_;
    // A1-min: heap-owned like the controllers above (BackendBridge is stack-layout sensitive). Holds the runtime's
    // ProjectCostService and ProviderCatalogService only; declared after runtime_, so it is destroyed before them.
    std::unique_ptr<ProjectCostController> projectCostController_;
    // B3-III: heap-owned (BackendBridge is stack-size sensitive); holds a COPY of the startup report, no service and no port.
    std::unique_ptr<CompactionIntentRecoveryController> compactionIntentRecoveryController_;
    // L1-5c: heap-owned like the controllers above (BackendBridge is stack-layout sensitive). Holds NON-OWNING references to the
    // runtime's discovery port and catalog, declared after runtime_ (and after the catalog/credential controllers whose signals it
    // listens to), so it is destroyed - its timer stopped and its worker stopped and joined - before any of them.
    std::unique_ptr<ProviderConnectionController> providerConnectionController_;
    // L1-6b: heap-owned like the controller above. Holds NON-OWNING references to providerConnectionController_ and to the runtime's
    // catalog, owns no thread and no timer, and is declared after both, so it is destroyed before either of them.
    std::unique_ptr<ProviderModelBrowser> providerModelBrowser_;
    // L1-6c: heap-owned like the objects above. STATELESS: no dependency on any other member, no connect, no thread, no timer; declared
    // after the browser only to keep one fixed order. Created always (also when storage is unavailable).
    std::unique_ptr<ProviderAddressAdvisor> providerAddressAdvisor_;
    // P2-2: heap-owned like the objects above (BackendBridge is stack-layout sensitive). Holds NON-OWNING references to the runtime's
    // LocalRequestLimitService / ProviderCatalogService and a reader of the runtime's request queue; declared after runtime_, so it is
    // destroyed before them. No thread, no timer, no network. Always created (also when storage is unavailable).
    std::unique_ptr<LocalRequestLimitController> localRequestLimitController_;
    // R1-B/C 4b: heap-owned like the controllers above (BackendBridge is stack-layout sensitive). Holds NON-OWNING references to the runtime's
    // catalog and agent session factory and one worker; declared after runtime_ and the catalog, so it is destroyed - its tickets cancelled and
    // its one running call awaited - before either of them. A Run start cancels its checks (non-blocking).
    std::unique_ptr<RoleLoopProbeController> roleLoopProbeController_;
    TaskController taskController_;
    RunController runController_;
};
