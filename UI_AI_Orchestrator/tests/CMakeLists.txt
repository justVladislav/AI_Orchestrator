# Headless QML front-end smoke test: loads the real Main.qml with a real
# BackendBridge and drives ProjectsPage/RunsPage exactly like the UI does.
qt_add_executable(AIOrchestrator_QmlFrontend_tests
    QmlFrontendSmokeTest.cpp
    ProjectMemoryOutcomeQmlTests.cpp
    ProjectCostQmlTests.cpp
    CompactionCoverageQmlTests.cpp
    DraftsPopupReadinessTests.cpp
    ModelAgentAdmissionQmlTests.cpp
    ModelPriceDeclarationQmlTests.cpp
    ModelContextDeclarationQmlTests.cpp
    LocalRequestLimitQmlTests.cpp
)

# Own output directory, isolated from appUI_AI_Orchestrator's deployment root,
# for the same reason AIOrchestrator_QtAdapter_tests keeps its own directory:
# a partial/foreign Qt deployment beside another app can break plugin loading.
set_target_properties(AIOrchestrator_QmlFrontend_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml-frontend-tests"
)

# A1-min: ProjectCostQmlTests.cpp drives the REAL controller over the scripted sources of the core test directory.
target_include_directories(AIOrchestrator_QmlFrontend_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../First_AI_Agents/First_AI_Agents/tests/Unit"
)
target_compile_features(AIOrchestrator_QmlFrontend_tests PRIVATE cxx_std_20)
# C2: the QML tests state the readiness of the REAL production bridge against the SAME compile predicate the runtime has (real agent adapters
# compiled in), never against the getter under test. The definition only mirrors the option for the test expectations; it switches nothing on.
if(AI_ORCHESTRATOR_BUILD_REAL_AGENT_SESSIONS)
    target_compile_definitions(AIOrchestrator_QmlFrontend_tests PRIVATE AIO_TEST_REAL_AGENT_SESSIONS=1)
endif()

target_link_libraries(AIOrchestrator_QmlFrontend_tests
    PRIVATE
        Qt6::Quick
        Qt6::QuickControls2
        Qt6::Network
        UI_AI_Orchestrator_Content
        UI_AI_Orchestrator_Contentplugin
        AIOrchestrator_Backend
)

if(WIN32)
    get_target_property(_qt_qmake_executable Qt6::qmake IMPORTED_LOCATION)
    get_filename_component(_qt_bin_dir "${_qt_qmake_executable}" DIRECTORY)
    find_program(AI_ORCHESTRATOR_WINDEPLOYQT
        NAMES windeployqt
        HINTS "${_qt_bin_dir}"
        REQUIRED
    )

    add_custom_command(TARGET AIOrchestrator_QmlFrontend_tests POST_BUILD
        COMMAND "${AI_ORCHESTRATOR_WINDEPLOYQT}"
            --$<IF:$<CONFIG:Debug>,debug,release>
            --qmldir "${CMAKE_CURRENT_SOURCE_DIR}/../qml"
            --no-compiler-runtime
            --no-translations
            "$<TARGET_FILE:AIOrchestrator_QmlFrontend_tests>"
        COMMENT "Deploying Qt runtime and QML imports for the frontend smoke test"
        VERBATIM
    )
endif()

add_test(
    NAME AIOrchestrator_QmlFrontend_tests
    COMMAND AIOrchestrator_QmlFrontend_tests
)

# PC-5D: real-QML coverage of the follow-up planner (the panel, its quote dialog and the plan review dialog) over a real BackendBridge
# and a disposable SQLite database. It never authorizes a paid call; the Backend fixtures of the follow-up tests (request builders) are
# used from the core test directory.
qt_add_executable(AIOrchestrator_FollowUpQml_tests
    FollowUpQmlTest.cpp
)

set_target_properties(AIOrchestrator_FollowUpQml_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/follow-up-qml-tests"
)

target_include_directories(AIOrchestrator_FollowUpQml_tests
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../../First_AI_Agents/First_AI_Agents/tests/Unit"
)
target_compile_features(AIOrchestrator_FollowUpQml_tests PRIVATE cxx_std_20)

