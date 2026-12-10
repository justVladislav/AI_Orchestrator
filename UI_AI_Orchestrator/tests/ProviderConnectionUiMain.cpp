// L1-6d: the OWN entry point of the provider address-form UI test executable (AIOrchestrator_ProviderConnectionUi_tests).
// A QGuiApplication with the Basic Quick Controls style, set BEFORE the application object exists - the same entry-point conditions as the
// product and as the earlier endpoint-edit test; no QML engine of the product, no product EXE. The scenarios U1-U2 live in
// ProviderConnectionUiTests.cpp and are CALLED explicitly from here after the application exists; nothing runs from a static initialiser.
//
// Exit codes: 0 all checks passed and no fixture fault and no QML warning, 1 a check failed / a fixture fault / a QML warning was recorded,
// 3 an exception escaped the runner.

#include "../test_support/QtTestSupport.hpp"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QQuickStyle>

#include <cstdio>
#include <exception>

/// Defined in ProviderConnectionUiTests.cpp (creates its own QQmlEngine; the application object is this main's).
void runProviderConnectionUiTests();
int uiChecks();
int uiFailures();
/// Faults of the fixture itself (a control that is missing, a window that could not be shown, a wait that timed out outside a check, ...).
int uiFixtureFaults();
int uiQmlWarnings();
/// Defined in ProviderConnectionPageTests.cpp (L1-6e): the counters of the page scenarios U3-U12, summed with the earlier ones below.
int pageChecks();
int pageFailures();
int pageFixtureFaults();

int main(int argc, char* argv[])
{
    ai::ui::test_support::configureHeadlessFailureMode();
    QQuickStyle::setStyle(QStringLiteral("Basic"));
    QCoreApplication::setOrganizationName(QStringLiteral("AIOrchestrator"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("ai-orchestrator.local"));
    QCoreApplication::setApplicationName(QStringLiteral("AIOrchestratorProviderConnectionUiTests"));
    QGuiApplication app(argc, argv);

    int code = 0;
    try {
        runProviderConnectionUiTests();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[provider-connection-ui] EXCEPTION: %s\n", error.what());
        code = 3;
    } catch (...) {
        std::fprintf(stderr, "[provider-connection-ui] EXCEPTION: unknown\n");
        code = 3;
    }
    const int checks = uiChecks() + pageChecks();
    const int failures = uiFailures() + pageFailures();
    const int faults = uiFixtureFaults() + pageFixtureFaults();
    std::fprintf(stderr, "[provider-connection-ui] fixture-faults=%d (ui=%d page=%d)\n", faults, uiFixtureFaults(), pageFixtureFaults());
    std::fprintf(stderr, "[provider-connection-ui] checks=%d failures=%d qmlWarnings=%d (ui checks=%d page checks=%d)\n", checks, failures,
        uiQmlWarnings(), uiChecks(), pageChecks());
    std::fflush(stderr);
    if (code != 0) return code;
    return (failures == 0 && faults == 0 && uiQmlWarnings() == 0) ? 0 : 1;
}
