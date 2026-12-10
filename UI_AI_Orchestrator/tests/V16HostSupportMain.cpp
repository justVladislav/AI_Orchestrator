// L1-7b (design sections 95 rev2 and 98): the OWN main of the manual-V16-host support tests.
//
// A QCoreApplication (no GUI object, no QML engine, no BackendBridge/BackendRuntime, no SQLite, no network, no credential store) and the two test
// groups called EXPLICITLY, in a fixed order: the profile guard, then the audit/evidence component. Each group keeps its own counters. The process
// result is 0 only when both groups ran checks, nothing failed and the fixtures reported no fault; a group that ran no check at all is a failure
// (an empty main must never pass).

#include <QCoreApplication>

#include <iostream>

namespace v16tests {
void runProfileGuardTests();
int profileGuardChecks();
int profileGuardFailures();
int profileGuardSkips();
void runAuditTests();
int auditChecks();
int auditFailures();
int auditFaults();
} // namespace v16tests

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("AIOrchestratorV16HostSupportTests"));

    v16tests::runProfileGuardTests();
    const int guardChecks = v16tests::profileGuardChecks();
    const int guardFailures = v16tests::profileGuardFailures();
    const int guardSkips = v16tests::profileGuardSkips();

    v16tests::runAuditTests();
    const int auditChecks = v16tests::auditChecks();
    const int auditFailures = v16tests::auditFailures();
    const int auditFaults = v16tests::auditFaults();

    std::cout << "V16 host support tests: profile guard " << guardChecks << " checks, " << guardFailures << " failures, " << guardSkips << " skips; audit "
              << auditChecks << " checks, " << auditFailures << " failures, " << auditFaults << " fixture faults\n";

    int exitCode = 0;
    if (guardChecks == 0) {
        std::cerr << "FAIL: the profile guard group ran no check\n";
        exitCode = 1;
    }
    if (auditChecks == 0) {
        std::cerr << "FAIL: the audit group ran no check\n";
        exitCode = 1;
    }
    if (guardFailures != 0 || auditFailures != 0 || auditFaults != 0) exitCode = 1;
    if (exitCode == 0) std::cout << "PASS\n";
    return exitCode;
}