target_link_libraries(AIOrchestrator_FollowUpQml_tests
    PRIVATE
        Qt6::Quick
        Qt6::QuickControls2
        UI_AI_Orchestrator_Content
        UI_AI_Orchestrator_Contentplugin
        AIOrchestrator_Backend
        # Test-only: the Runs and the stored plan are seeded through a second connection (no provider can produce them here).
        AIOrchestrator::Persistence
)

if(WIN32)
    add_custom_command(TARGET AIOrchestrator_FollowUpQml_tests POST_BUILD
        COMMAND "${AI_ORCHESTRATOR_WINDEPLOYQT}"
            --$<IF:$<CONFIG:Debug>,debug,release>
            --qmldir "${CMAKE_CURRENT_SOURCE_DIR}/../qml"
            --no-compiler-runtime
            --no-translations
            "$<TARGET_FILE:AIOrchestrator_FollowUpQml_tests>"
        COMMENT "Deploying Qt runtime and QML imports for the follow-up QML test"
        VERBATIM
    )
endif()

add_test(
    NAME AIOrchestrator_FollowUpQml_tests
    COMMAND AIOrchestrator_FollowUpQml_tests
)

# L1-3c: editing a provider address through the Qt boundary - the REAL ProviderCatalogController over the real
# ProviderCatalogService and in-memory repositories, and the REAL ProviderFormDialog.qml (Save handler, enabled predicate,
# openForEdit/openForCreate) in a minimal QML host. No BackendBridge, no database, no OS keychain, no network, no provider.
qt_add_executable(AIOrchestrator_ProviderEndpointEdit_tests
    ProviderEndpointEditTests.cpp
)

# Own output directory with its own Qt deployment (never a foreign one).
set_target_properties(AIOrchestrator_ProviderEndpointEdit_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/provider-endpoint-edit-tests"
)
target_compile_features(AIOrchestrator_ProviderEndpointEdit_tests PRIVATE cxx_std_20)

target_link_libraries(AIOrchestrator_ProviderEndpointEdit_tests
    PRIVATE
        Qt6::Quick
        Qt6::QuickControls2
        UI_AI_Orchestrator_Content
        UI_AI_Orchestrator_Contentplugin
        AIOrchestrator_Backend
)

if(WIN32)
    add_custom_command(TARGET AIOrchestrator_ProviderEndpointEdit_tests POST_BUILD
        COMMAND "${AI_ORCHESTRATOR_WINDEPLOYQT}"
            --$<IF:$<CONFIG:Debug>,debug,release>
            --qmldir "${CMAKE_CURRENT_SOURCE_DIR}/../qml"
            --no-compiler-runtime
            --no-translations
            "$<TARGET_FILE:AIOrchestrator_ProviderEndpointEdit_tests>"
        COMMENT "Deploying Qt runtime and QML imports for the provider endpoint edit test"
        VERBATIM
    )
endif()

add_test(
    NAME AIOrchestrator_ProviderEndpointEdit_tests
    COMMAND AIOrchestrator_ProviderEndpointEdit_tests
)

# L1-6d: the address form of a provider (design sections 76.4 and 84): the REAL ProviderFormDialog.qml and ProviderAddressHint.qml with the REAL
# ProviderAddressAdvisor and the REAL ProviderCatalogController over the real service and in-memory repositories, in a minimal QML host. Its OWN main
# and its OWN executable with its OWN Qt deployment; the earlier endpoint-edit test, its sources and its deployment are not changed. No BackendBridge,
# no database, no OS credential store, no network, no provider, no product EXE.
qt_add_executable(AIOrchestrator_ProviderConnectionUi_tests
    ProviderConnectionUiMain.cpp
    ProviderConnectionUiTests.cpp
    ProviderConnectionPageTests.cpp
)

# L1-6e: the page scenarios (U3-U12) use the accepted core fakes (controllable discovery port, latches, fault log) UNCHANGED.
target_include_directories(AIOrchestrator_ProviderConnectionUi_tests
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../../First_AI_Agents/First_AI_Agents/tests/Unit"
)

