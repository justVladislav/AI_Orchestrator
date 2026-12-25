qt_add_library(AIOrchestrator_Backend STATIC
    src/BackendBridge.cpp
    src/ProjectController.cpp
    src/ProjectVerificationSetupController.cpp
    src/ProjectOutputApprovalController.cpp
    src/ProjectListModel.cpp
    src/TaskController.cpp
    src/TaskListModel.cpp
    src/RunController.cpp
    src/RunListModel.cpp
    src/RunStageModel.cpp
    src/ArtifactListModel.cpp
    src/RunWarningListModel.cpp
    src/WorkspaceContextController.cpp
    src/ProviderCatalogController.cpp
    src/ProviderConnectionController.cpp
    src/ProviderConnectionView.cpp
    src/ProviderModelBrowser.cpp
    src/ProviderAddressAdvisor.cpp
    src/LocalRequestLimitController.cpp
    src/RoleLoopProbeController.cpp
    src/ProviderListModel.cpp
    src/ModelAgentAdmissionProjection.cpp
    src/ModelContextDeclarationProjection.cpp
    src/ModelListModel.cpp
    src/ExecutionProfileController.cpp
    src/ExecutionProfileListModel.cpp
    src/RunDraftController.cpp
    src/RunDraftListModel.cpp
    src/CredentialController.cpp
    src/ChatController.cpp
    src/ChatCostProjection.cpp
    src/ExecutionAnalyticsController.cpp
    src/ProviderExecutionAnalyticsModel.cpp
    src/ProjectCostProjection.cpp
    src/ProjectCostProviderModel.cpp
    src/ProjectCostController.cpp
    src/ComparisonController.cpp
    src/ComparisonCostProjection.cpp
    src/ComparisonSessionListModel.cpp
    src/ComparisonResultListModel.cpp
    src/AgentSessionController.cpp
    src/AgentTurnListModel.cpp
    src/AgentToolCallListModel.cpp
    src/AgentProposalListModel.cpp
    src/ManifestController.cpp
    src/ManifestVerificationManualHandoffController.cpp
    src/OutcomeBriefController.cpp
    src/SettingsController.cpp
    src/ProjectMemoryController.cpp
    src/ProjectMemoryOutcomeProjection.cpp
    src/CompactionCoverageProjection.cpp
    src/CompactionIntentRecoveryProjection.cpp
    src/CompactionIntentRecoveryController.cpp
    src/ProjectContextController.cpp
    src/PromptWorkshopController.cpp
    src/FollowUpPlanController.cpp
    include/ai/ui/BackendBridge.hpp
    include/ai/ui/ProjectController.hpp
    include/ai/ui/ProjectVerificationSetupController.hpp
    include/ai/ui/ProjectOutputApprovalController.hpp
    include/ai/ui/ProjectListModel.hpp
    include/ai/ui/TaskController.hpp
    include/ai/ui/TaskListModel.hpp
    include/ai/ui/RunController.hpp
    include/ai/ui/RunListModel.hpp
    include/ai/ui/RunStageModel.hpp
    include/ai/ui/ArtifactListModel.hpp
    include/ai/ui/RunWarningListModel.hpp
    include/ai/ui/WorkspaceContextController.hpp
    include/ai/ui/ProviderCatalogController.hpp
    include/ai/ui/ProviderConnectionController.hpp
    include/ai/ui/ProviderConnectionView.hpp
    include/ai/ui/ProviderModelBrowser.hpp
    include/ai/ui/ProviderAddressAdvisor.hpp
    include/ai/ui/LocalRequestLimitController.hpp
    include/ai/ui/RoleLoopProbeController.hpp
    include/ai/ui/ProviderListModel.hpp
    include/ai/ui/ModelAgentAdmissionProjection.hpp
    include/ai/ui/ModelContextDeclarationProjection.hpp
    include/ai/ui/ModelListModel.hpp
    include/ai/ui/ExecutionProfileController.hpp
    include/ai/ui/ExecutionProfileListModel.hpp
    include/ai/ui/RunDraftController.hpp
    include/ai/ui/RunDraftListModel.hpp
    include/ai/ui/CredentialController.hpp
    include/ai/ui/ChatController.hpp
    include/ai/ui/ChatCostProjection.hpp
    include/ai/ui/ExecutionAnalyticsController.hpp
    include/ai/ui/ProviderExecutionAnalyticsModel.hpp
    include/ai/ui/ProjectCostProjection.hpp
    include/ai/ui/ProjectCostProviderModel.hpp
    include/ai/ui/ProjectCostController.hpp
    include/ai/ui/ComparisonController.hpp
    include/ai/ui/ComparisonCostProjection.hpp
    include/ai/ui/ComparisonSessionListModel.hpp
    include/ai/ui/ComparisonResultListModel.hpp
    include/ai/ui/AgentSessionController.hpp
    include/ai/ui/AgentTurnListModel.hpp
    include/ai/ui/AgentToolCallListModel.hpp
    include/ai/ui/AgentProposalListModel.hpp
    include/ai/ui/ManifestController.hpp
    include/ai/ui/OutcomeBriefController.hpp
    include/ai/ui/ManifestVerificationManualHandoffController.hpp
    include/ai/ui/SettingsController.hpp
    include/ai/ui/ProjectMemoryController.hpp
    include/ai/ui/ProjectMemoryOutcomeProjection.hpp
    include/ai/ui/CompactionCoverageProjection.hpp
    include/ai/ui/CompactionIntentRecoveryProjection.hpp
    include/ai/ui/CompactionIntentRecoveryController.hpp
    include/ai/ui/ProjectContextController.hpp
    include/ai/ui/PromptWorkshopController.hpp
    include/ai/ui/FollowUpPlanController.hpp
    include/ai/ui/NextRunPlanVariant.hpp
)

