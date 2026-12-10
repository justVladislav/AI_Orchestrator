// L1-6b: the OWN entry point of the model-browser test executable (AIOrchestrator_ProviderModelBrowser_tests). Headless: a
// QCoreApplication and the event loop only (no QML, no GUI scene, no QtTest). The scenarios live in ProviderModelBrowserTests.cpp and are
// CALLED explicitly from here after the QCoreApplication exists; nothing runs from a static initialiser.
//
// Every fixture fault that an audit recorded (a latch that was never released, a Post budget that ran out, ...) is turned into a failure
// here, so a fault can never pass as success. Exit codes: 0 all passed, 1 a check or a fixture fault failed, 3 an exception escaped.

#include "ProviderConnectionTestSupport.hpp"

#include <QCoreApplication>

#include <exception>
#include <iostream>
#include <string>
#include <vector>

/// Defined in ProviderModelBrowserTests.cpp: runs BR1-BR8 (it creates no QCoreApplication; this main did).
void runBrowserTests();

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    int code = 0;
    try {
        runBrowserTests();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        code = 3;
    } catch (...) {
        std::cerr << "EXCEPTION: unknown\n";
        code = 3;
    }
    const std::vector<std::string> faults = ai::testing::cc::fixtureFaults().take();
    for (const std::string& fault : faults) pct::check(false, "fixture fault: " + fault);
    std::cout << "fixture-faults=" << faults.size() << '\n';
    std::cout << "checks=" << pct::checks << " failures=" << pct::failures << '\n';
    if (code != 0) return code;
    return pct::failures == 0 ? 0 : 1;
}