set_target_properties(AIOrchestrator_ProviderConnectionUi_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/provider-connection-ui-tests"
)
target_compile_features(AIOrchestrator_ProviderConnectionUi_tests PRIVATE cxx_std_20)

target_link_libraries(AIOrchestrator_ProviderConnectionUi_tests
    PRIVATE
        Qt6::Quick
        Qt6::QuickControls2
        UI_AI_Orchestrator_Content
        UI_AI_Orchestrator_Contentplugin
        AIOrchestrator_Backend
)

if(WIN32)
    add_custom_command(TARGET AIOrchestrator_ProviderConnectionUi_tests POST_BUILD
        COMMAND "${AI_ORCHESTRATOR_WINDEPLOYQT}"
            --$<IF:$<CONFIG:Debug>,debug,release>
            --qmldir "${CMAKE_CURRENT_SOURCE_DIR}/../qml"
            --no-compiler-runtime
            --no-translations
            "$<TARGET_FILE:AIOrchestrator_ProviderConnectionUi_tests>"
        COMMENT "Deploying Qt runtime and QML imports for the provider connection UI test"
        VERBATIM
    )
endif()

add_test(
    NAME AIOrchestrator_ProviderConnectionUi_tests
    COMMAND AIOrchestrator_ProviderConnectionUi_tests
)
set_tests_properties(AIOrchestrator_ProviderConnectionUi_tests PROPERTIES TIMEOUT 180)