target_include_directories(AIOrchestrator_Backend
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(AIOrchestrator_Backend
    PUBLIC
        Qt6::Core
        AIOrchestrator::BackendRuntime
    PRIVATE
        # QDesktopServices opens only Backend-validated artifact targets; QML
        # never receives or constructs a filesystem path.
        Qt6::Concurrent
        Qt6::Gui
)

# Headless integration test for the Qt/controller boundary. It uses QCoreApplication
# only and therefore does not require a display server or QML scene.
find_package(Qt6 REQUIRED COMPONENTS Network) # Test-owned loopback failure endpoint.
add_executable(AIOrchestrator_QtAdapter_tests
    tests/QtAdapterTests.cpp
    tests/ProjectOutputApprovalControllerTests.cpp
    tests/ProjectMemoryOutcomeProjectionTests.cpp
    tests/ProjectMemoryOutcomeControllerTests.cpp
    tests/ProjectCostQtTests.cpp
    tests/CompactionCoverageQtTests.cpp
    tests/ModelAgentAdmissionQtTests.cpp
    tests/ModelPriceDeclarationQtTests.cpp
    tests/ModelContextDeclarationQtTests.cpp
    tests/LocalRequestLimitQtTests.cpp
)

# Keep the Core-only test runtime away from the GUI executable. A partial Qt
# deployment beside the app changes Qt's plugin root and breaks qwindows loading.
set_target_properties(AIOrchestrator_QtAdapter_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/adapter-tests"
)
target_link_libraries(AIOrchestrator_QtAdapter_tests
    PRIVATE
        AIOrchestrator_Backend
        Qt6::Core
        Qt6::Network
        # Test-only dependency: one recovery fixture deliberately writes a
        # raw Running row to simulate a crashed prior process. Production UI
        # code depends only on BackendRuntime.
        AIOrchestrator::Persistence
)
# AG-18.4A hardening: lets a test statically prove a specific string (e.g.
# "Create setup Run") never appears in the real deployed QML source, rather
# than only asserting the renamed Qt property/action names.
target_compile_definitions(AIOrchestrator_QtAdapter_tests PRIVATE
    AI_ORCHESTRATOR_QML_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../qml"
)
# L4-h C1: ModelAgentAdmissionQtTests.cpp checks the runtime getter against the SAME precondition the A2 helper has (real agent adapters
# compiled in). The definition only mirrors the option; it never switches anything on.
if(AI_ORCHESTRATOR_BUILD_REAL_AGENT_SESSIONS)
    target_compile_definitions(AIOrchestrator_QtAdapter_tests PRIVATE AIO_TEST_REAL_AGENT_SESSIONS=1)
endif()
# A1-min: ProjectCostQtTests.cpp runs the real services over the scripted sources of the core test directory
# (ProjectCostTestSupport.hpp), the same way the follow-up Qt tests use the core fixtures.
target_include_directories(AIOrchestrator_QtAdapter_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../First_AI_Agents/First_AI_Agents/tests/Unit"
)

# Make the test directly runnable outside Qt Creator on Windows.
add_custom_command(TARGET AIOrchestrator_QtAdapter_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Core>"
        "$<TARGET_FILE_DIR:AIOrchestrator_QtAdapter_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Gui>"
        "$<TARGET_FILE_DIR:AIOrchestrator_QtAdapter_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>"
        "$<TARGET_FILE_DIR:AIOrchestrator_QtAdapter_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Network>"
        "$<TARGET_FILE_DIR:AIOrchestrator_QtAdapter_tests>"
)

add_test(
    NAME AIOrchestrator_QtAdapter_tests
    COMMAND AIOrchestrator_QtAdapter_tests
)

# PC-1D: the asynchronous Project Context preview controller, on a real BackendBridge / BackendRuntime over a
# disposable SQLite database. Own executable (require()-based) so it stays small and fast.
add_executable(AIOrchestrator_ProjectContextController_tests
    tests/ProjectContextControllerTests.cpp
)
set_target_properties(AIOrchestrator_ProjectContextController_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/project-context-tests"
)
target_link_libraries(AIOrchestrator_ProjectContextController_tests
    PRIVATE
        AIOrchestrator_Backend
        Qt6::Core
)
target_compile_definitions(AIOrchestrator_ProjectContextController_tests PRIVATE
    AI_ORCHESTRATOR_QML_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../qml"
)
add_custom_command(TARGET AIOrchestrator_ProjectContextController_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Core>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProjectContextController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Gui>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProjectContextController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProjectContextController_tests>"
)
add_test(
    NAME AIOrchestrator_ProjectContextController_tests
    COMMAND AIOrchestrator_ProjectContextController_tests
)

# PC-3C: the Prompt Workshop controller and the per-message plan state, on a real BackendBridge / BackendRuntime over
# a disposable SQLite database. Own executable (require()-based) so it stays small and fast.
add_executable(AIOrchestrator_PromptWorkshopController_tests
    tests/PromptWorkshopControllerTests.cpp
)
set_target_properties(AIOrchestrator_PromptWorkshopController_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/prompt-workshop-tests"
)
target_link_libraries(AIOrchestrator_PromptWorkshopController_tests
    PRIVATE
        AIOrchestrator_Backend
        Qt6::Core
        # Test-only: chat messages are seeded through a second connection (no provider can write a model reply).
        AIOrchestrator::Persistence
)
add_custom_command(TARGET AIOrchestrator_PromptWorkshopController_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Core>"
        "$<TARGET_FILE_DIR:AIOrchestrator_PromptWorkshopController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Gui>"
        "$<TARGET_FILE_DIR:AIOrchestrator_PromptWorkshopController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>"
        "$<TARGET_FILE_DIR:AIOrchestrator_PromptWorkshopController_tests>"
)
add_test(
    NAME AIOrchestrator_PromptWorkshopController_tests
    COMMAND AIOrchestrator_PromptWorkshopController_tests
)

# PC-4D: the Qt boundary of the read-only Outcome block (OutcomeBriefController): the shape of its map for every availability, when
# briefChanged() is announced, the selection and the trailing re-read, and the bridge wiring on a real BackendBridge / BackendRuntime over
# a disposable SQLite database. Own executable (require()-based) so it stays small and fast.
add_executable(AIOrchestrator_OutcomeBriefController_tests
    tests/OutcomeBriefControllerTests.cpp
)
set_target_properties(AIOrchestrator_OutcomeBriefController_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/outcome-brief-tests"
)
target_link_libraries(AIOrchestrator_OutcomeBriefController_tests
    PRIVATE
        AIOrchestrator_Backend
        Qt6::Core
        # Test-only: the finished Run is seeded through a second connection (no provider can produce one).
        AIOrchestrator::Persistence
)
add_custom_command(TARGET AIOrchestrator_OutcomeBriefController_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Core>"
        "$<TARGET_FILE_DIR:AIOrchestrator_OutcomeBriefController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Gui>"
        "$<TARGET_FILE_DIR:AIOrchestrator_OutcomeBriefController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>"
        "$<TARGET_FILE_DIR:AIOrchestrator_OutcomeBriefController_tests>"
)
add_test(
    NAME AIOrchestrator_OutcomeBriefController_tests
    COMMAND AIOrchestrator_OutcomeBriefController_tests
)

# PC-5D: the Qt boundary of the opt-in paid next-Run composer (FollowUpPlanController): every map it returns, the asynchronous contract
# (one at a time, results through operationFinished, the polled status line), that it can neither start a Run nor call a provider, the
# guest refusal, and the wiring on a real BackendBridge. It is driven over the Backend fixtures of the follow-up service tests (a scripted
# source reader and provider over the real in-memory repositories), so those headers are used from the core test directory.
add_executable(AIOrchestrator_FollowUpPlanController_tests
    tests/FollowUpPlanControllerTests.cpp
)
set_target_properties(AIOrchestrator_FollowUpPlanController_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/follow-up-plan-tests"
)
target_include_directories(AIOrchestrator_FollowUpPlanController_tests
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../../First_AI_Agents/First_AI_Agents/tests/Unit"
)
target_compile_features(AIOrchestrator_FollowUpPlanController_tests PRIVATE cxx_std_20)
target_link_libraries(AIOrchestrator_FollowUpPlanController_tests
    PRIVATE
        AIOrchestrator_Backend
        Qt6::Core
        # Test-only: the real-bridge scenario seeds a finished Run through a second connection (no provider can produce one).
        AIOrchestrator::Persistence
)
add_custom_command(TARGET AIOrchestrator_FollowUpPlanController_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Core>"
        "$<TARGET_FILE_DIR:AIOrchestrator_FollowUpPlanController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Gui>"
        "$<TARGET_FILE_DIR:AIOrchestrator_FollowUpPlanController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>"
        "$<TARGET_FILE_DIR:AIOrchestrator_FollowUpPlanController_tests>"
)
add_test(
    NAME AIOrchestrator_FollowUpPlanController_tests
    COMMAND AIOrchestrator_FollowUpPlanController_tests
)

# R1-B/C 4b: the Qt boundary of the explicit role-loop check (RoleLoopProbeController): the projected maps, one worker at a time with the newest
# ticket winning, the non-blocking cancelAll, the destructor that waits for the running call, and the wiring on a real BackendBridge.
# Headless (QCoreApplication and the event loop only). The session factory is a fake that refuses or blocks: no network, no credential store,
# no real model. The Backend itself is proven by RoleLoopProbeRunner_tests / RoleLoopProbeStore_tests.
add_executable(AIOrchestrator_RoleLoopProbeController_tests
    tests/RoleLoopProbeControllerTests.cpp
)
set_target_properties(AIOrchestrator_RoleLoopProbeController_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/role-loop-probe-tests"
)
target_compile_features(AIOrchestrator_RoleLoopProbeController_tests PRIVATE cxx_std_20)
target_link_libraries(AIOrchestrator_RoleLoopProbeController_tests
    PRIVATE
        AIOrchestrator_Backend
        Qt6::Core
)
add_custom_command(TARGET AIOrchestrator_RoleLoopProbeController_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Core>"
        "$<TARGET_FILE_DIR:AIOrchestrator_RoleLoopProbeController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Gui>"
        "$<TARGET_FILE_DIR:AIOrchestrator_RoleLoopProbeController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>"
        "$<TARGET_FILE_DIR:AIOrchestrator_RoleLoopProbeController_tests>"
)
add_test(
    NAME AIOrchestrator_RoleLoopProbeController_tests
    COMMAND AIOrchestrator_RoleLoopProbeController_tests
)

# L1-5c: the Qt adapter of the connection check (ProviderConnectionController) and its bridge wiring. Headless: QCoreApplication and the
# event loop only (no QML, no GUI scene, no QtTest). The controller is driven over the core fakes (a controllable discovery port, the
# real catalog/credential services over synchronised in-memory repositories, the accepted RealModelDiscovery over a fake IHttpClient), so
# the fake headers are used from the core test directory. No network, no OS credential store, no socket.
add_executable(AIOrchestrator_ProviderConnectionController_tests
    tests/ProviderConnectionControllerTests.cpp
    tests/ProviderConnectionBridgeTests.cpp
)
set_target_properties(AIOrchestrator_ProviderConnectionController_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/provider-connection-tests"
)
target_include_directories(AIOrchestrator_ProviderConnectionController_tests
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../../First_AI_Agents/First_AI_Agents/tests/Unit"
)
target_compile_features(AIOrchestrator_ProviderConnectionController_tests PRIVATE cxx_std_20)
target_link_libraries(AIOrchestrator_ProviderConnectionController_tests
    PRIVATE
        AIOrchestrator_Backend
        Qt6::Core
)
add_custom_command(TARGET AIOrchestrator_ProviderConnectionController_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Core>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProviderConnectionController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Gui>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProviderConnectionController_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProviderConnectionController_tests>"
)
add_test(
    NAME AIOrchestrator_ProviderConnectionController_tests
    COMMAND AIOrchestrator_ProviderConnectionController_tests
)
set_tests_properties(AIOrchestrator_ProviderConnectionController_tests PROPERTIES TIMEOUT 180)

# L1-6b: the read-only model browser (ProviderModelBrowser) over a real connection controller and the real catalog service. Its OWN main and
# its OWN executable: the earlier connection test set and its main are not changed. Headless (QCoreApplication only); the fake headers of
# the core test directory are used as they are. No network, no OS credential store, no socket; the bridge case uses its own temporary files.
add_executable(AIOrchestrator_ProviderModelBrowser_tests
    tests/ProviderModelBrowserMain.cpp
    tests/ProviderModelBrowserTests.cpp
)
set_target_properties(AIOrchestrator_ProviderModelBrowser_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/provider-model-browser-tests"
)
target_include_directories(AIOrchestrator_ProviderModelBrowser_tests
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../../First_AI_Agents/First_AI_Agents/tests/Unit"
)
target_compile_features(AIOrchestrator_ProviderModelBrowser_tests PRIVATE cxx_std_20)
target_link_libraries(AIOrchestrator_ProviderModelBrowser_tests
    PRIVATE
        AIOrchestrator_Backend
        Qt6::Core
)
add_custom_command(TARGET AIOrchestrator_ProviderModelBrowser_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Core>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProviderModelBrowser_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Gui>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProviderModelBrowser_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProviderModelBrowser_tests>"
)
add_test(
    NAME AIOrchestrator_ProviderModelBrowser_tests
    COMMAND AIOrchestrator_ProviderModelBrowser_tests
)
set_tests_properties(AIOrchestrator_ProviderModelBrowser_tests PROPERTIES TIMEOUT 180)

# L1-6c: the stateless address hint (ProviderAddressAdvisor) over the real Application address functions, the real Qt catalog controller and
# service over in-memory repositories, and a real heap bridge. Its OWN main and its OWN executable; no shared test helper and no earlier test
# file is used or changed. Headless (QCoreApplication only); no network, no socket, no OS credential store, no HTTP.
add_executable(AIOrchestrator_ProviderAddressAdvisor_tests
    tests/ProviderAddressAdvisorMain.cpp
    tests/ProviderAddressAdvisorTests.cpp
)
set_target_properties(AIOrchestrator_ProviderAddressAdvisor_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/provider-address-advisor-tests"
)
target_compile_features(AIOrchestrator_ProviderAddressAdvisor_tests PRIVATE cxx_std_20)
target_link_libraries(AIOrchestrator_ProviderAddressAdvisor_tests
    PRIVATE
        AIOrchestrator_Backend
        Qt6::Core
)
add_custom_command(TARGET AIOrchestrator_ProviderAddressAdvisor_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Core>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProviderAddressAdvisor_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Gui>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProviderAddressAdvisor_tests>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>"
        "$<TARGET_FILE_DIR:AIOrchestrator_ProviderAddressAdvisor_tests>"
)
add_test(
    NAME AIOrchestrator_ProviderAddressAdvisor_tests
    COMMAND AIOrchestrator_ProviderAddressAdvisor_tests
)
set_tests_properties(AIOrchestrator_ProviderAddressAdvisor_tests PROPERTIES TIMEOUT 120)

# L1-5d: the product chain Qt -> coordinator -> RealModelDiscovery -> HttpClient against this test's OWN slow loopback server (Winsock),
# to measure the latency of a logical cancel, of the worker drain and of the synchronous destruction of a controller / a bridge while a real
# HTTP response is held open. Registered ONLY on Windows with real providers (the stand is Winsock, the chain needs the real adapter): elsewhere
# the target does not exist - never an empty main reported as a pass. The existing core tests directory is used for the accepted fake headers.
if(WIN32 AND AI_ORCHESTRATOR_BUILD_REAL_PROVIDERS AND TARGET AIOrchestrator_Backend)
    add_executable(AIOrchestrator_ProviderConnectionRuntimeLoopback_tests
        tests/ProviderConnectionRuntimeLoopbackTests.cpp
        tests/ProviderConnectionRuntimeLoopbackServer.cpp
    )
    set_target_properties(AIOrchestrator_ProviderConnectionRuntimeLoopback_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/provider-connection-runtime-loopback-tests"
    )
    target_include_directories(AIOrchestrator_ProviderConnectionRuntimeLoopback_tests
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/../../First_AI_Agents/First_AI_Agents/tests/Unit"
    )
    target_compile_features(AIOrchestrator_ProviderConnectionRuntimeLoopback_tests PRIVATE cxx_std_20)
    target_link_libraries(AIOrchestrator_ProviderConnectionRuntimeLoopback_tests
        PRIVATE
            AIOrchestrator_Backend
            Qt6::Core
            ws2_32
    )
    add_custom_command(TARGET AIOrchestrator_ProviderConnectionRuntimeLoopback_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:Qt6::Core>"
            "$<TARGET_FILE_DIR:AIOrchestrator_ProviderConnectionRuntimeLoopback_tests>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:Qt6::Gui>"
            "$<TARGET_FILE_DIR:AIOrchestrator_ProviderConnectionRuntimeLoopback_tests>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:Qt6::Concurrent>"
            "$<TARGET_FILE_DIR:AIOrchestrator_ProviderConnectionRuntimeLoopback_tests>"
    )
    add_test(
        NAME AIOrchestrator_ProviderConnectionRuntimeLoopback_tests
        COMMAND AIOrchestrator_ProviderConnectionRuntimeLoopback_tests
    )
    set_tests_properties(AIOrchestrator_ProviderConnectionRuntimeLoopback_tests PROPERTIES TIMEOUT 180)
endif()
