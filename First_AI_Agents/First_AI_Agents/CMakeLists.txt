set(TARGET_NAME First_AI_Agents)

option(
    AI_ORCHESTRATOR_BUILD_RUNTIME
    "Build CLI, provider runtime, smoke tests, and backend tests"
    ON
)

# Persistence is independently switchable so the Qt UI can keep its existing
# standalone Core/Application build until the desktop composition step opts in.
option(
    AI_ORCHESTRATOR_BUILD_PERSISTENCE
    "Build SQLite repository adapters and persistence tests"
    ${AI_ORCHESTRATOR_BUILD_RUNTIME}
)

# Backend persistence/runtime tests belong to the Backend verification graph.
# A desktop source-level composition may consume the production libraries
# without rebuilding these Backend-only test executables inside the Qt build.
option(
    AI_ORCHESTRATOR_BUILD_PERSISTENCE_TESTS
    "Build Backend persistence and BackendRuntime test executables"
    ON
)

# The first integration step establishes reusable library boundaries without
# moving source files. AIOrchestrator_Core contains provider-neutral execution
# primitives. AIOrchestrator_Runtime temporarily collects the existing workflow,
# provider, HTTP, and storage implementations; later phases split it into the
# approved application and infrastructure targets.
set(CORE_SOURCES
    sourceFiles/agents/Agent.cpp
    sourceFiles/orchestration/Orchestrator.cpp
    sourceFiles/orchestration/ExecutionGraph.cpp
    # P2-1: the request queue of local generation requests (standard C++ over the HTTP port; no libcurl, no catalog)
    sourceFiles/http/RequestSlotRegistry.cpp
    sourceFiles/http/SlotGatedHttpClient.cpp
)

set(RUNTIME_SOURCES
    sourceFiles/providers/OpenAIProvider.cpp
    sourceFiles/providers/OpenAIResponseParser.cpp
    sourceFiles/providers/OpenAICompatibleChatProvider.cpp
    sourceFiles/providers/OpenAICompatibleChatResponseParser.cpp
    sourceFiles/providers/AnthropicProvider.cpp
    sourceFiles/providers/AnthropicResponseParser.cpp
    sourceFiles/providers/MockProvider.cpp
    sourceFiles/orchestration/Workflow.cpp
    sourceFiles/orchestration/ProjectContextBuilder.cpp
    sourceFiles/http/HttpClient.cpp
    sourceFiles/http/detail/CurlConnectPolicy.cpp
    sourceFiles/http/detail/CurlResponseReceiver.cpp
    sourceFiles/http/HttpRetryPolicy.cpp
    sourceFiles/http/HttpTimeout.cpp
    sourceFiles/storage/FileStorage.cpp
    sourceFiles/storage/Workspace.cpp
)

set(APPLICATION_SOURCES
    sourceFiles/application/settings/ApplicationSettingsTypes.cpp
    sourceFiles/application/settings/ApplicationSettingsService.cpp
    sourceFiles/application/ApplicationTypes.cpp
    sourceFiles/application/artifacts/ArtifactTypes.cpp
    sourceFiles/application/artifacts/ArtifactPathPolicy.cpp
    sourceFiles/application/artifacts/ArtifactService.cpp
    sourceFiles/application/execution/RunWarning.cpp
    sourceFiles/application/verification/VerificationScratchPolicy.cpp
    sourceFiles/application/verification/VerificationScratchService.cpp
    sourceFiles/application/verification/VerificationToolchain.cpp
    sourceFiles/application/verification/ProjectSetupReadiness.cpp
    sourceFiles/application/verification/ProjectReadinessService.cpp
    sourceFiles/application/execution/ExecutionAcceptanceContract.cpp
    sourceFiles/application/execution/ManifestJsonParsingSupport.cpp
    sourceFiles/application/execution/ExecutionManifestTypes.cpp
    sourceFiles/application/execution/ExecutionManifestParser.cpp
    sourceFiles/application/execution/ExecutionManifestDraftTypes.cpp
    sourceFiles/application/execution/ExecutionManifestDraftParser.cpp
    sourceFiles/application/execution/ExecutionManifestDraftCompiler.cpp
    sourceFiles/application/execution/ExecutionManifestDependencyGraph.cpp
    sourceFiles/application/execution/ExecutionManifestValidator.cpp
    sourceFiles/application/execution/ExecutionManifestService.cpp
    sourceFiles/application/execution/ExecutionManifestPlanner.cpp
    sourceFiles/application/execution/ExecutionManifestPlannerTurnBudget.cpp
    sourceFiles/application/execution/ExecutionManifestRepairControls.cpp
    sourceFiles/application/execution/ExecutionManifestExecutionCapacity.cpp
    sourceFiles/application/execution/ExecutionManifestScheduler.cpp
    sourceFiles/application/execution/ExecutionManifestExecutor.cpp
    sourceFiles/application/verification/ManifestVerificationRepairability.cpp
    sourceFiles/application/execution/ManifestWorkflowRunner.cpp
    sourceFiles/application/execution/ManifestWorkLedgerTypes.cpp
    sourceFiles/application/execution/ManifestWorkLedgerService.cpp
    sourceFiles/application/execution/ManifestInterruptedTaskReconciler.cpp
    sourceFiles/application/verification/ManifestVerificationContinuationTypes.cpp
    sourceFiles/application/inmemory/InMemoryManifestVerificationContinuationRepository.cpp
    sourceFiles/application/verification/ManifestVerificationContinuationService.cpp
    sourceFiles/application/verification/ManifestVerificationContinuationPreparationService.cpp
    sourceFiles/application/verification/ManifestVerificationContinuationReadModelService.cpp
    sourceFiles/application/verification/ManifestVerificationAttributionService.cpp
    sourceFiles/application/verification/ManifestVerificationLegacyBaselineNormalizationService.cpp
    sourceFiles/application/inmemory/InMemoryManifestVerificationBaselineNormalizationRepository.cpp
    sourceFiles/application/verification/ManifestVerificationManualHandoffTypes.cpp
    sourceFiles/application/inmemory/InMemoryManifestVerificationManualHandoffRepository.cpp
    sourceFiles/application/verification/ManifestVerificationManualHandoffService.cpp
    sourceFiles/application/verification/ManifestVerificationManualHandoffReadModelService.cpp
    sourceFiles/application/verification/ManifestVerificationContinuationRepairService.cpp
    sourceFiles/application/execution/RunWorkspaceScopeTypes.cpp
    sourceFiles/application/execution/RunWorkspaceScopeService.cpp
    sourceFiles/application/verification/VerificationEnvironmentSnapshotTypes.cpp
    sourceFiles/application/verification/VerificationEnvironmentDiscoveryService.cpp
    sourceFiles/application/verification/VerificationEnvironmentPresetSetupService.cpp
    sourceFiles/application/workspace/WorkspaceBaselineProvenance.cpp
    sourceFiles/application/inmemory/InMemoryExecutionManifestRepository.cpp
    sourceFiles/application/inmemory/InMemoryManifestTaskExecutionRepository.cpp
    sourceFiles/application/inmemory/InMemoryManifestWorkLedgerRepository.cpp
    sourceFiles/application/inmemory/InMemoryRunWorkspaceScopeRepository.cpp
    sourceFiles/application/inmemory/InMemoryVerificationEnvironmentRepository.cpp
    sourceFiles/application/execution/ExecutionManifestReadModelService.cpp
    sourceFiles/application/context/ContextSnapshot.cpp
    sourceFiles/application/Sha256.cpp
    sourceFiles/application/IdGenerator.cpp
    sourceFiles/application/inmemory/InMemoryRepositories.cpp
    sourceFiles/application/projects/ProjectService.cpp
    sourceFiles/application/projects/TaskService.cpp
    sourceFiles/application/execution/MockWorkflowRunner.cpp
    sourceFiles/application/execution/RunStageSettlement.cpp
    sourceFiles/application/text/DiagnosticText.cpp
    sourceFiles/application/execution/RunManager.cpp
    sourceFiles/application/execution/OrchestrationService.cpp
    sourceFiles/application/projects/WorkspaceContextService.cpp
    sourceFiles/application/catalog/ProviderCatalogTypes.cpp
    sourceFiles/application/catalog/ProviderCatalogService.cpp
    sourceFiles/application/catalog/AgentToolAdmission.cpp
    sourceFiles/application/agents/FailedProviderTurnSettlement.cpp
    sourceFiles/application/budget/ProviderExecutionBudget.cpp
    sourceFiles/application/budget/CostCalculation.cpp
    sourceFiles/application/budget/CacheDurationAccounting.cpp
    sourceFiles/application/budget/ProviderRequestQuote.cpp
    sourceFiles/application/catalog/ExecutionProfileTypes.cpp
    sourceFiles/application/catalog/ExecutionProfileService.cpp
    sourceFiles/application/planning/RunDraftService.cpp
    sourceFiles/application/execution/ExecutionAssignmentValidation.cpp
    sourceFiles/application/execution/WorkflowRouter.cpp
    sourceFiles/application/execution/ExecutionProfileWorkflowRunner.cpp
    sourceFiles/application/agents/AgentToolTurnLoopRunner.cpp
    sourceFiles/application/agents/AgentRequestSizeAdvisory.cpp
    sourceFiles/application/execution/ManifestWorkerNoChanges.cpp
    sourceFiles/application/verification/ManifestProposalOverlay.cpp
    sourceFiles/application/verification/ManifestProposalSetVerifier.cpp
    sourceFiles/application/verification/QmlLintDiagnosticPolicy.cpp
    sourceFiles/application/verification/ManifestVerificationEnvironmentPreflight.cpp
    sourceFiles/application/providers/CredentialManagementService.cpp
    sourceFiles/application/providers/ProviderEndpoint.cpp
    sourceFiles/application/providers/LocalRequestLimit.cpp
    sourceFiles/application/providers/LocalRequestLimitService.cpp
    sourceFiles/application/providers/ProviderConfigGate.cpp
    sourceFiles/application/providers/OpenAiModelListParser.cpp
    sourceFiles/application/providers/ProviderConfigSnapshot.cpp
    sourceFiles/application/providers/ModelDiscoveryReport.cpp
    # L1-5b: the safe projection of a discovery outcome and the Qt-free sequencer of connection checks.
    sourceFiles/application/providers/ModelDiscoveryView.cpp
    sourceFiles/application/providers/ConnectionCheckCoordinator.cpp
    # L1-6b: exact membership of a discovered model id in the provider catalog (pure, Qt-free).
    sourceFiles/application/providers/ModelMembership.cpp
    sourceFiles/application/conversations/ChatTypes.cpp
    sourceFiles/application/conversations/ChatContextAssembler.cpp
    sourceFiles/application/conversations/ChatProjectContext.cpp
    sourceFiles/application/context/RunContextAssembler.cpp
    sourceFiles/application/conversations/ProjectMemoryService.cpp
    sourceFiles/application/conversations/ProjectMemoryCompactionService.cpp
    sourceFiles/application/conversations/ProjectMemoryCompactionAccounting.cpp
    sourceFiles/application/conversations/ProjectMemoryCompactionIntentPolicy.cpp
    sourceFiles/application/conversations/ProjectMemoryCompactionIntentTracker.cpp
    sourceFiles/application/conversations/CompactionIntentRecovery.cpp
    sourceFiles/application/conversations/CompactionCoveragePolicy.cpp
    sourceFiles/application/conversations/CompactionIntentReadModelService.cpp
    sourceFiles/application/context/ProjectContextSnapshot.cpp
    sourceFiles/application/context/ProjectContextSnapshotService.cpp
    sourceFiles/application/execution/RunInterfaceContract.cpp
    sourceFiles/application/planning/NextRunPlan.cpp
    sourceFiles/application/planning/FollowUpPlan.cpp
    sourceFiles/application/planning/FollowUpComposerContext.cpp
    sourceFiles/application/planning/FollowUpComposerQuote.cpp
    sourceFiles/application/planning/FollowUpPlanAdvisories.cpp
    sourceFiles/application/planning/FollowUpPlanRequest.cpp
    sourceFiles/application/inmemory/InMemoryFollowUpPlanRepository.cpp
    sourceFiles/application/planning/FollowUpAdmission.cpp
    sourceFiles/application/planning/FollowUpPlanService.cpp
    sourceFiles/application/planning/FollowUpComposerProcessor.cpp
    sourceFiles/application/planning/FilesystemFollowUpFileLoader.cpp
    sourceFiles/application/planning/FollowUpSourceReader.cpp
    sourceFiles/application/planning/FollowUpPlanReadModel.cpp
    sourceFiles/application/planning/OutcomeBrief.cpp
    sourceFiles/application/planning/OutcomeBriefRepository.cpp
    sourceFiles/application/inmemory/InMemoryOutcomeBriefRepository.cpp
    sourceFiles/application/planning/OutcomeBriefSources.cpp
    sourceFiles/application/planning/OutcomeBriefReconciler.cpp
    sourceFiles/application/planning/OutcomeBriefReadModelService.cpp
    sourceFiles/application/planning/RunDraftGroup.cpp
    sourceFiles/application/planning/RunDraftPlanService.cpp
    sourceFiles/application/proposals/ChangeProposalTypes.cpp
    sourceFiles/application/proposals/ProposalReviewService.cpp
    sourceFiles/application/verification/ManifestProposalContentHash.cpp
    sourceFiles/application/verification/ManifestVerificationManualHandoffApplyAuthority.cpp
    sourceFiles/application/verification/ManifestApplyVerificationGate.cpp
    sourceFiles/application/verification/ManifestMandatoryVerificationPolicy.cpp
    sourceFiles/application/execution/ManifestRouting.cpp
    sourceFiles/application/execution/TaskRouteResolver.cpp
    sourceFiles/application/execution/ExecutionOutputLimits.cpp
    sourceFiles/application/providers/RoleLoopProbeScenario.cpp
    sourceFiles/application/providers/RoleLoopProbeCoordinator.cpp
    sourceFiles/application/providers/RoleLoopProbeDeadline.cpp
    sourceFiles/application/providers/RoleLoopProbeRunner.cpp
    sourceFiles/application/providers/RoleLoopProbeService.cpp
    sourceFiles/application/providers/RoleLoopProbeStore.cpp
    sourceFiles/application/execution/LegacyRosterAdapter.cpp
    sourceFiles/application/execution/LegacyConversionRecord.cpp
    sourceFiles/application/execution/ManifestMemberUsage.cpp
    sourceFiles/application/verification/ManifestVerificationProfileBinder.cpp
    sourceFiles/application/verification/VerificationBootstrapTypes.cpp
    sourceFiles/application/inmemory/InMemoryVerificationBootstrapRepository.cpp
    sourceFiles/application/verification/ManifestBootstrapValidator.cpp
    sourceFiles/application/verification/VerificationBootstrapRetryService.cpp
    sourceFiles/application/proposals/ChangeSetApplyService.cpp
    sourceFiles/application/proposals/ProposedChangeSetParser.cpp
    sourceFiles/application/proposals/ChangeProposalValidator.cpp
    sourceFiles/application/execution/RunPathClaimRegistry.cpp
    sourceFiles/application/proposals/ChangeProposalService.cpp
    sourceFiles/application/workspace/WorkspaceReadPolicy.cpp
    sourceFiles/application/workspace/RecordedWorkspaceExclusions.cpp
    sourceFiles/application/workspace/OutputDirectoryInspector.cpp
    sourceFiles/application/workspace/ProjectOutputApprovalService.cpp
    sourceFiles/application/verification/RecordedBaselinePolicy.cpp
    sourceFiles/application/workspace/WorkspacePathGuard.cpp
    sourceFiles/application/workspace/ToolRegistry.cpp
    sourceFiles/application/workspace/FilesystemWorkspaceToolExecutor.cpp
    sourceFiles/application/agents/AgentToolExecutionService.cpp
    sourceFiles/application/agents/AgentToolReadModelService.cpp
    sourceFiles/application/conversations/ChatService.cpp
    sourceFiles/application/agents/ModelExecutionTypes.cpp
    sourceFiles/application/inmemory/InMemoryModelExecutionRepository.cpp
    sourceFiles/application/agents/ModelExecutionService.cpp
    sourceFiles/application/analytics/ExecutionAnalyticsService.cpp
    sourceFiles/application/analytics/ProjectCostComposition.cpp
    sourceFiles/application/analytics/ProjectCostService.cpp
    sourceFiles/application/comparison/ComparisonTypes.cpp
    sourceFiles/application/inmemory/InMemoryComparisonSessionRepository.cpp
    sourceFiles/application/comparison/ComparisonService.cpp
    sourceFiles/application/comparison/ComparisonReadModelService.cpp
    sourceFiles/application/comparison/ComparisonQualityEvaluator.cpp
    sourceFiles/application/comparison/ComparisonExecutionManager.cpp
    sourceFiles/application/analytics/ReleaseEvaluationService.cpp
)

