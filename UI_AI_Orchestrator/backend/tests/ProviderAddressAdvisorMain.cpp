// L1-6c: the OWN entry point of the address-advisor test executable (AIOrchestrator_ProviderAddressAdvisor_tests). Headless: a
// QCoreApplication only (no QML, no GUI scene, no QtTest). The scenarios live in ProviderAddressAdvisorTests.cpp and are CALLED explicitly
// from here after the QCoreApplication exists; nothing runs from a static initialiser. The tests use no shared helper and no earlier test
// file: the counters below belong to this executable only.
//
// Exit codes: 0 all checks passed, 1 a check failed (or a fixture fault was recorded), 3 an exception escaped.

#include <QCoreApplication>

#include <exception>
#include <iostream>

/// Defined in ProviderAddressAdvisorTests.cpp. The runner creates no QCoreApplication (this main did).
void runAdvisorTests();
long advisorChecks();
long advisorFailures();
/// Faults of the fixture itself (a temporary root that could not be removed, a log message that appeared where none may). Every one is a failure.
long advisorFixtureFaults();

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    int code = 0;
    try {
        runAdvisorTests();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        code = 3;
    } catch (...) {
        std::cerr << "EXCEPTION: unknown\n";
        code = 3;
    }
    std::cout << "fixture-faults=" << advisorFixtureFaults() << '\n';
    std::cout << "checks=" << advisorChecks() << " failures=" << advisorFailures() << '\n';
    if (code != 0) return code;
    return (advisorFailures() == 0 && advisorFixtureFaults() == 0) ? 0 : 1;
}