# L1-7b (design sections 95 rev2 and 98): the NON-SHIPPED manual V16 host and the support tests of its guard/audit code. Registered only on Windows with
# real providers (the host drives the real Main over the real runtime). Both targets keep their OWN output directory with their OWN Qt deployment,
# link with /INCREMENTAL:NO (the .ilk files of the neighbouring test executables dominate the disk budget; PDB, Debug and asserts are kept), and
# are NOT touched by the product target's POST_BUILD. The host is EXCLUDE_FROM_ALL, is never installed and has no add_test: nothing builds or runs it
# by accident.
if(WIN32 AND AI_ORCHESTRATOR_BUILD_REAL_PROVIDERS)
    qt_add_executable(AIOrchestrator_V16ManualHost
        V16ManualHostMain.cpp
        V16RunAudit.cpp
        V16RunAudit.hpp
        V16QtMessageClassifier.cpp
        V16QtMessageClassifier.hpp
        V16ProfileGuard.hpp
        V16HostWindowPolicy.cpp
        V16HostWindowPolicy.hpp
        V16HostStopNotice.cpp
        V16HostStopNotice.hpp
    )
    set_target_properties(AIOrchestrator_V16ManualHost PROPERTIES
        EXCLUDE_FROM_ALL TRUE
        WIN32_EXECUTABLE FALSE
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/v16-manual-host"
    )
    target_compile_features(AIOrchestrator_V16ManualHost PRIVATE cxx_std_20)
    target_link_libraries(AIOrchestrator_V16ManualHost
        PRIVATE
            Qt6::Quick
            Qt6::QuickControls2
            UI_AI_Orchestrator_Content
            UI_AI_Orchestrator_Contentplugin
            AIOrchestrator_Backend
            user32
    )
    if(MSVC)
        target_link_options(AIOrchestrator_V16ManualHost PRIVATE /INCREMENTAL:NO)
    endif()
    add_custom_command(TARGET AIOrchestrator_V16ManualHost POST_BUILD
        COMMAND "${AI_ORCHESTRATOR_WINDEPLOYQT}"
            --$<IF:$<CONFIG:Debug>,debug,release>
            --qmldir "${CMAKE_CURRENT_SOURCE_DIR}/../qml"
            --no-compiler-runtime
            --no-translations
            "$<TARGET_FILE:AIOrchestrator_V16ManualHost>"
        COMMENT "Deploying Qt runtime and QML imports for the manual V16 host"
        VERBATIM
    )

    qt_add_executable(AIOrchestrator_V16HostSupport_tests
        V16HostSupportMain.cpp
        V16ProfileGuardTests.cpp
        V16RunAuditTests.cpp
        V16RunAudit.cpp
        V16RunAudit.hpp
        V16QtMessageClassifier.cpp
        V16QtMessageClassifier.hpp
        V16ProfileGuard.hpp
    )
    set_target_properties(AIOrchestrator_V16HostSupport_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/v16-host-support-tests"
    )
    # The accepted core fakes (controllable discovery port, latches, fault log, in-memory catalog) are used UNCHANGED.
    target_include_directories(AIOrchestrator_V16HostSupport_tests
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/../../First_AI_Agents/First_AI_Agents/tests/Unit"
    )
    target_compile_features(AIOrchestrator_V16HostSupport_tests PRIVATE cxx_std_20)
    target_link_libraries(AIOrchestrator_V16HostSupport_tests
        PRIVATE
            AIOrchestrator_Backend
            Qt6::Core
    )
    if(MSVC)
        target_link_options(AIOrchestrator_V16HostSupport_tests PRIVATE /INCREMENTAL:NO)
    endif()
    add_custom_command(TARGET AIOrchestrator_V16HostSupport_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:Qt6::Core>"
            "$<TARGET_FILE_DIR:AIOrchestrator_V16HostSupport_tests>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:Qt6::Gui>"
            "$<TARGET_FILE_DIR:AIOrchestrator_V16HostSupport_tests>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:Qt6::Concurrent>"
            "$<TARGET_FILE_DIR:AIOrchestrator_V16HostSupport_tests>"
    )
    add_test(
        NAME AIOrchestrator_V16HostSupport_tests
        COMMAND AIOrchestrator_V16HostSupport_tests
    )
    set_tests_properties(AIOrchestrator_V16HostSupport_tests PROPERTIES TIMEOUT 180)

    # L1-7g (design section 121): the window policy of the manual host (native system frame + native Close with a disabled content item). Its OWN main,
    # its OWN output directory with a minimal Qt deployment (no product QML is loaded, so no --qmldir scan), only synthetic windows: no Backend, no
    # product content module, no real Main, no BackendBridge, no profile/SQLite/network. Software scene graph (set in the test main).
    qt_add_executable(AIOrchestrator_V16HostWindowPolicy_tests
        V16HostWindowPolicyTests.cpp
        V16HostWindowPolicy.cpp
        V16HostWindowPolicy.hpp
        V16HostStopNotice.cpp
        V16HostStopNotice.hpp
    )
    set_target_properties(AIOrchestrator_V16HostWindowPolicy_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/v16-host-window-policy-tests"
    )
    target_compile_features(AIOrchestrator_V16HostWindowPolicy_tests PRIVATE cxx_std_20)
    target_link_libraries(AIOrchestrator_V16HostWindowPolicy_tests
        PRIVATE
            Qt6::Quick
            Qt6::Gui
            Qt6::Core
            user32
    )
    if(MSVC)
        target_link_options(AIOrchestrator_V16HostWindowPolicy_tests PRIVATE /INCREMENTAL:NO)
    endif()
    add_custom_command(TARGET AIOrchestrator_V16HostWindowPolicy_tests POST_BUILD
        COMMAND "${AI_ORCHESTRATOR_WINDEPLOYQT}"
            --$<IF:$<CONFIG:Debug>,debug,release>
            --no-quick-import
            --no-compiler-runtime
            --no-translations
            "$<TARGET_FILE:AIOrchestrator_V16HostWindowPolicy_tests>"
        COMMENT "Deploying the minimal Qt runtime for the V16 host window policy test"
        VERBATIM
    )
    add_test(
        NAME AIOrchestrator_V16HostWindowPolicy_tests
        COMMAND AIOrchestrator_V16HostWindowPolicy_tests
    )
    set_tests_properties(AIOrchestrator_V16HostWindowPolicy_tests PROPERTIES
        TIMEOUT 60
        ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1;QT_LOGGING_RULES=qt.qml.invalidOverride.warning=true"
    )
endif()