function(ai_orchestrator_configure_target target_name)
    set_target_properties(${target_name}
        PROPERTIES
            CXX_EXTENSIONS OFF
            # A parent Qt project enables AUTOMOC globally. Explicitly keep
            # every Backend target free of Qt code generation when it is
            # consumed through add_subdirectory by the desktop composition.
            AUTOMOC OFF
            AUTOUIC OFF
            AUTORCC OFF
    )

    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4)
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

add_library(AIOrchestrator_Core STATIC
    ${CORE_SOURCES}
)
add_library(AIOrchestrator::Core ALIAS AIOrchestrator_Core)

target_include_directories(AIOrchestrator_Core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/includes
)
target_compile_features(AIOrchestrator_Core PUBLIC cxx_std_20)
ai_orchestrator_configure_target(AIOrchestrator_Core)

add_library(AIOrchestrator_Application STATIC
    ${APPLICATION_SOURCES}
)
add_library(AIOrchestrator::Application ALIAS AIOrchestrator_Application)

target_include_directories(AIOrchestrator_Application
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/includes
)
target_compile_features(AIOrchestrator_Application PUBLIC cxx_std_20)
target_link_libraries(AIOrchestrator_Application PUBLIC AIOrchestrator::Core)
ai_orchestrator_configure_target(AIOrchestrator_Application)

add_executable(ExecutionManifest_tests
    tests/Unit/ExecutionManifestTests.cpp
)
target_compile_features(ExecutionManifest_tests PRIVATE cxx_std_20)
target_link_libraries(ExecutionManifest_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ExecutionManifest_tests)
add_test(NAME ExecutionManifest_tests COMMAND ExecutionManifest_tests)

add_executable(ExecutionManifestPlanner_tests
    tests/Unit/ExecutionManifestPlannerTests.cpp
)
target_compile_features(ExecutionManifestPlanner_tests PRIVATE cxx_std_20)
target_link_libraries(ExecutionManifestPlanner_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ExecutionManifestPlanner_tests)
add_test(NAME ExecutionManifestPlanner_tests COMMAND ExecutionManifestPlanner_tests)

add_executable(ProjectContextSnapshot_tests
    tests/Unit/ProjectContextSnapshotTests.cpp
)
target_compile_features(ProjectContextSnapshot_tests PRIVATE cxx_std_20)
target_link_libraries(ProjectContextSnapshot_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ProjectContextSnapshot_tests)
add_test(NAME ProjectContextSnapshot_tests COMMAND ProjectContextSnapshot_tests)

add_executable(ChatProjectContext_tests
    tests/Unit/ChatProjectContextTests.cpp
)
target_compile_features(ChatProjectContext_tests PRIVATE cxx_std_20)
target_link_libraries(ChatProjectContext_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ChatProjectContext_tests)
add_test(NAME ChatProjectContext_tests COMMAND ChatProjectContext_tests)

add_executable(ProjectContextSnapshotService_tests
    tests/Unit/ProjectContextSnapshotServiceTests.cpp
)
target_compile_features(ProjectContextSnapshotService_tests PRIVATE cxx_std_20)
target_link_libraries(ProjectContextSnapshotService_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ProjectContextSnapshotService_tests)
add_test(NAME ProjectContextSnapshotService_tests COMMAND ProjectContextSnapshotService_tests)

add_executable(RunInterfaceContract_tests
    tests/Unit/RunInterfaceContractTests.cpp
)
target_compile_features(RunInterfaceContract_tests PRIVATE cxx_std_20)
target_link_libraries(RunInterfaceContract_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(RunInterfaceContract_tests)
add_test(NAME RunInterfaceContract_tests COMMAND RunInterfaceContract_tests)

add_executable(NextRunPlan_tests
    tests/Unit/NextRunPlanTests.cpp
)
target_compile_features(NextRunPlan_tests PRIVATE cxx_std_20)
target_link_libraries(NextRunPlan_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(NextRunPlan_tests)
add_test(NAME NextRunPlan_tests COMMAND NextRunPlan_tests)

add_executable(FollowUpPlan_tests
    tests/Unit/FollowUpPlanTests.cpp
)
target_compile_features(FollowUpPlan_tests PRIVATE cxx_std_20)
target_link_libraries(FollowUpPlan_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FollowUpPlan_tests)
add_test(NAME FollowUpPlan_tests COMMAND FollowUpPlan_tests)

add_executable(FollowUpComposerContext_tests
    tests/Unit/FollowUpComposerContextTests.cpp
)
target_compile_features(FollowUpComposerContext_tests PRIVATE cxx_std_20)
target_link_libraries(FollowUpComposerContext_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FollowUpComposerContext_tests)
add_test(NAME FollowUpComposerContext_tests COMMAND FollowUpComposerContext_tests)

add_executable(FollowUpComposerQuote_tests
    tests/Unit/FollowUpComposerQuoteTests.cpp
)
target_compile_features(FollowUpComposerQuote_tests PRIVATE cxx_std_20)
target_link_libraries(FollowUpComposerQuote_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FollowUpComposerQuote_tests)
add_test(NAME FollowUpComposerQuote_tests COMMAND FollowUpComposerQuote_tests)

add_executable(ProviderEndpoint_tests
    tests/Unit/ProviderEndpointTests.cpp
)
target_compile_features(ProviderEndpoint_tests PRIVATE cxx_std_20)
target_link_libraries(ProviderEndpoint_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ProviderEndpoint_tests)
add_test(NAME ProviderEndpoint_tests COMMAND ProviderEndpoint_tests)

# L1-3a: the (epoch, mutating) change-detection gate of design section 3.5. Application-only; not wired into any service yet.
add_executable(ProviderConfigGate_tests
    tests/Unit/ProviderConfigGateTests.cpp
)
target_compile_features(ProviderConfigGate_tests PRIVATE cxx_std_20)
target_link_libraries(ProviderConfigGate_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ProviderConfigGate_tests)
add_test(NAME ProviderConfigGate_tests COMMAND ProviderConfigGate_tests)
set_tests_properties(ProviderConfigGate_tests PROPERTIES TIMEOUT 120)

# L1-5b: the pure safe projection of a model-discovery outcome. Application-only.
add_executable(ModelDiscoveryView_tests
    tests/Unit/ModelDiscoveryViewTests.cpp
)
target_compile_features(ModelDiscoveryView_tests PRIVATE cxx_std_20)
target_link_libraries(ModelDiscoveryView_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ModelDiscoveryView_tests)
add_test(NAME ModelDiscoveryView_tests COMMAND ModelDiscoveryView_tests)
set_tests_properties(ModelDiscoveryView_tests PROPERTIES TIMEOUT 120)

# L1-5b: the Qt-free connection-check sequencer against a fake port, the real catalog service over in-memory repositories, a
# manual owner dispatcher and an event log. Application-only: no runtime, no database, no network, no Qt.
add_executable(ConnectionCheckCoordinator_tests
    tests/Unit/ConnectionCheckCoordinatorTests.cpp
)
target_compile_features(ConnectionCheckCoordinator_tests PRIVATE cxx_std_20)
target_link_libraries(ConnectionCheckCoordinator_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ConnectionCheckCoordinator_tests)
add_test(NAME ConnectionCheckCoordinator_tests COMMAND ConnectionCheckCoordinator_tests)
set_tests_properties(ConnectionCheckCoordinator_tests PROPERTIES TIMEOUT 120)

# L1-6b: the pure exact membership of discovered model ids in the provider catalog. Application-only: no Qt, no I/O.
add_executable(ModelMembership_tests
    tests/Unit/ModelMembershipTests.cpp
)
target_compile_features(ModelMembership_tests PRIVATE cxx_std_20)
target_link_libraries(ModelMembership_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ModelMembership_tests)
add_test(NAME ModelMembership_tests COMMAND ModelMembership_tests)
set_tests_properties(ModelMembership_tests PROPERTIES TIMEOUT 120)

# L1-4a: pure OpenAI-style model-list parser (design section 3.4 levels 1-3, completeness P1-P7, modelPresence).
# Application-only: no transport, no keys, no gate, no Qt.
add_executable(OpenAiModelListParser_tests
    tests/Unit/OpenAiModelListParserTests.cpp
)
target_compile_features(OpenAiModelListParser_tests PRIVATE cxx_std_20)
target_link_libraries(OpenAiModelListParser_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(OpenAiModelListParser_tests)
add_test(NAME OpenAiModelListParser_tests COMMAND OpenAiModelListParser_tests)
set_tests_properties(OpenAiModelListParser_tests PROPERTIES TIMEOUT 120)

# L1-3b: catalog/credential services with the one configuration gate, address rules, setCredentialReference, legacy address bytes.
# Application-only with fake repositories and a fake credential store (no Qt, HTTP, SQL or OS keychain).
add_executable(ProviderCatalogMutation_tests
    tests/Unit/ProviderCatalogMutationTests.cpp
)
target_compile_features(ProviderCatalogMutation_tests PRIVATE cxx_std_20)
target_link_libraries(ProviderCatalogMutation_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ProviderCatalogMutation_tests)
add_test(NAME ProviderCatalogMutation_tests COMMAND ProviderCatalogMutation_tests)
set_tests_properties(ProviderCatalogMutation_tests PROPERTIES TIMEOUT 120)

# L2-1: the owner's price declaration ("free") over the ten rates: cost calculation, catalog service single owner, in-memory port
# interleavings, durable ledger marker, analytics history in both directions, Comparison snapshot boundary and the unchanged Follow-up
# refusal. Application-only with in-memory repositories and scripted fake clients (no Qt, HTTP, SQL, owner database or live provider).
add_executable(PriceDeclaration_tests
    tests/Unit/PriceDeclarationTests.cpp
)
target_compile_features(PriceDeclaration_tests PRIVATE cxx_std_20)
target_link_libraries(PriceDeclaration_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(PriceDeclaration_tests)
add_test(NAME PriceDeclaration_tests COMMAND PriceDeclaration_tests)
set_tests_properties(PriceDeclaration_tests PROPERTIES TIMEOUT 120)

# L4-h A1: the per-model agent-tool admission as PURE policy (token v1 golden bytes, decision states, A->B->A) and the catalog service
# command on an honest in-memory catalog. Application-only (no Qt, HTTP or SQL).
add_executable(AgentToolAdmission_tests
    tests/Unit/AgentToolAdmissionTests.cpp
)
target_compile_features(AgentToolAdmission_tests PRIVATE cxx_std_20)
target_link_libraries(AgentToolAdmission_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(AgentToolAdmission_tests)
add_test(NAME AgentToolAdmission_tests COMMAND AgentToolAdmission_tests)
set_tests_properties(AgentToolAdmission_tests PROPERTIES TIMEOUT 120)

# L4-h B1: the settlement of a provider turn that was admitted, handed to a session and failed - known usage counted once, an unknown one
# recorded as a gap, a provably unsent one only releasing its slot - over the real shared budget guard and a scripted session.
# Application-only (no Qt, HTTP or SQL).
add_executable(FailedProviderTurnSettlement_tests
    tests/Unit/FailedProviderTurnSettlementTests.cpp
)
target_compile_features(FailedProviderTurnSettlement_tests PRIVATE cxx_std_20)
target_link_libraries(FailedProviderTurnSettlement_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FailedProviderTurnSettlement_tests)
add_test(NAME FailedProviderTurnSettlement_tests COMMAND FailedProviderTurnSettlement_tests)
set_tests_properties(FailedProviderTurnSettlement_tests PROPERTIES TIMEOUT 120)

add_executable(FollowUpPlanRequest_tests
    tests/Unit/FollowUpPlanRequestTests.cpp
)
target_compile_features(FollowUpPlanRequest_tests PRIVATE cxx_std_20)
target_link_libraries(FollowUpPlanRequest_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FollowUpPlanRequest_tests)
add_test(NAME FollowUpPlanRequest_tests COMMAND FollowUpPlanRequest_tests)

add_executable(FollowUpPlanRequestRepository_tests
    tests/Unit/FollowUpPlanRequestRepositoryInMemoryTests.cpp
)
target_compile_features(FollowUpPlanRequestRepository_tests PRIVATE cxx_std_20)
target_link_libraries(FollowUpPlanRequestRepository_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FollowUpPlanRequestRepository_tests)
add_test(NAME FollowUpPlanRequestRepository_tests COMMAND FollowUpPlanRequestRepository_tests)

add_executable(FollowUpPlanService_tests
    tests/Unit/FollowUpPlanServiceTests.cpp
)
target_compile_features(FollowUpPlanService_tests PRIVATE cxx_std_20)
target_compile_definitions(FollowUpPlanService_tests PRIVATE FOLLOW_UP_SERVICE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(FollowUpPlanService_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FollowUpPlanService_tests)
add_test(NAME FollowUpPlanService_tests COMMAND FollowUpPlanService_tests)

add_executable(FollowUpSourceReader_tests
    tests/Unit/FollowUpSourceReaderTests.cpp
)
target_compile_features(FollowUpSourceReader_tests PRIVATE cxx_std_20)
target_link_libraries(FollowUpSourceReader_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FollowUpSourceReader_tests)
add_test(NAME FollowUpSourceReader_tests COMMAND FollowUpSourceReader_tests)

add_executable(FollowUpPlanReadModel_tests
    tests/Unit/FollowUpPlanReadModelTests.cpp
)
target_compile_features(FollowUpPlanReadModel_tests PRIVATE cxx_std_20)
target_link_libraries(FollowUpPlanReadModel_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FollowUpPlanReadModel_tests)
add_test(NAME FollowUpPlanReadModel_tests COMMAND FollowUpPlanReadModel_tests)

add_executable(FollowUpPlanAdvisories_tests
    tests/Unit/FollowUpPlanAdvisoriesTests.cpp
)
target_compile_features(FollowUpPlanAdvisories_tests PRIVATE cxx_std_20)
target_link_libraries(FollowUpPlanAdvisories_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(FollowUpPlanAdvisories_tests)
add_test(NAME FollowUpPlanAdvisories_tests COMMAND FollowUpPlanAdvisories_tests)

add_executable(OutcomeBrief_tests
    tests/Unit/OutcomeBriefTests.cpp
)
target_compile_features(OutcomeBrief_tests PRIVATE cxx_std_20)
target_link_libraries(OutcomeBrief_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(OutcomeBrief_tests)
add_test(NAME OutcomeBrief_tests COMMAND OutcomeBrief_tests)

add_executable(CacheDurationAccounting_tests
    tests/Unit/CacheDurationAccountingTests.cpp
)
target_compile_features(CacheDurationAccounting_tests PRIVATE cxx_std_20)
target_link_libraries(CacheDurationAccounting_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(CacheDurationAccounting_tests)
add_test(NAME CacheDurationAccounting_tests COMMAND CacheDurationAccounting_tests)

add_executable(ProviderRequestQuote_tests
    tests/Unit/ProviderRequestQuoteTests.cpp
)
target_compile_features(ProviderRequestQuote_tests PRIVATE cxx_std_20)
target_link_libraries(ProviderRequestQuote_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ProviderRequestQuote_tests)
add_test(NAME ProviderRequestQuote_tests COMMAND ProviderRequestQuote_tests)

add_executable(OutcomeBriefRepository_tests
    tests/Unit/OutcomeBriefRepositoryInMemoryTests.cpp
)
target_compile_features(OutcomeBriefRepository_tests PRIVATE cxx_std_20)
target_link_libraries(OutcomeBriefRepository_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(OutcomeBriefRepository_tests)
add_test(NAME OutcomeBriefRepository_tests COMMAND OutcomeBriefRepository_tests)

add_executable(OutcomeBriefReconciler_tests
    tests/Unit/OutcomeBriefReconcilerTests.cpp
)
target_compile_features(OutcomeBriefReconciler_tests PRIVATE cxx_std_20)
target_link_libraries(OutcomeBriefReconciler_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(OutcomeBriefReconciler_tests)
add_test(NAME OutcomeBriefReconciler_tests COMMAND OutcomeBriefReconciler_tests)

add_executable(OutcomeBriefReadModel_tests
    tests/Unit/OutcomeBriefReadModelTests.cpp
)
target_compile_features(OutcomeBriefReadModel_tests PRIVATE cxx_std_20)
target_link_libraries(OutcomeBriefReadModel_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(OutcomeBriefReadModel_tests)
add_test(NAME OutcomeBriefReadModel_tests COMMAND OutcomeBriefReadModel_tests)

add_executable(MockWorkflowRunner_tests
    tests/Unit/MockWorkflowRunnerTests.cpp
)
target_compile_features(MockWorkflowRunner_tests PRIVATE cxx_std_20)
target_link_libraries(MockWorkflowRunner_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(MockWorkflowRunner_tests)
add_test(NAME MockWorkflowRunner_tests COMMAND MockWorkflowRunner_tests)

add_executable(RunDraftGroup_tests
    tests/Unit/RunDraftGroupTests.cpp
)
target_compile_features(RunDraftGroup_tests PRIVATE cxx_std_20)
target_link_libraries(RunDraftGroup_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(RunDraftGroup_tests)
add_test(NAME RunDraftGroup_tests COMMAND RunDraftGroup_tests)

add_executable(RunDraftPlanService_tests
    tests/Unit/RunDraftPlanServiceTests.cpp
)
target_compile_features(RunDraftPlanService_tests PRIVATE cxx_std_20)
target_link_libraries(RunDraftPlanService_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(RunDraftPlanService_tests)
add_test(NAME RunDraftPlanService_tests COMMAND RunDraftPlanService_tests)

add_executable(ExecutionManifestDraft_tests
    tests/Unit/ExecutionManifestDraftParserTests.cpp
)
target_compile_features(ExecutionManifestDraft_tests PRIVATE cxx_std_20)
target_link_libraries(ExecutionManifestDraft_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ExecutionManifestDraft_tests)
add_test(NAME ExecutionManifestDraft_tests COMMAND ExecutionManifestDraft_tests)

add_executable(ExecutionManifestDraftCompiler_tests
    tests/Unit/ExecutionManifestDraftCompilerTests.cpp
)
target_compile_features(ExecutionManifestDraftCompiler_tests PRIVATE cxx_std_20)
target_link_libraries(ExecutionManifestDraftCompiler_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ExecutionManifestDraftCompiler_tests)
add_test(NAME ExecutionManifestDraftCompiler_tests COMMAND ExecutionManifestDraftCompiler_tests)

add_executable(ExecutionManifestExecutor_tests
    tests/Unit/ExecutionManifestExecutorTests.cpp
)
target_compile_features(ExecutionManifestExecutor_tests PRIVATE cxx_std_20)
target_link_libraries(ExecutionManifestExecutor_tests PRIVATE AIOrchestrator::Application AIOrchestrator::Persistence)
ai_orchestrator_configure_target(ExecutionManifestExecutor_tests)
add_test(NAME ExecutionManifestExecutor_tests COMMAND ExecutionManifestExecutor_tests)

add_executable(ManifestProposalVerification_tests
    tests/Unit/ManifestProposalVerificationTests.cpp
)
target_compile_features(ManifestProposalVerification_tests PRIVATE cxx_std_20)
target_link_libraries(ManifestProposalVerification_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ManifestProposalVerification_tests)
add_test(NAME ManifestProposalVerification_tests COMMAND ManifestProposalVerification_tests)

# AG-18.3 hardening (blocker 3): a real, temporary, minimal CMake project
# fixture - no scripted/fake command runner - proving candidate-side target
# discovery against actual `cmake --preset`/`--target help` output. Kept as
# its own executable/CTest target (like ManifestProposalVerification_tests
# above) so it can be run and reported separately per the verification
# protocol.
add_executable(VerificationEnvironmentCandidateDiscovery_tests
    tests/Unit/VerificationEnvironmentCandidateDiscoveryTests.cpp
)
target_compile_features(VerificationEnvironmentCandidateDiscovery_tests PRIVATE cxx_std_20)
target_link_libraries(VerificationEnvironmentCandidateDiscovery_tests PRIVATE AIOrchestrator::Application)
target_compile_definitions(VerificationEnvironmentCandidateDiscovery_tests PRIVATE
    AI_TEST_CMAKE_MAKE_PROGRAM="${CMAKE_MAKE_PROGRAM}"
)
ai_orchestrator_configure_target(VerificationEnvironmentCandidateDiscovery_tests)
add_test(NAME VerificationEnvironmentCandidateDiscovery_tests
    COMMAND VerificationEnvironmentCandidateDiscovery_tests)

add_executable(WorkspaceBaselineProvenance_tests
    tests/Unit/WorkspaceBaselineProvenanceTests.cpp
)
target_compile_features(WorkspaceBaselineProvenance_tests PRIVATE cxx_std_20)
target_link_libraries(WorkspaceBaselineProvenance_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(WorkspaceBaselineProvenance_tests)
add_test(NAME WorkspaceBaselineProvenance_tests COMMAND WorkspaceBaselineProvenance_tests)

add_executable(ManifestWorkflowRunner_tests
    tests/Unit/ManifestWorkflowRunnerTests.cpp
)
target_compile_features(ManifestWorkflowRunner_tests PRIVATE cxx_std_20)
target_link_libraries(ManifestWorkflowRunner_tests PRIVATE AIOrchestrator::Application AIOrchestrator::Persistence)
ai_orchestrator_configure_target(ManifestWorkflowRunner_tests)
add_test(NAME ManifestWorkflowRunner_tests COMMAND ManifestWorkflowRunner_tests)

add_executable(ReleaseEvaluationService_tests
    tests/Unit/ReleaseEvaluationServiceTests.cpp
)
target_compile_features(ReleaseEvaluationService_tests PRIVATE cxx_std_20)
target_link_libraries(ReleaseEvaluationService_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ReleaseEvaluationService_tests)
add_test(NAME ReleaseEvaluationService_tests COMMAND ReleaseEvaluationService_tests)

add_executable(WorkspaceToolFoundation_tests
    tests/Unit/WorkspaceToolFoundationTestMain.cpp
)
target_compile_features(WorkspaceToolFoundation_tests PRIVATE cxx_std_20)
target_link_libraries(WorkspaceToolFoundation_tests
    PRIVATE
        AIOrchestrator::Application
)
ai_orchestrator_configure_target(WorkspaceToolFoundation_tests)
add_test(NAME WorkspaceToolFoundation_tests COMMAND WorkspaceToolFoundation_tests)

# Per-tool + adversarial coverage for FilesystemWorkspaceToolExecutor
# (path safety, content policies, secret-scan precision). This suite existed
# in tests/Unit/ but was never wired into the build - added 2026-07-24 so it
# actually runs under CTest.
add_executable(FilesystemWorkspaceExecutor_tests
    tests/Unit/FilesystemWorkspaceExecutorTestMain.cpp
    tests/Unit/FilesystemWorkspaceExecutorTests.cpp
)
target_compile_features(FilesystemWorkspaceExecutor_tests PRIVATE cxx_std_20)
target_link_libraries(FilesystemWorkspaceExecutor_tests
    PRIVATE
        AIOrchestrator::Application
)
ai_orchestrator_configure_target(FilesystemWorkspaceExecutor_tests)
add_test(NAME FilesystemWorkspaceExecutor_tests COMMAND FilesystemWorkspaceExecutor_tests)

# Provider-neutral agent-session contract tests.
# Links only AIOrchestrator::Application: no CURL, no SQLite, no Qt.
# The ScriptedProviderAgentSession fake and all test logic live in the
# test source files; no new production .cpp is required.
add_executable(ProviderAgentSession_contract_tests
    tests/Unit/ProviderAgentSessionTestMain.cpp
    tests/Unit/ProviderAgentSessionContractTests.cpp
)
target_compile_features(ProviderAgentSession_contract_tests PRIVATE cxx_std_20)
target_link_libraries(ProviderAgentSession_contract_tests
    PRIVATE
        AIOrchestrator::Application
)
ai_orchestrator_configure_target(ProviderAgentSession_contract_tests)
add_test(NAME ProviderAgentSession_contract_tests COMMAND ProviderAgentSession_contract_tests)

# Read-only workspace path guard tests.
# Covers lexical + OS-level canonical containment + Windows reparse-point checks.
# Links only AIOrchestrator::Application: no CURL, no SQLite, no Qt.
add_executable(WorkspacePathGuard_tests
    tests/Unit/WorkspacePathGuardTestMain.cpp
    tests/Unit/WorkspacePathGuardTests.cpp
)
target_compile_features(WorkspacePathGuard_tests PRIVATE cxx_std_20)
target_link_libraries(WorkspacePathGuard_tests
    PRIVATE
        AIOrchestrator::Application
)
ai_orchestrator_configure_target(WorkspacePathGuard_tests)
add_test(NAME WorkspacePathGuard_tests COMMAND WorkspacePathGuard_tests)

if(AI_ORCHESTRATOR_BUILD_PERSISTENCE)

# Native SQLite only. This backend must build and link without the Qt SDK; an
# earlier revision of this target linked Qt6::Sql to work around a UI build
# problem, which made First_AI_Agents depend on Qt to compile at all. That was
# reverted: Persistence talks to sqlite3 directly (see
# sourceFiles/infrastructure/sqlite/), and only the desktop UI project (a
# separate, Qt-based CMake project) is responsible for deploying a native sqlite3 runtime beside itself if needed.
# This lookup is owned by the Backend subproject. It is required both when the
# Backend is configured alone and when it is embedded into the Qt desktop.
#
# Windows resolves it through the vcpkg unofficial-sqlite3 CONFIG package (see
# the manifest in this directory). Every other platform (macOS/Linux) falls
# back to CMake's built-in FindSQLite3 module against a system/Homebrew
# sqlite3 development package. AIOrchestrator_Sqlite3_Target abstracts the two
# different imported-target names for the rest of this file.
if(WIN32)
    find_package(unofficial-sqlite3 CONFIG REQUIRED)

    # Fail next to dependency discovery with an actionable diagnostic instead of
    # deferring an undefined imported-target error to target_link_libraries below.
    if(NOT TARGET unofficial::sqlite3::sqlite3)
        message(FATAL_ERROR
            "The sqlite3 package was found without the expected "
            "unofficial::sqlite3::sqlite3 imported target. Configure with the "
            "Backend vcpkg toolchain and manifest."
        )
    endif()

    set(AIOrchestrator_Sqlite3_Target unofficial::sqlite3::sqlite3)
else()
    # 3.44.0 is the minimum: the connection health uses sqlite3_set_clientdata, which does not exist before it. (On Windows the
    # vcpkg package is not pinned to one version; SqliteConnectionHealth.hpp has a static_assert on SQLITE_VERSION_NUMBER that
    # stops any platform's build against an older header with an explicit message.)
    find_package(SQLite3 3.44.0 REQUIRED)

    # CMake's FindSQLite3 has been transitioning its imported-target name from
    # the deprecated SQLite::SQLite3 to SQLite3::SQLite3; prefer the new name
    # when the running CMake defines it so configure stays warning-free, and
    # fall back for older CMake versions that only define the old one.
    if(TARGET SQLite3::SQLite3)
        set(AIOrchestrator_Sqlite3_Target SQLite3::SQLite3)
    elseif(TARGET SQLite::SQLite3)
        set(AIOrchestrator_Sqlite3_Target SQLite::SQLite3)
    else()
        message(FATAL_ERROR
            "The SQLite3 development package was not found. On macOS install "
            "it with Homebrew: brew install sqlite3"
        )
    endif()
endif()

add_library(AIOrchestrator_Persistence STATIC
    sourceFiles/infrastructure/sqlite/SqliteDatabase.cpp
    sourceFiles/infrastructure/sqlite/SqliteSchema.cpp
    sourceFiles/infrastructure/sqlite/SqlitePreMigrationBackup.cpp
    sourceFiles/infrastructure/sqlite/SqlitePrimitives.cpp
    sourceFiles/infrastructure/sqlite/SqliteConnectionHealth.cpp
    sourceFiles/infrastructure/sqlite/SqliteTransactionScope.cpp
    sourceFiles/infrastructure/sqlite/catalog/SqliteExecutionProfileRepository.cpp
    sourceFiles/infrastructure/sqlite/catalog/SqliteModelRepository.cpp
    sourceFiles/infrastructure/sqlite/catalog/SqliteProfileMapping.cpp
    sourceFiles/infrastructure/sqlite/catalog/SqliteProviderRepository.cpp
    sourceFiles/infrastructure/sqlite/providers/SqliteLocalRequestLimitRepository.cpp
    sourceFiles/infrastructure/sqlite/conversations/SqliteChatMemoryRepository.cpp
    sourceFiles/infrastructure/sqlite/conversations/SqliteChatRepository.cpp
    sourceFiles/infrastructure/sqlite/conversations/SqliteProjectMemoryRepository.cpp
    sourceFiles/infrastructure/sqlite/conversations/SqliteProjectMemoryCompactionRepository.cpp
    sourceFiles/infrastructure/sqlite/conversations/SqliteCompactionWriteCertainty.cpp
    sourceFiles/infrastructure/sqlite/conversations/SqliteCompactionIdentityCodec.cpp
    sourceFiles/infrastructure/sqlite/conversations/SqliteProjectMemoryCompactionIntentRepository.cpp
    sourceFiles/infrastructure/sqlite/SqliteCompactionIntentMigration.cpp
    sourceFiles/infrastructure/sqlite/SqliteModelAgentAdmissionMigration.cpp
    sourceFiles/infrastructure/sqlite/SqliteUnrecordedUsageMigration.cpp
    sourceFiles/infrastructure/sqlite/SqlitePriceDeclarationMigration.cpp
    sourceFiles/infrastructure/sqlite/SqliteLocalRequestLimitMigration.cpp
    sourceFiles/infrastructure/sqlite/execution/SqliteArtifactRepository.cpp
    sourceFiles/infrastructure/sqlite/execution/SqliteRunWarningRepository.cpp
    sourceFiles/infrastructure/sqlite/execution/SqliteManifestTaskExecutionRepository.cpp
    sourceFiles/infrastructure/sqlite/execution/SqliteManifestWorkLedgerRepository.cpp
    sourceFiles/infrastructure/sqlite/execution/SqliteRunWorkspaceScopeRepository.cpp
    sourceFiles/infrastructure/sqlite/execution/SqliteExecutionManifestRepository.cpp
    sourceFiles/infrastructure/sqlite/execution/SqliteRunRepository.cpp
    sourceFiles/infrastructure/sqlite/verification/SqliteManifestVerificationBaselineNormalizationRepository.cpp
    sourceFiles/infrastructure/sqlite/verification/SqliteManifestVerificationManualHandoffRepository.cpp
    sourceFiles/infrastructure/sqlite/verification/SqliteManifestVerificationContinuationRepository.cpp
    sourceFiles/infrastructure/sqlite/verification/SqliteVerificationEnvironmentRepository.cpp
    sourceFiles/infrastructure/sqlite/verification/SqliteVerificationBootstrapRepository.cpp
    sourceFiles/infrastructure/sqlite/agents/SqliteModelExecutionRepository.cpp
    sourceFiles/infrastructure/sqlite/proposals/SqliteChangeProposalRepository.cpp
    sourceFiles/infrastructure/sqlite/proposals/SqliteChangeApprovalRepository.cpp
    sourceFiles/infrastructure/sqlite/proposals/SqliteProposalReviewRepository.cpp
    sourceFiles/infrastructure/sqlite/agents/SqliteAgentToolSessionRepository.cpp
    sourceFiles/infrastructure/sqlite/agents/SqliteAgentToolAuditRepository.cpp
    sourceFiles/infrastructure/sqlite/comparison/SqliteComparisonSessionRepository.cpp
    sourceFiles/infrastructure/sqlite/planning/SqliteFollowUpPlanRepository.cpp
    sourceFiles/infrastructure/sqlite/planning/SqliteOutcomeBriefRepository.cpp
    sourceFiles/infrastructure/sqlite/planning/SqliteRunDraftRepository.cpp
    sourceFiles/infrastructure/sqlite/execution/SqliteRunStatusMapping.cpp
    sourceFiles/infrastructure/sqlite/projects/SqliteProjectReadinessRepository.cpp
    sourceFiles/infrastructure/sqlite/projects/SqliteProjectOutputApprovalRepository.cpp
    sourceFiles/infrastructure/sqlite/roster/SqliteRosterMapping.cpp
    sourceFiles/infrastructure/sqlite/projects/SqliteProjectRepository.cpp
    sourceFiles/infrastructure/sqlite/projects/SqliteTaskRepository.cpp
    sourceFiles/infrastructure/sqlite/projects/SqliteWorkspaceStateRepository.cpp
    sourceFiles/infrastructure/sqlite/settings/SqliteApplicationSettingsRepository.cpp
    sourceFiles/infrastructure/sqlite/settings/SqliteVerificationScratchSettingRepository.cpp
    sourceFiles/infrastructure/DatabaseOwnerLock.cpp
    sourceFiles/infrastructure/FileArtifactStore.cpp
    sourceFiles/infrastructure/ChangeProposalStore.cpp
)
add_library(AIOrchestrator::Persistence ALIAS AIOrchestrator_Persistence)

target_include_directories(AIOrchestrator_Persistence
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/includes
)
target_compile_features(AIOrchestrator_Persistence PUBLIC cxx_std_20)
target_link_libraries(AIOrchestrator_Persistence
    PUBLIC
        AIOrchestrator::Application
    PRIVATE
        ${AIOrchestrator_Sqlite3_Target}
)
ai_orchestrator_configure_target(AIOrchestrator_Persistence)

if(AI_ORCHESTRATOR_BUILD_PERSISTENCE_TESTS)
    # Persistence has a dedicated executable so migration/reopen failures are
    # reported independently from provider/runtime tests in CTest and CI. It
    # remains plain C++ and uses the same native sqlite3 dependency as the
    # production adapter.
    add_executable(AIOrchestrator_Persistence_tests
        tests/Unit/SqliteRepositoryTestMain.cpp
          tests/Unit/SqliteRepositoryTests.cpp
          tests/Unit/ModelExecutionRepositoryTests.cpp
          tests/Unit/ChatServicePricingTests.cpp
          tests/Unit/AgentToolAuditTests.cpp
          tests/Unit/RunDraftRepositoryTests.cpp
          tests/Unit/OutcomeBriefRepositoryTests.cpp
          tests/Unit/FollowUpPlanRequestRepositoryTests.cpp
          tests/Unit/ExecutionManifestRepositoryTests.cpp
          tests/Unit/ManifestTaskExecutionRepositoryTests.cpp
          tests/Unit/ManifestWorkLedgerRepositoryTests.cpp
          tests/Unit/ManifestVerificationContinuationRepositoryTests.cpp
          tests/Unit/RunWorkspaceScopeRepositoryTests.cpp
          tests/Unit/VerificationEnvironmentSnapshotRepositoryTests.cpp
          tests/Unit/VerificationBootstrapRepositoryTests.cpp
          tests/Unit/SqlitePreMigrationBackupTests.cpp
          tests/Unit/SqliteCompactionWriteCertaintyTests.cpp
          tests/Unit/SqliteCompactionIntentTests.cpp
          tests/Unit/SqliteCompactionIntentMigrationTests.cpp
          tests/Unit/CompactionIntentDispatchSqliteTests.cpp
          tests/Unit/CompactionIntentRecoverySqliteTests.cpp
      )
    target_compile_features(AIOrchestrator_Persistence_tests PRIVATE cxx_std_20)
    # The pre-migration backup tests drive the closed fault seam of the persistence-private helper (never an exported include path).
    target_include_directories(AIOrchestrator_Persistence_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
    target_link_libraries(AIOrchestrator_Persistence_tests
        PRIVATE
            AIOrchestrator::Persistence
            ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(AIOrchestrator_Persistence_tests)
    add_test(NAME AIOrchestrator_Persistence_tests COMMAND AIOrchestrator_Persistence_tests)

    # Feature-owned persistence contracts also run against the monolithic
    # adapter before extraction; they must not depend on private SQLite helpers.
    add_executable(AIOrchestrator_SqliteComparison_tests
        tests/Unit/SqliteComparisonRepositoryTests.cpp
    )
    target_compile_features(AIOrchestrator_SqliteComparison_tests PRIVATE cxx_std_20)
    target_link_libraries(AIOrchestrator_SqliteComparison_tests
        PRIVATE AIOrchestrator::Persistence ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(AIOrchestrator_SqliteComparison_tests)
    add_test(NAME AIOrchestrator_SqliteComparison_tests COMMAND AIOrchestrator_SqliteComparison_tests)

    add_executable(AIOrchestrator_SqliteCatalog_tests
        tests/Unit/SqliteCatalogRepositoryTests.cpp
    )
    target_compile_features(AIOrchestrator_SqliteCatalog_tests PRIVATE cxx_std_20)
    # The schema test reads the persistence-private supported schema version.
    target_include_directories(AIOrchestrator_SqliteCatalog_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
    target_link_libraries(AIOrchestrator_SqliteCatalog_tests
        PRIVATE AIOrchestrator::Persistence ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(AIOrchestrator_SqliteCatalog_tests)
    add_test(NAME AIOrchestrator_SqliteCatalog_tests COMMAND AIOrchestrator_SqliteCatalog_tests)

    # L4-h A1: schema step 76 (models.agent_tool_admission) on the tests' OWN temporary databases, the atomic grant/revoke, the
    # byte-preserving read. The persistence-private schema/migration headers are a private include dir of this target only.
    add_executable(SqliteModelAdmission_tests
        tests/Unit/SqliteModelAdmissionTests.cpp
    )
    target_compile_features(SqliteModelAdmission_tests PRIVATE cxx_std_20)
    target_include_directories(SqliteModelAdmission_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
    target_link_libraries(SqliteModelAdmission_tests
        PRIVATE AIOrchestrator::Persistence AIOrchestrator::Application ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(SqliteModelAdmission_tests)
    add_test(NAME SqliteModelAdmission_tests COMMAND SqliteModelAdmission_tests)

    # L4-h B1: schema step 77 (model_executions.unrecorded_usage_turns) on the tests' OWN temporary databases, the Run usage JSON key and the
    # service/in-memory/SQLite round trip of the gap counter. The persistence-private schema/migration headers are a private include dir
    # of this target only.
    add_executable(SqliteUnrecordedUsage_tests
        tests/Unit/SqliteUnrecordedUsageTests.cpp
    )
    target_compile_features(SqliteUnrecordedUsage_tests PRIVATE cxx_std_20)
    target_include_directories(SqliteUnrecordedUsage_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
    target_link_libraries(SqliteUnrecordedUsage_tests
        PRIVATE AIOrchestrator::Persistence AIOrchestrator::Application ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(SqliteUnrecordedUsage_tests)
    add_test(NAME SqliteUnrecordedUsage_tests COMMAND SqliteUnrecordedUsage_tests)

    # L2-1: schema step 78 (models.price_declaration + model_executions.price_declaration) on the tests' OWN temporary databases, the
    # atomic declaration write, the fail-closed read, the replay/foreign-column/rollback paths and the durable ledger marker. The
    # persistence-private schema/migration headers are a private include dir of this target only.
    add_executable(SqlitePriceDeclaration_tests
        tests/Unit/SqlitePriceDeclarationTests.cpp
    )
    target_compile_features(SqlitePriceDeclaration_tests PRIVATE cxx_std_20)
    target_include_directories(SqlitePriceDeclaration_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
    target_link_libraries(SqlitePriceDeclaration_tests
        PRIVATE AIOrchestrator::Persistence AIOrchestrator::Application ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(SqlitePriceDeclaration_tests)
    add_test(NAME SqlitePriceDeclaration_tests COMMAND SqlitePriceDeclaration_tests)

    # P2-1: schema step 79 (local_request_limits) and its repository/service on the tests' OWN temporary databases: the exact table, the
    # constraints, the replay of an exact own table, the refusal of a foreign or similar object, the rollback after the create, restart
    # persistence, the serialized publication and the fail-closed policy. The persistence-private headers are a private include dir.
    add_executable(LocalRequestLimitSqlite_tests
        tests/Unit/LocalRequestLimitSqliteTests.cpp
    )
    target_compile_features(LocalRequestLimitSqlite_tests PRIVATE cxx_std_20)
    target_include_directories(LocalRequestLimitSqlite_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
    target_link_libraries(LocalRequestLimitSqlite_tests
        PRIVATE AIOrchestrator::Persistence AIOrchestrator::Application ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(LocalRequestLimitSqlite_tests)
    add_test(NAME LocalRequestLimitSqlite_tests COMMAND LocalRequestLimitSqlite_tests)
    set_tests_properties(LocalRequestLimitSqlite_tests PROPERTIES TIMEOUT 120)

    add_executable(AIOrchestrator_SqliteProjects_tests
        tests/Unit/SqliteProjectsRepositoryTests.cpp
    )
    target_compile_features(AIOrchestrator_SqliteProjects_tests PRIVATE cxx_std_20)
    # The schema test reads the persistence-private supported schema version.
    target_include_directories(AIOrchestrator_SqliteProjects_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
    target_link_libraries(AIOrchestrator_SqliteProjects_tests
        PRIVATE AIOrchestrator::Persistence ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(AIOrchestrator_SqliteProjects_tests)
    add_test(NAME AIOrchestrator_SqliteProjects_tests COMMAND AIOrchestrator_SqliteProjects_tests)

    add_executable(AIOrchestrator_SqliteSettings_tests
        tests/Unit/SqliteSettingsRepositoryTests.cpp
    )
    target_compile_features(AIOrchestrator_SqliteSettings_tests PRIVATE cxx_std_20)
    target_link_libraries(AIOrchestrator_SqliteSettings_tests
        PRIVATE AIOrchestrator::Persistence ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(AIOrchestrator_SqliteSettings_tests)
    add_test(NAME AIOrchestrator_SqliteSettings_tests COMMAND AIOrchestrator_SqliteSettings_tests)

    add_executable(AIOrchestrator_SqliteConversations_tests
        tests/Unit/SqliteConversationsRepositoryTests.cpp
    )
    target_compile_features(AIOrchestrator_SqliteConversations_tests PRIVATE cxx_std_20)
    target_link_libraries(AIOrchestrator_SqliteConversations_tests
        PRIVATE AIOrchestrator::Persistence ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(AIOrchestrator_SqliteConversations_tests)
    add_test(NAME AIOrchestrator_SqliteConversations_tests COMMAND AIOrchestrator_SqliteConversations_tests)

    # The planning repositories reuse the shared repository contracts that also run inside
    # AIOrchestrator_Persistence_tests; this scoped executable runs only those suites.
    add_executable(AIOrchestrator_SqlitePlanning_tests
        tests/Unit/SqlitePlanningTestMain.cpp
        tests/Unit/RunDraftRepositoryTests.cpp
        tests/Unit/OutcomeBriefRepositoryTests.cpp
        tests/Unit/FollowUpPlanRequestRepositoryTests.cpp
        tests/Unit/SqlitePlanningRepositoryTests.cpp
    )
    target_compile_features(AIOrchestrator_SqlitePlanning_tests PRIVATE cxx_std_20)
    # The shared repository contracts read the persistence-private supported schema version.
    target_include_directories(AIOrchestrator_SqlitePlanning_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
    target_link_libraries(AIOrchestrator_SqlitePlanning_tests
        PRIVATE AIOrchestrator::Persistence ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(AIOrchestrator_SqlitePlanning_tests)
    add_test(NAME AIOrchestrator_SqlitePlanning_tests COMMAND AIOrchestrator_SqlitePlanning_tests)
endif()

# Backend-owned composition root: owns persistence, repositories, the Mock
# workflow runner, RunManager, and the Application Layer services built on
# top of them, entirely without Qt. Depends on Persistence only as an
# implementation detail (PRIVATE): BackendRuntime's public header exposes no
# SQLite types. Deliberately placed in this AI_ORCHESTRATOR_BUILD_PERSISTENCE
# block, not the AI_ORCHESTRATOR_BUILD_RUNTIME one below, so the desktop
# composition (which needs Application + Persistence + BackendRuntime) does
# not have to also build the CURL-dependent legacy provider runtime.
add_library(AIOrchestrator_BackendRuntime STATIC
    sourceFiles/backend/BackendRuntime.cpp
    sourceFiles/backend/StartupRecovery.cpp
    # L1-4c: the model-discovery port of a build without real providers (fixed error); it has no transport dependency.
    sourceFiles/backend/UnavailableModelDiscovery.cpp
)
add_library(AIOrchestrator::BackendRuntime ALIAS AIOrchestrator_BackendRuntime)

target_include_directories(AIOrchestrator_BackendRuntime
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/includes
)
target_compile_features(AIOrchestrator_BackendRuntime PUBLIC cxx_std_20)
target_link_libraries(AIOrchestrator_BackendRuntime
    PUBLIC
        AIOrchestrator::Application
    PRIVATE
        AIOrchestrator::Persistence
)
ai_orchestrator_configure_target(AIOrchestrator_BackendRuntime)

if(AI_ORCHESTRATOR_BUILD_PERSISTENCE_TESTS)
    # BackendRuntime tests link Persistence directly so recovery fixtures can
    # seed a crashed run without going through RunManager.
    add_executable(AIOrchestrator_BackendRuntime_tests
        tests/Unit/BackendRuntimeTestMain.cpp
        tests/Unit/BackendRuntimeTests.cpp
        tests/Unit/AgentToolExecutionServiceTests.cpp
        tests/Unit/ProjectMemoryCompactionAccountingSqliteTests.cpp
        tests/Unit/ProjectCostRuntimeTests.cpp
        tests/Unit/CompactionIntentRuntimeTests.cpp
        tests/Unit/CompactionIntentRecoveryRuntimeTests.cpp
        tests/Unit/CompactionCoverageRuntimeTests.cpp
    )
    target_compile_features(AIOrchestrator_BackendRuntime_tests PRIVATE cxx_std_20)
    # The fail-closed intent port is a runtime-private detail header (never an exported include path).
    target_include_directories(AIOrchestrator_BackendRuntime_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/backend
        ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
    target_link_libraries(AIOrchestrator_BackendRuntime_tests
        PRIVATE
            AIOrchestrator::BackendRuntime
            AIOrchestrator::Persistence
            ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(AIOrchestrator_BackendRuntime_tests)
    add_test(NAME AIOrchestrator_BackendRuntime_tests COMMAND AIOrchestrator_BackendRuntime_tests)

    # B3-II-B: REAL process-crash tests of the compaction intent (Windows only: Win32 CreateProcessW / Job Object / TerminateProcess). The
    # same executable is the parent and the child. On any other platform the target and the test are NOT registered - never an empty
    # "Passed". Private include of the persistence-private fault seam, exactly as for AIOrchestrator_Persistence_tests.
    if(WIN32)
        add_executable(AIOrchestrator_CompactionIntentCrash_tests
            tests/CompactionIntentCrash/CrashMain.cpp
            tests/CompactionIntentCrash/CrashCommon.hpp
            tests/CompactionIntentCrash/CrashMarker.cpp
            tests/CompactionIntentCrash/CrashProcess.hpp
            tests/CompactionIntentCrash/CrashProcess.cpp
            tests/CompactionIntentCrash/CrashChild.cpp
            tests/CompactionIntentCrash/CrashParent.cpp
        )
        target_compile_features(AIOrchestrator_CompactionIntentCrash_tests PRIVATE cxx_std_20)
        target_include_directories(AIOrchestrator_CompactionIntentCrash_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/CompactionIntentCrash)
        target_link_libraries(AIOrchestrator_CompactionIntentCrash_tests
            PRIVATE
                AIOrchestrator::BackendRuntime
                AIOrchestrator::Persistence
                ${AIOrchestrator_Sqlite3_Target}
                kernel32
        )
        ai_orchestrator_configure_target(AIOrchestrator_CompactionIntentCrash_tests)
        add_test(NAME AIOrchestrator_CompactionIntentCrash_tests COMMAND AIOrchestrator_CompactionIntentCrash_tests)
        set_tests_properties(AIOrchestrator_CompactionIntentCrash_tests PROPERTIES TIMEOUT 180)
    endif()

    # The folder of the temporary verification copies: its policy (length, links, overlap, privacy), its service and its SQLite
    # setting (schema step 69), on real folders and a real database. Provider-free.
    add_executable(VerificationScratch_tests
        tests/Unit/VerificationScratchTests.cpp
    )
    target_compile_features(VerificationScratch_tests PRIVATE cxx_std_20)
    target_link_libraries(VerificationScratch_tests
        PRIVATE
            AIOrchestrator::Application
            AIOrchestrator::Persistence
            ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(VerificationScratch_tests)
    add_test(NAME VerificationScratch_tests COMMAND VerificationScratch_tests)

    # AG-18.4B-R1: the MSVC / Windows SDK environment of the verification's child processes (a real configure + link from a
    # process without a Visual Studio environment). Provider-free.
    add_executable(VerificationToolchain_tests
        tests/Unit/VerificationToolchainTests.cpp
    )
    target_compile_features(VerificationToolchain_tests PRIVATE cxx_std_20)
    target_link_libraries(VerificationToolchain_tests
        PRIVATE
            AIOrchestrator::Application
    )
    ai_orchestrator_configure_target(VerificationToolchain_tests)
    add_test(NAME VerificationToolchain_tests COMMAND VerificationToolchain_tests)

    # AG-18.4B-R1: the honest project-readiness check (selection, MSVC-x64 rule, configure, targets) on a scripted cmake.
    add_executable(ProjectSetupReadiness_tests
        tests/Unit/ProjectSetupReadinessTests.cpp
    )
    target_compile_features(ProjectSetupReadiness_tests PRIVATE cxx_std_20)
    target_link_libraries(ProjectSetupReadiness_tests
        PRIVATE
            AIOrchestrator::Application
    )
    ai_orchestrator_configure_target(ProjectSetupReadiness_tests)
    add_test(NAME ProjectSetupReadiness_tests COMMAND ProjectSetupReadiness_tests)

    # AG-18.4B-R1: durable project readiness - fingerprint, freshness, reuse across Runs and restarts, invalidation, and the
    # SQLite record (schema step 70) on a real database. Provider-free.
    add_executable(ProjectReadiness_tests
        tests/Unit/ProjectReadinessTests.cpp
    )
    target_compile_features(ProjectReadiness_tests PRIVATE cxx_std_20)
    target_link_libraries(ProjectReadiness_tests
        PRIVATE
            AIOrchestrator::Application
            AIOrchestrator::Persistence
            ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(ProjectReadiness_tests)
    add_test(NAME ProjectReadiness_tests COMMAND ProjectReadiness_tests)

    # AG-17.7D-1: a multi-member Manifest roster Run through a restart and an exact Retry on a
    # real SQLite file, with the real runner, scripted provider sessions and the production
    # startup recovery sequence (ai::backend::runStartupRecovery). Provider-free.
    add_executable(AIOrchestrator_ManifestRosterRestart_tests
        tests/Unit/ManifestRosterRestartTests.cpp
    )
    target_compile_features(AIOrchestrator_ManifestRosterRestart_tests PRIVATE cxx_std_20)
    target_link_libraries(AIOrchestrator_ManifestRosterRestart_tests
        PRIVATE
            AIOrchestrator::BackendRuntime
            AIOrchestrator::Persistence
            ${AIOrchestrator_Sqlite3_Target}
    )
    ai_orchestrator_configure_target(AIOrchestrator_ManifestRosterRestart_tests)
    add_test(NAME AIOrchestrator_ManifestRosterRestart_tests COMMAND AIOrchestrator_ManifestRosterRestart_tests)
endif()
endif()

if(AI_ORCHESTRATOR_BUILD_RUNTIME)
# Windows resolves CURL through the vcpkg CONFIG package. Every other
# platform falls back to CMake's module-mode FindCURL (Homebrew/system
# curl), which has defined the same CURL::libcurl imported target since
# CMake 3.12, so no downstream target-name abstraction is needed here.
if(WIN32)
    find_package(CURL CONFIG REQUIRED)
else()
    find_package(CURL REQUIRED)
endif()

add_library(AIOrchestrator_Runtime STATIC
    ${RUNTIME_SOURCES}
)
add_library(AIOrchestrator::Runtime ALIAS AIOrchestrator_Runtime)

target_include_directories(AIOrchestrator_Runtime
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/includes
)
target_compile_features(AIOrchestrator_Runtime PUBLIC cxx_std_20)
target_link_libraries(AIOrchestrator_Runtime
    PUBLIC
        AIOrchestrator::Core
        CURL::libcurl
)
ai_orchestrator_configure_target(AIOrchestrator_Runtime)
if(WIN32)
    # The loopback connect guard in the HTTP transport creates and closes sockets itself.
    target_link_libraries(AIOrchestrator_Runtime PRIVATE ws2_32)
endif()

add_executable(${TARGET_NAME}
    sourceFiles/main.cpp
)
target_compile_features(${TARGET_NAME} PRIVATE cxx_std_20)
target_link_libraries(${TARGET_NAME} PRIVATE AIOrchestrator::Runtime)
ai_orchestrator_configure_target(${TARGET_NAME})

if(MINGW)
    target_link_options(${TARGET_NAME} PRIVATE -static)
endif()

# Lightweight assert-based unit tests link the reusable runtime instead of
# compiling every backend implementation a second time.
add_executable(${TARGET_NAME}_tests
    tests/Unit/AgentTests.cpp
    tests/Unit/OrchestratorTests.cpp
    tests/Unit/MockProviderTests.cpp
    tests/Unit/OpenAIProviderTests.cpp
    tests/Unit/HttpTimeoutTests.cpp
    tests/Unit/HttpRetryPolicyTests.cpp
    tests/Unit/ProjectContextBuilderTests.cpp
    tests/Unit/ApplicationPipelineTests.cpp
    tests/Unit/ArtifactServiceTests.cpp
    tests/Unit/WorkspaceAndCatalogTests.cpp
    tests/Unit/WorkflowRoutingAndProductionTests.cpp
    tests/Unit/ChatContextAssemblerTests.cpp
    tests/Unit/RunContextAssemblerTests.cpp
    tests/Unit/ComparisonServiceTests.cpp
    tests/Unit/ProjectMemoryServiceTests.cpp
    tests/Unit/ProjectMemoryCompactionAccountingTests.cpp
    tests/Unit/CompactionIntentPolicyTests.cpp
    tests/Unit/CompactionIntentDispatchServiceTests.cpp
    tests/Unit/CompactionIntentRecoveryTests.cpp
    tests/Unit/ProjectMemoryCompactionPersistenceServiceTests.cpp
    tests/Unit/ChangeProposalTests.cpp
    tests/Unit/RunPathClaimRegistryTests.cpp
    tests/Unit/AgentToolTurnLoopRunnerTests.cpp
    tests/Unit/ExecutionProfileWorkflowRunnerWorkspaceTests.cpp
    tests/Unit/AgentToolReadModelServiceTests.cpp
    tests/Unit/ChangeSetApplyServiceTests.cpp
    tests/Unit/ManifestApplyVerificationGateTests.cpp
    tests/Unit/ManifestWorkLedgerServiceTests.cpp
    tests/Unit/ManifestVerificationContinuationServiceTests.cpp
    tests/Unit/ManifestVerificationManualHandoffRepositoryTests.cpp
    tests/Unit/ManifestVerificationManualHandoffReadModelServiceTests.cpp
    tests/Unit/RunWorkspaceScopeServiceTests.cpp
    tests/Unit/VerificationEnvironmentDiscoveryServiceTests.cpp
    tests/Unit/VerificationEnvironmentPresetSetupServiceTests.cpp
    tests/Unit/ExecutionManifestReadModelServiceTests.cpp
    tests/Unit/ManifestMandatoryVerificationPolicyTests.cpp
    tests/Unit/ManifestRoutingTests.cpp
    tests/Unit/TaskRouteResolverTests.cpp
    tests/Unit/LegacyRosterAdapterTests.cpp
    tests/Unit/LegacyConversionRecordTests.cpp
    tests/Unit/LegacyConversionCommandTests.cpp
    tests/Unit/ManifestMemberUsageTests.cpp
    tests/Unit/ManifestInterruptedTaskReconcilerTests.cpp
    tests/Unit/ManifestVerificationProfileBinderTests.cpp
    tests/Unit/ManifestBootstrapValidatorTests.cpp
    tests/Unit/VerificationBootstrapRetryServiceTests.cpp
    tests/Unit/ProviderExecutionBudgetTests.cpp
    tests/Unit/CostCalculationTests.cpp
    tests/Unit/ExecutionAnalyticsServiceTests.cpp
    tests/Unit/ProjectCostTests.cpp
    tests/Unit/CompactionCoverageTests.cpp
    tests/Unit/ProjectOutputApprovalServiceTests.cpp
)
target_compile_features(${TARGET_NAME}_tests PRIVATE cxx_std_20)
target_link_libraries(${TARGET_NAME}_tests
    PRIVATE
        AIOrchestrator::Runtime
        AIOrchestrator::Application
        AIOrchestrator::Persistence
)
ai_orchestrator_configure_target(${TARGET_NAME}_tests)

if(MINGW)
    target_link_options(${TARGET_NAME}_tests PRIVATE -static)
endif()

# Focused, network-free regression test for runtime Anthropic model routing.
# It links only the provider runtime so unrelated application-test failures do
# not hide a regression that would silently route every model to Haiku.
add_executable(AnthropicProviderRouting_tests
    tests/Unit/AnthropicProviderTestMain.cpp
    tests/Unit/AnthropicProviderTests.cpp
)
target_compile_features(AnthropicProviderRouting_tests PRIVATE cxx_std_20)
target_link_libraries(AnthropicProviderRouting_tests PRIVATE AIOrchestrator::Runtime)
ai_orchestrator_configure_target(AnthropicProviderRouting_tests)

if(MINGW)
    target_link_options(AnthropicProviderRouting_tests PRIVATE -static)
endif()

# Manual integration smoke test. It performs real OpenAI requests when
# OPENAI_API_KEY is present and therefore is intentionally not part of ctest.
add_executable(OpenAIProviderSmokeTest
    tests/Manual/OpenAIProviderSmokeTest.cpp
)
target_compile_features(OpenAIProviderSmokeTest PRIVATE cxx_std_20)
target_link_libraries(OpenAIProviderSmokeTest PRIVATE AIOrchestrator::Runtime)
ai_orchestrator_configure_target(OpenAIProviderSmokeTest)

if(MINGW)
    target_link_options(OpenAIProviderSmokeTest PRIVATE -static)
endif()

enable_testing()
add_test(NAME ${TARGET_NAME}_tests COMMAND ${TARGET_NAME}_tests)
add_test(NAME AnthropicProviderRouting_tests COMMAND AnthropicProviderRouting_tests)

# L3-a: the OpenAI-compatible Chat Completions adapter (request bytes, parser matrix, typed failures, cancellation) over a FAKE
# IHttpClient. Links the provider runtime only; no network, no socket, no GUI.
add_executable(OpenAICompatibleChatProvider_tests
    tests/Unit/OpenAICompatibleChatProviderTests.cpp
)
target_compile_features(OpenAICompatibleChatProvider_tests PRIVATE cxx_std_20)
target_link_libraries(OpenAICompatibleChatProvider_tests PRIVATE AIOrchestrator::Runtime)
ai_orchestrator_configure_target(OpenAICompatibleChatProvider_tests)
add_test(NAME OpenAICompatibleChatProvider_tests COMMAND OpenAICompatibleChatProvider_tests)
set_tests_properties(OpenAICompatibleChatProvider_tests PROPERTIES TIMEOUT 120)

endif()

# --- Windows Credential Manager ICredentialStore adapter ------------------
# Isolated, Windows-only target. Depends only on AIOrchestrator::Application
# (for ICredentialStore) plus the Win32 Advapi32 import library (wincred.h) -
# never Qt, never CURL. Independent of AI_ORCHESTRATOR_BUILD_RUNTIME: the
# standalone UI dependency scenario (AI_ORCHESTRATOR_BUILD_RUNTIME=OFF,
# AI_ORCHESTRATOR_BUILD_PERSISTENCE=ON) still gets a real secret store.
option(
    AI_ORCHESTRATOR_BUILD_WINDOWS_CREDENTIALS
    "Build the Windows Credential Manager-backed ICredentialStore adapter (Windows only)"
    ${WIN32}
)

if(AI_ORCHESTRATOR_BUILD_WINDOWS_CREDENTIALS AND TARGET AIOrchestrator_BackendRuntime)
    if(NOT WIN32)
        message(FATAL_ERROR
            "AI_ORCHESTRATOR_BUILD_WINDOWS_CREDENTIALS requires a Windows target; "
            "set it OFF on this platform."
        )
    endif()

    add_library(AIOrchestrator_WindowsCredentials STATIC
        sourceFiles/infrastructure/WindowsCredentialStore.cpp
    )
    add_library(AIOrchestrator::WindowsCredentials ALIAS AIOrchestrator_WindowsCredentials)

    target_include_directories(AIOrchestrator_WindowsCredentials
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/includes
    )
    target_compile_features(AIOrchestrator_WindowsCredentials PUBLIC cxx_std_20)
    target_link_libraries(AIOrchestrator_WindowsCredentials
        PUBLIC
            AIOrchestrator::Application
        PRIVATE
            Advapi32
    )
    ai_orchestrator_configure_target(AIOrchestrator_WindowsCredentials)

    # BackendRuntime.cpp selects this adapter only when it sees this compile
    # definition; PRIVATE so it is a BackendRuntime implementation detail,
    # never part of its public link interface.
    target_link_libraries(AIOrchestrator_BackendRuntime PRIVATE AIOrchestrator::WindowsCredentials)
    target_compile_definitions(AIOrchestrator_BackendRuntime PRIVATE AI_ORCHESTRATOR_HAVE_WINDOWS_CREDENTIALS=1)
endif()

# --- macOS Keychain ICredentialStore adapter ------------------------------
option(
    AI_ORCHESTRATOR_BUILD_MACOS_CREDENTIALS
    "Build the macOS Keychain-backed ICredentialStore adapter (macOS only)"
    ${APPLE}
)

if(AI_ORCHESTRATOR_BUILD_MACOS_CREDENTIALS AND TARGET AIOrchestrator_BackendRuntime)
    if(NOT APPLE)
        message(FATAL_ERROR
            "AI_ORCHESTRATOR_BUILD_MACOS_CREDENTIALS requires an Apple target; "
            "set it OFF on this platform."
        )
    endif()

    find_library(AI_ORCHESTRATOR_SECURITY_FRAMEWORK Security REQUIRED)
    find_library(AI_ORCHESTRATOR_COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)

    add_library(AIOrchestrator_MacOSCredentials STATIC
        sourceFiles/infrastructure/MacOSCredentialStore.cpp
    )
    add_library(AIOrchestrator::MacOSCredentials ALIAS AIOrchestrator_MacOSCredentials)

    target_include_directories(AIOrchestrator_MacOSCredentials
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/includes
    )
    target_compile_features(AIOrchestrator_MacOSCredentials PUBLIC cxx_std_20)
    target_link_libraries(AIOrchestrator_MacOSCredentials
        PUBLIC
            AIOrchestrator::Application
        PRIVATE
            ${AI_ORCHESTRATOR_SECURITY_FRAMEWORK}
            ${AI_ORCHESTRATOR_COREFOUNDATION_FRAMEWORK}
    )
    ai_orchestrator_configure_target(AIOrchestrator_MacOSCredentials)

    target_link_libraries(AIOrchestrator_BackendRuntime PRIVATE AIOrchestrator::MacOSCredentials)
    target_compile_definitions(AIOrchestrator_BackendRuntime PRIVATE AI_ORCHESTRATOR_HAVE_MACOS_CREDENTIALS=1)

    if(AI_ORCHESTRATOR_BUILD_PERSISTENCE_TESTS)
        add_executable(MacOSCredentialStore_tests
            tests/Unit/MacOSCredentialStoreTests.cpp
        )
        target_compile_features(MacOSCredentialStore_tests PRIVATE cxx_std_20)
        target_link_libraries(MacOSCredentialStore_tests PRIVATE AIOrchestrator::MacOSCredentials)
        ai_orchestrator_configure_target(MacOSCredentialStore_tests)
        add_test(NAME MacOSCredentialStore_tests COMMAND MacOSCredentialStore_tests)
    endif()
endif()

# --- Real OpenAI/Anthropic IProviderClient adapter -------------------------
# Off by default: linking it pulls in AIOrchestrator::Runtime (and therefore
# CURL) as a BackendRuntime implementation detail. Requires both
# AI_ORCHESTRATOR_BUILD_PERSISTENCE (for AIOrchestrator_BackendRuntime) and
# AI_ORCHESTRATOR_BUILD_RUNTIME (for AIOrchestrator_Runtime/OpenAIProvider/
# AnthropicProvider) to already be ON; the standalone UI dependency scenario
# (RUNTIME=OFF) is unaffected by this option existing.
option(
    AI_ORCHESTRATOR_BUILD_REAL_PROVIDERS
    "Build the OpenAI/Anthropic-backed IProviderClientFactory adapter (requires AI_ORCHESTRATOR_BUILD_RUNTIME and AI_ORCHESTRATOR_BUILD_PERSISTENCE)"
    OFF
)

if(AI_ORCHESTRATOR_BUILD_REAL_PROVIDERS)
    if(NOT TARGET AIOrchestrator_BackendRuntime)
        message(FATAL_ERROR
            "AI_ORCHESTRATOR_BUILD_REAL_PROVIDERS requires AI_ORCHESTRATOR_BUILD_PERSISTENCE=ON."
        )
    endif()
    if(NOT TARGET AIOrchestrator_Runtime)
        message(FATAL_ERROR
            "AI_ORCHESTRATOR_BUILD_REAL_PROVIDERS requires AI_ORCHESTRATOR_BUILD_RUNTIME=ON."
        )
    endif()

    target_sources(AIOrchestrator_BackendRuntime PRIVATE sourceFiles/backend/RealProviderClientFactory.cpp)
    # L1-4b: the model-list discovery adapter. It depends on the IHttpClient PORT only (no curl type); the HTTP
    # implementation is supplied by whoever composes it. L1-4c: BackendRuntime composes it (BackendRuntime::modelDiscovery()) with
    # its own catalog, credential store and an HttpClient; a build without this option gets UnavailableModelDiscovery instead.
    target_sources(AIOrchestrator_BackendRuntime PRIVATE
        sourceFiles/backend/RealModelDiscovery.cpp
        sourceFiles/backend/detail/ModelDiscoveryResponse.cpp
    )
    # PRIVATE: CURL must never become part of BackendRuntime's public link
    # interface or leak into a caller that only wants Application+Persistence.
    target_link_libraries(AIOrchestrator_BackendRuntime PRIVATE AIOrchestrator::Runtime)
    target_compile_definitions(AIOrchestrator_BackendRuntime PRIVATE AI_ORCHESTRATOR_HAVE_REAL_PROVIDERS=1)

    # Provider-free proof that the private production adapters call the
    # typed policy gate before reaching either network implementation.
    add_executable(RealProviderClientFactory_tests
        tests/Unit/RealProviderClientFactoryTests.cpp
    )
    target_compile_features(RealProviderClientFactory_tests PRIVATE cxx_std_20)
    target_link_libraries(RealProviderClientFactory_tests
        PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application)
    ai_orchestrator_configure_target(RealProviderClientFactory_tests)
    add_test(NAME RealProviderClientFactory_tests COMMAND RealProviderClientFactory_tests)

    # L1-4b: snapshot capture, admission, the single request and the response classification with fakes (repository,
    # credential store, IHttpClient). No network.
    add_executable(ModelDiscovery_tests
        tests/Unit/ModelDiscoveryTests.cpp
    )
    target_compile_features(ModelDiscovery_tests PRIVATE cxx_std_20)
    target_include_directories(ModelDiscovery_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/backend)
    target_link_libraries(ModelDiscovery_tests PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application)
    ai_orchestrator_configure_target(ModelDiscovery_tests)
    add_test(NAME ModelDiscovery_tests COMMAND ModelDiscovery_tests)
    set_tests_properties(ModelDiscovery_tests PROPERTIES TIMEOUT 120)

    # L1-4b: the adapter composed with the PRODUCT HttpClient against this test's own loopback listeners (Winsock; the
    # target exists on Windows only). No Ollama, no external address.
    if(WIN32 AND TARGET AIOrchestrator_Runtime)
        add_executable(ModelDiscoveryLoopback_tests
            tests/Unit/ModelDiscoveryLoopbackTests.cpp
        )
        target_compile_features(ModelDiscoveryLoopback_tests PRIVATE cxx_std_20)
        target_include_directories(ModelDiscoveryLoopback_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles
            ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/backend)
        target_link_libraries(ModelDiscoveryLoopback_tests PRIVATE
            AIOrchestrator::BackendRuntime AIOrchestrator::Application AIOrchestrator::Runtime)
        ai_orchestrator_configure_target(ModelDiscoveryLoopback_tests)
        add_test(NAME ModelDiscoveryLoopback_tests COMMAND ModelDiscoveryLoopback_tests)
        set_tests_properties(ModelDiscoveryLoopback_tests PROPERTIES TIMEOUT 180)
    endif()

    # L1-4c: ONE request through BackendRuntime::modelDiscovery() of a real runtime (own temporary database) against this
    # test's own loopback listener. Windows only (Winsock fixture): elsewhere the target does not exist, it is never an empty pass.
    if(WIN32 AND AI_ORCHESTRATOR_BUILD_PERSISTENCE_TESTS)
        add_executable(ModelDiscoveryRuntimeLoopback_tests
            tests/Unit/ModelDiscoveryRuntimeLoopbackTests.cpp
        )
        target_compile_features(ModelDiscoveryRuntimeLoopback_tests PRIVATE cxx_std_20)
        target_link_libraries(ModelDiscoveryRuntimeLoopback_tests PRIVATE
            AIOrchestrator::BackendRuntime AIOrchestrator::Application ws2_32)
        ai_orchestrator_configure_target(ModelDiscoveryRuntimeLoopback_tests)
        add_test(NAME ModelDiscoveryRuntimeLoopback_tests COMMAND ModelDiscoveryRuntimeLoopback_tests)
        set_tests_properties(ModelDiscoveryRuntimeLoopback_tests PROPERTIES TIMEOUT 180)
    endif()

    # L3-a: the REAL ChatService + the product RealProviderClientFactory + the product HttpClient against this test's own loopback
    # Winsock listener (127.0.0.1, OS-chosen port) over an isolated temporary SQLite database. Windows only: elsewhere the target
    # does not exist, it is never an empty pass. No Ollama, no port 11434/11435, no owner profile, no OS credential store.
    if(WIN32 AND AI_ORCHESTRATOR_BUILD_PERSISTENCE_TESTS)
        add_executable(LocalChatLoopback_tests
            tests/Unit/LocalChatLoopbackTests.cpp
            tests/Unit/LocalChatLoopbackServer.cpp
        )
        target_compile_features(LocalChatLoopback_tests PRIVATE cxx_std_20)
        target_link_libraries(LocalChatLoopback_tests PRIVATE
            AIOrchestrator::BackendRuntime AIOrchestrator::Application AIOrchestrator::Persistence AIOrchestrator::Runtime ws2_32)
        ai_orchestrator_configure_target(LocalChatLoopback_tests)
        add_test(NAME LocalChatLoopback_tests COMMAND LocalChatLoopback_tests)
        set_tests_properties(LocalChatLoopback_tests PROPERTIES TIMEOUT 240)
    endif()

endif()

# L1-4c: the composition of the discovery port in BackendRuntime (accessor, ownership, the shared gate, the fixed error of a build
# without real providers). The same source runs with the real adapter (AI_ORCHESTRATOR_BUILD_REAL_PROVIDERS ON) and without it; the
# expectation comes from the build option through a PRIVATE definition of this target only (nothing is exported). No network and no
# OS credential store; it does not need the HTTP runtime.
if(AI_ORCHESTRATOR_BUILD_PERSISTENCE_TESTS AND TARGET AIOrchestrator_BackendRuntime)
    add_executable(ModelDiscoveryRuntime_tests
        tests/Unit/ModelDiscoveryRuntimeTests.cpp
    )
    target_compile_features(ModelDiscoveryRuntime_tests PRIVATE cxx_std_20)
    target_link_libraries(ModelDiscoveryRuntime_tests PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application)
    if(AI_ORCHESTRATOR_BUILD_REAL_PROVIDERS)
        target_compile_definitions(ModelDiscoveryRuntime_tests PRIVATE AIO_TEST_EXPECT_REAL_PROVIDERS=1)
    else()
        target_compile_definitions(ModelDiscoveryRuntime_tests PRIVATE AIO_TEST_EXPECT_REAL_PROVIDERS=0)
    endif()
    ai_orchestrator_configure_target(ModelDiscoveryRuntime_tests)
    add_test(NAME ModelDiscoveryRuntime_tests COMMAND ModelDiscoveryRuntime_tests)
    set_tests_properties(ModelDiscoveryRuntime_tests PROPERTIES TIMEOUT 120)
endif()

# Pure contract of the real-provider translation seam. It has no CURL or
# credential dependency and therefore remains testable when the production
# adapter itself is disabled in this build configuration.
add_executable(ProviderClientTranslation_tests
    tests/Unit/ProviderClientTranslationTests.cpp
)
target_compile_features(ProviderClientTranslation_tests PRIVATE cxx_std_20)
target_link_libraries(ProviderClientTranslation_tests PRIVATE AIOrchestrator::Application)
ai_orchestrator_configure_target(ProviderClientTranslation_tests)
add_test(NAME ProviderClientTranslation_tests COMMAND ProviderClientTranslation_tests)

# --- Real OpenAI/Anthropic IProviderAgentSession adapters ------------------
# Off by default: linking it pulls in AIOrchestrator::Runtime (and therefore
# CURL) as a BackendRuntime implementation detail. Requires both
# AI_ORCHESTRATOR_BUILD_PERSISTENCE (for AIOrchestrator_BackendRuntime) and
# AI_ORCHESTRATOR_BUILD_RUNTIME (for AIOrchestrator_Runtime/HttpClient/
# nlohmann::json) to already be ON.
option(
    AI_ORCHESTRATOR_BUILD_REAL_AGENT_SESSIONS
    "Build the OpenAI/Anthropic-backed IProviderAgentSessionFactory adapter (requires AI_ORCHESTRATOR_BUILD_RUNTIME and AI_ORCHESTRATOR_BUILD_PERSISTENCE)"
    OFF
)

if(AI_ORCHESTRATOR_BUILD_REAL_AGENT_SESSIONS)
    if(NOT TARGET AIOrchestrator_BackendRuntime)
        message(FATAL_ERROR
            "AI_ORCHESTRATOR_BUILD_REAL_AGENT_SESSIONS requires AI_ORCHESTRATOR_BUILD_PERSISTENCE=ON."
        )
    endif()
    if(NOT TARGET AIOrchestrator_Runtime)
        message(FATAL_ERROR
            "AI_ORCHESTRATOR_BUILD_REAL_AGENT_SESSIONS requires AI_ORCHESTRATOR_BUILD_RUNTIME=ON."
        )
    endif()

    target_sources(AIOrchestrator_BackendRuntime PRIVATE
        sourceFiles/providers/OpenAIAgentSession.cpp
        sourceFiles/providers/AnthropicAgentSession.cpp
        sourceFiles/providers/OpenAICompatibleAgentCodec.cpp
        sourceFiles/providers/OpenAICompatibleAgentSession.cpp
        sourceFiles/providers/RealProviderAgentSessionFactory.cpp
        sourceFiles/providers/ModelAdmittingAgentSessionFactory.cpp
        sourceFiles/providers/PinnedAgentSession.cpp
        sourceFiles/providers/ToolArgumentValidation.cpp
    )
    # PRIVATE: CURL must never become part of BackendRuntime's public link interface.
    target_link_libraries(AIOrchestrator_BackendRuntime PRIVATE AIOrchestrator::Runtime)
    target_compile_definitions(AIOrchestrator_BackendRuntime PRIVATE AI_ORCHESTRATOR_HAVE_REAL_AGENT_SESSIONS=1)

    # L4-b (F): the production RealProviderAgentSessionFactory for the local / openai_compatible kinds (resolution, address and key rules,
    # refusals) with an in-memory repository and a counting credential store. No network: only requests that never leave the process.
    add_executable(RealProviderAgentSessionFactory_tests
        tests/Unit/RealProviderAgentSessionFactoryTests.cpp
    )
    target_compile_features(RealProviderAgentSessionFactory_tests PRIVATE cxx_std_20)
    target_link_libraries(RealProviderAgentSessionFactory_tests PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application)
    ai_orchestrator_configure_target(RealProviderAgentSessionFactory_tests)
    add_test(NAME RealProviderAgentSessionFactory_tests COMMAND RealProviderAgentSessionFactory_tests)
    set_tests_properties(RealProviderAgentSessionFactory_tests PROPERTIES TIMEOUT 120)

    # P2-1: the request-slot registry, the slot-gated HTTP decorator, the B1 consequence in the compatible session, the chat provider and the
    # two real factories over a controllable fake IHttpClient (latches, no sleeps, no network, no database). Every blocking case has an
    # explicit cancel or release and joins its threads; the CTest TIMEOUT below is the outer bound only.
    add_executable(RequestSlotRegistry_tests
        tests/Unit/RequestSlotRegistryTests.cpp
    )
    target_compile_features(RequestSlotRegistry_tests PRIVATE cxx_std_20)
    target_link_libraries(RequestSlotRegistry_tests PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application AIOrchestrator::Runtime)
    ai_orchestrator_configure_target(RequestSlotRegistry_tests)
    add_test(NAME RequestSlotRegistry_tests COMMAND RequestSlotRegistry_tests)
    set_tests_properties(RequestSlotRegistry_tests PROPERTIES TIMEOUT 120)

    # L4-h A2: the per-model agent-tool admission enforcement (ModelAdmittingAgentSessionFactory + PinnedAgentSession) over the real in-memory
    # catalog and service of A1 and a controlled inner factory/session. No file, HTTP, OS credential store or Qt; its own main.
    add_executable(ModelAgentAdmission_tests
        tests/Unit/ModelAgentAdmissionTests.cpp
    )
    target_compile_features(ModelAgentAdmission_tests PRIVATE cxx_std_20)
    target_link_libraries(ModelAgentAdmission_tests PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application)
    ai_orchestrator_configure_target(ModelAgentAdmission_tests)
    add_test(NAME ModelAgentAdmission_tests COMMAND ModelAgentAdmission_tests)
    set_tests_properties(ModelAgentAdmission_tests PROPERTIES TIMEOUT 120)

    # L4-d: the explicit ValidateInApplication schema policy of the compatible session and of the production factory over a counting fake
    # IHttpClient (no socket, no file system, no database). The REAL product tool definitions are only built in memory. BackendRuntime
    # carries the session, the codec, the validator and the factory; Runtime only supplies the JSON header the test itself uses.
    add_executable(OpenAICompatibleValidatedSession_tests
        tests/Unit/OpenAICompatibleValidatedSessionTests.cpp
    )
    target_compile_features(OpenAICompatibleValidatedSession_tests PRIVATE cxx_std_20)
    target_link_libraries(OpenAICompatibleValidatedSession_tests PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application AIOrchestrator::Runtime)
    ai_orchestrator_configure_target(OpenAICompatibleValidatedSession_tests)
    add_test(NAME OpenAICompatibleValidatedSession_tests COMMAND OpenAICompatibleValidatedSession_tests)
    set_tests_properties(OpenAICompatibleValidatedSession_tests PROPERTIES TIMEOUT 120)

    # R1-B/C 3c: the synchronous RoleLoopProbeRunner. Part A drives it with a fake session over the real in-memory catalog; part B uses the REAL
    # OpenAICompatibleAgentSession (ValidateInApplication) over a scripted transport and the REAL ModelAdmittingAgentSessionFactory. No network,
    # no file system, no threads.
    add_executable(RoleLoopProbeRunner_tests
        tests/Unit/RoleLoopProbeRunnerTests.cpp
    )
    target_compile_features(RoleLoopProbeRunner_tests PRIVATE cxx_std_20)
    target_link_libraries(RoleLoopProbeRunner_tests PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application AIOrchestrator::Runtime)
    ai_orchestrator_configure_target(RoleLoopProbeRunner_tests)
    add_test(NAME RoleLoopProbeRunner_tests COMMAND RoleLoopProbeRunner_tests)
    set_tests_properties(RoleLoopProbeRunner_tests PROPERTIES TIMEOUT 120)

    # R1-B/C 3d.1: the deadline / cancellation layer of the role-loop probe. Part D1 tests the layer with a manual clock and timer, D2 drives the
    # runner with a fake session, D3 uses the REAL adapter behind the REAL admitting factory and a REAL request-slot registry (the barrier after the
    # slot was granted), D4 is a short production smoke with the real clock and watchdog thread. No network, no file system.
    add_executable(RoleLoopProbeDeadline_tests
        tests/Unit/RoleLoopProbeDeadlineTests.cpp
    )
    target_compile_features(RoleLoopProbeDeadline_tests PRIVATE cxx_std_20)
    target_link_libraries(RoleLoopProbeDeadline_tests PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application AIOrchestrator::Runtime)
    ai_orchestrator_configure_target(RoleLoopProbeDeadline_tests)
    add_test(NAME RoleLoopProbeDeadline_tests COMMAND RoleLoopProbeDeadline_tests)
    set_tests_properties(RoleLoopProbeDeadline_tests PROPERTIES TIMEOUT 120)

    # R1-B/C 3d.2: the in-memory result store (freshness by both gates and the settings, generations, capacity, stale latch) and the ticket
    # coordinator (newest request wins, one runner call at a time, deadline from the acceptance, late results dropped). Controlled barriers order
    # the races; no network, no file system.
    add_executable(RoleLoopProbeStore_tests
        tests/Unit/RoleLoopProbeStoreTests.cpp
    )
    target_compile_features(RoleLoopProbeStore_tests PRIVATE cxx_std_20)
    target_link_libraries(RoleLoopProbeStore_tests PRIVATE AIOrchestrator::BackendRuntime AIOrchestrator::Application AIOrchestrator::Runtime)
    ai_orchestrator_configure_target(RoleLoopProbeStore_tests)
    add_test(NAME RoleLoopProbeStore_tests COMMAND RoleLoopProbeStore_tests)
    set_tests_properties(RoleLoopProbeStore_tests PROPERTIES TIMEOUT 120)

    # L4-c: the pure, bounded tool-argument validator against literal cases AND the REAL product schemas (default read-only ToolRegistry,
    # propose/verification/no-change/scope/diagnostic definitions, the Planner terminals and the draft schema, single and roster), which are
    # only built in memory. Compiles the validator directly like the session test targets (no BackendRuntime linkage); plain C++20, no Qt,
    # no HTTP, no SQLite, no temporary directories. It does not wire the validator into any session, factory or Run.
    add_executable(ToolArgumentValidation_tests
        sourceFiles/providers/ToolArgumentValidation.cpp
        tests/Unit/ToolArgumentValidationTests.cpp
    )
    target_compile_features(ToolArgumentValidation_tests PRIVATE cxx_std_20)
    target_link_libraries(ToolArgumentValidation_tests PRIVATE AIOrchestrator::Runtime AIOrchestrator::Application)
    ai_orchestrator_configure_target(ToolArgumentValidation_tests)
    add_test(NAME ToolArgumentValidation_tests COMMAND ToolArgumentValidation_tests)
    set_tests_properties(ToolArgumentValidation_tests PROPERTIES TIMEOUT 120)

    # R1-B/C 3a: the pure role-loop scenario (synthetic read -> result under the same call id -> the role's real terminal tool) and the shared
    # output-limit formulas. The validator is compiled in directly like the target above so the REAL Planner and Worker schemas can check the
    # literal final arguments; no session, no HTTP, no catalog, no Run, no file system, no SQLite, no threads.
    add_executable(RoleLoopProbeScenario_tests
        sourceFiles/providers/ToolArgumentValidation.cpp
        tests/Unit/RoleLoopProbeScenarioTests.cpp
    )
    target_compile_features(RoleLoopProbeScenario_tests PRIVATE cxx_std_20)
    target_link_libraries(RoleLoopProbeScenario_tests PRIVATE AIOrchestrator::Runtime AIOrchestrator::Application)
    ai_orchestrator_configure_target(RoleLoopProbeScenario_tests)
    add_test(NAME RoleLoopProbeScenario_tests COMMAND RoleLoopProbeScenario_tests)
    set_tests_properties(RoleLoopProbeScenario_tests PROPERTIES TIMEOUT 120)

    # D3-1: the pure request-size advisory (byte-count estimator, the Unknown/WindowUnknown/Within/Near/Exceeds states, the report line and
    # the per-session accumulator) over literal numbers. Plain C++20: no session, HTTP, Qt, SQLite or temporary file.
    add_executable(AgentRequestSizeAdvisory_tests
        tests/Unit/AgentRequestSizeAdvisoryTests.cpp
    )
    target_compile_features(AgentRequestSizeAdvisory_tests PRIVATE cxx_std_20)
    target_link_libraries(AgentRequestSizeAdvisory_tests PRIVATE AIOrchestrator::Application AIOrchestrator::Runtime)
    ai_orchestrator_configure_target(AgentRequestSizeAdvisory_tests)
    add_test(NAME AgentRequestSizeAdvisory_tests COMMAND AgentRequestSizeAdvisory_tests)
    set_tests_properties(AgentRequestSizeAdvisory_tests PROPERTIES TIMEOUT 120)

    # L4-b (L): the REAL AgentToolTurnLoopRunner + AgentToolExecutionService + FilesystemWorkspaceToolExecutor + the production session
    # factory + the product HttpClient against this test's own Winsock loopback stand (the accepted LocalChatLoopbackServer, compiled in).
    # Windows only: elsewhere the target does not exist, it is never an empty pass.
    if(WIN32)
        add_executable(LocalAgentTurnLoopLoopback_tests
            tests/Unit/LocalAgentTurnLoopLoopbackTests.cpp
            tests/Unit/LocalChatLoopbackServer.cpp
        )
        target_compile_features(LocalAgentTurnLoopLoopback_tests PRIVATE cxx_std_20)
        target_link_libraries(LocalAgentTurnLoopLoopback_tests PRIVATE
            AIOrchestrator::BackendRuntime AIOrchestrator::Application AIOrchestrator::Persistence AIOrchestrator::Runtime ws2_32)
        ai_orchestrator_configure_target(LocalAgentTurnLoopLoopback_tests)
        add_test(NAME LocalAgentTurnLoopLoopback_tests COMMAND LocalAgentTurnLoopLoopback_tests)
        set_tests_properties(LocalAgentTurnLoopLoopback_tests PROPERTIES TIMEOUT 240)

        # P2-1: the REAL BackendRuntime on its own temporary SQLite database: the real LocalRequestLimitService sets a limit, the real
        # agentSessionFactory and the real ChatService (through the runtime's production client factory) share ONE request queue against
        # this test's own Winsock loopback listener (an OS-chosen port). No Ollama, no port 11434/11435, no owner profile or database.
        add_executable(LocalRequestLimitRuntime_tests
            tests/Unit/LocalRequestLimitRuntimeTests.cpp
            tests/Unit/LocalChatLoopbackServer.cpp
        )
        target_compile_features(LocalRequestLimitRuntime_tests PRIVATE cxx_std_20)
        target_include_directories(LocalRequestLimitRuntime_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles/infrastructure/sqlite)
        target_link_libraries(LocalRequestLimitRuntime_tests PRIVATE
            AIOrchestrator::BackendRuntime AIOrchestrator::Application AIOrchestrator::Persistence AIOrchestrator::Runtime ${AIOrchestrator_Sqlite3_Target} ws2_32)
        ai_orchestrator_configure_target(LocalRequestLimitRuntime_tests)
        add_test(NAME LocalRequestLimitRuntime_tests COMMAND LocalRequestLimitRuntime_tests)
        set_tests_properties(LocalRequestLimitRuntime_tests PROPERTIES TIMEOUT 120)
    endif()
endif()

if(AI_ORCHESTRATOR_BUILD_RUNTIME)
# Network-free fixture tests for the OpenAI and Anthropic agent session adapters.
# Compiles the session .cpp files directly so no BackendRuntime linkage is needed.
# Added inside the AI_ORCHESTRATOR_BUILD_RUNTIME guard because the session files
# depend on nlohmann::json which arrives transitively through AIOrchestrator::Runtime.
add_executable(AIOrchestrator_AgentSession_tests
    sourceFiles/providers/OpenAIAgentSession.cpp
    sourceFiles/providers/AnthropicAgentSession.cpp
    tests/Unit/AgentSessionTestMain.cpp
    tests/Unit/OpenAIAgentSessionTests.cpp
    tests/Unit/AnthropicAgentSessionTests.cpp
    tests/Unit/StrictSchemaContractTests.cpp
)
target_compile_features(AIOrchestrator_AgentSession_tests PRIVATE cxx_std_20)
target_link_libraries(AIOrchestrator_AgentSession_tests
    PRIVATE
        AIOrchestrator::Runtime
        AIOrchestrator::Application
)
ai_orchestrator_configure_target(AIOrchestrator_AgentSession_tests)
add_test(NAME AIOrchestrator_AgentSession_tests COMMAND AIOrchestrator_AgentSession_tests)

# L4-a: the OpenAI-compatible (Chat Completions) agent session over a scripted fake IHttpClient. Compiles its two implementation
# files directly like the target above (no BackendRuntime linkage, no Runtime -> Application dependency); plain C++20, no network,
# no Qt, no SQLite. The product session factory does not route to it yet.
add_executable(OpenAICompatibleAgentSession_tests
    sourceFiles/providers/OpenAICompatibleAgentCodec.cpp
    sourceFiles/providers/OpenAICompatibleAgentSession.cpp
    sourceFiles/providers/ToolArgumentValidation.cpp
    tests/Unit/OpenAICompatibleAgentSessionTests.cpp
)
target_compile_features(OpenAICompatibleAgentSession_tests PRIVATE cxx_std_20)
target_link_libraries(OpenAICompatibleAgentSession_tests
    PRIVATE
        AIOrchestrator::Runtime
        AIOrchestrator::Application
)
ai_orchestrator_configure_target(OpenAICompatibleAgentSession_tests)
add_test(NAME OpenAICompatibleAgentSession_tests COMMAND OpenAICompatibleAgentSession_tests)
set_tests_properties(OpenAICompatibleAgentSession_tests PROPERTIES TIMEOUT 120)

# Manual smoke test: real network calls. Not part of CTest.
# Only builds when AI_ORCHESTRATOR_BUILD_RUNTIME is ON.
add_executable(AgentSessionSmokeTest
    sourceFiles/providers/OpenAIAgentSession.cpp
    sourceFiles/providers/AnthropicAgentSession.cpp
    tests/Manual/AgentSessionSmokeTest.cpp
)
target_compile_features(AgentSessionSmokeTest PRIVATE cxx_std_20)
target_link_libraries(AgentSessionSmokeTest
    PRIVATE
        AIOrchestrator::Runtime
        AIOrchestrator::Application
)
ai_orchestrator_configure_target(AgentSessionSmokeTest)

if(MINGW)
    target_link_options(AIOrchestrator_AgentSession_tests PRIVATE -static)
    target_link_options(AgentSessionSmokeTest PRIVATE -static)
endif()
# Product HttpClient + libcurl composition tests (loopback connect guard, proxy switch, typed failures, retry control).
# They use the tests' own loopback listeners and the private test seams of sourceFiles/http/detail; Winsock only,
# so the target exists on Windows only (no no-op stand-in on other platforms).
if(WIN32)
    add_executable(HttpClientLoopbackPolicy_tests
        tests/Unit/HttpClientLoopbackPolicyTests.cpp
    )
    target_compile_features(HttpClientLoopbackPolicy_tests PRIVATE cxx_std_20)
    target_include_directories(HttpClientLoopbackPolicy_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles)
    target_link_libraries(HttpClientLoopbackPolicy_tests PRIVATE AIOrchestrator::Runtime)
    ai_orchestrator_configure_target(HttpClientLoopbackPolicy_tests)
    add_test(NAME HttpClientLoopbackPolicy_tests COMMAND HttpClientLoopbackPolicy_tests)
    set_tests_properties(HttpClientLoopbackPolicy_tests PROPERTIES TIMEOUT 180)

    # Response body limit (T3): receiver arithmetic, real framing/abort scenarios, retry interaction.
    add_executable(HttpClientResponseLimit_tests
        tests/Unit/HttpClientResponseLimitTests.cpp
    )
    target_compile_features(HttpClientResponseLimit_tests PRIVATE cxx_std_20)
    target_include_directories(HttpClientResponseLimit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sourceFiles)
    target_link_libraries(HttpClientResponseLimit_tests PRIVATE AIOrchestrator::Runtime)
    ai_orchestrator_configure_target(HttpClientResponseLimit_tests)
    add_test(NAME HttpClientResponseLimit_tests COMMAND HttpClientResponseLimit_tests)
    set_tests_properties(HttpClientResponseLimit_tests PROPERTIES TIMEOUT 180)
endif()
endif() # AI_ORCHESTRATOR_BUILD_RUNTIME (agent session tests block)
