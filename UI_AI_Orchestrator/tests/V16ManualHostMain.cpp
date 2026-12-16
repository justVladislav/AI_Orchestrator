// L1-7b (design sections 95 rev2 and 98): the MANUAL V16 HOST - a thin composition entry, NOT shipped, NOT installed, NOT a test.
//
// It starts the real `Main.qml` over a real `BackendBridge` with an EXPLICIT database path inside a NEW profile directory and under its own
// application identity, then observes the connection controller through V16RunAudit. It has NO default branch: without a valid
// `--profile-root <new absolute local path>` it refuses before any bridge, engine or window exists, so it cannot open the owner's profile.
// All logic (path rules, counting, evidence) lives in V16ProfileGuard.hpp and V16RunAudit.*; this file only wires them in this order:
//
//   identity -> command line -> known-folder protected roots -> profile guard (creates the new leaf + marker) -> evidence file ->
//   QGuiApplication -> Qt message fault guard -> BackendBridge (heap, explicit path) -> RunAudit -> [admission check] -> QQmlApplicationEngine ->
//   [admission check] -> exec -> engine destroyed -> audit finalized (the ONE run-end, after the engine's teardown) -> audit -> bridge.
//
// Admission (follow-up R1): the audit's lock hook only reaches a window that already exists, so a lock that happened EARLIER (the run-start write
// failed, a Qt warning came before the audit or during the synchronous QML load) would be lost. Therefore the host asks
// RunAudit::inputMustBeLocked() twice: before the engine is created (then no engine, no window, exit with the audit's non-zero code) and right
// after the window exists (then the content item is disabled and the event loop is NOT entered). It is never decided from exitCode(), which is 10
// for a normal, still empty audit. These two branches, like the whole host, are covered by static reading only: this file is never run in L1-7b.
//
// It proves that the REAL Main/ProvidersPage/BackendBridge/real runtime run over a new profile; it is NOT the product `main.cpp` and it does
// not prove that file. Exit codes: 20 command line, 21 known folders, 22 profile guard, 23 evidence file, 24 storage unavailable, 25 engine /
// window failure, 26 native window frame not confirmed (L1-7g); otherwise the audit's own code (0 = complete audit, never "V16 passed"; 10 incomplete,
// 11 stop, 12 writer, 13 Qt warning).
//
// L1-7g (design section 121): after the second admission check the window gets an ordinary Windows frame (V16HostWindowPolicy): the product Main.qml
// is frameless and its own close button sits inside the content item that the lock disables. The native Close does not depend on the content.
//
// L1-7k (design sections 136/137): every PHYSICAL lock of an existing window (the lock hook and the three admission/frame branches below) disables the
// content AND shows the fixed caption of V16HostStopNotice, because the launcher redirects stderr to a file and the window is the owner's only channel.
// The one exact clipboard retry of Qt is a diagnostic (V16QtMessageClassifier): counted and recorded, never a lock/stop; the end line shows its count.

#include "V16HostStopNotice.hpp"
#include "V16HostWindowPolicy.hpp"
#include "V16ProfileGuard.hpp"
#include "V16RunAudit.hpp"

#include <ai/ui/BackendBridge.hpp>

#include <QCoreApplication>
#include <QGuiApplication>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QVariant>
#include <QVariantMap>

#include <cstdio>
#include <memory>

#if defined(_WIN32)
#include <shellapi.h>
#endif

namespace {

constexpr int kExitCommandLine = 20;
constexpr int kExitKnownFolders = 21;
constexpr int kExitProfile = 22;
constexpr int kExitEvidence = 23;
constexpr int kExitStorage = 24;
constexpr int kExitEngine = 25;
constexpr int kExitWindowFrame = 26;   // L1-7g: the native frame (system Close) could not be confirmed

void say(const QString& line)
{
    std::fprintf(stderr, "[v16-host] %s\n", line.toLocal8Bit().constData());
    std::fflush(stderr);
}

QStringList commandLineArguments()
{
    QStringList arguments;
#if defined(_WIN32)
    int count = 0;
    LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (wide != nullptr) {
        for (int i = 1; i < count; ++i) arguments.push_back(QString::fromWCharArray(wide[i]));
        LocalFree(wide);
    }
#endif
    return arguments;
}

} // namespace

int main(int argc, char* argv[])
{
    // Identity BEFORE any Qt application object (and different from the product's): the location derived from it is never the owner's.
    QCoreApplication::setOrganizationName(QStringLiteral("AIOrchestratorV16"));
    QCoreApplication::setApplicationName(QStringLiteral("AIOrchestratorV16Host"));
    QCoreApplication::setApplicationVersion(QStringLiteral("V16-manual-host"));

    // 1. the command line and the guard - no GUI object exists yet
    const v16::HostArguments arguments = v16::parseHostArguments(commandLineArguments());
    if (!arguments.ok) {
        say(QStringLiteral("refused: ") + arguments.code);
        return kExitCommandLine;
    }
    QString knownFolderError;
    const QStringList protectedRoots = v16::knownFolderProtectedRoots(&knownFolderError);
    if (protectedRoots.isEmpty()) {
        say(QStringLiteral("refused: ") + knownFolderError);
        return kExitKnownFolders;
    }
    const v16::ProfileResult profile = v16::prepareProfile(arguments.profileRoot, protectedRoots);
    if (!profile.ok) {
        say(QStringLiteral("refused: ") + profile.code);
        return kExitProfile;
    }
    QString evidenceError;
    std::unique_ptr<v16::FileEvidenceSink> sink = v16::FileEvidenceSink::create(profile.evidencePath, &evidenceError);   // before the bridge, after the application: outlives the audit
    if (!sink) {
        say(QStringLiteral("refused: ") + evidenceError);
        return kExitEvidence;
    }

    // Same two settings as the product main (custom backgrounds need a non-native style); only after every refusal above has been passed.
    QQuickStyle::setStyle(QStringLiteral("Basic"));
    QQuickWindow::setDefaultAlphaBuffer(true);

    QGuiApplication app(argc, argv);
    const auto faults = std::make_shared<v16::FaultMailbox>();
    v16::QtMessageFaultGuard messageGuard(faults);   // destroyed AFTER the engine, the audit and the bridge

    say(QStringLiteral("run ") + profile.runId);
    say(QStringLiteral("profile root: ") + QDir::toNativeSeparators(profile.root));
    say(QStringLiteral("database: ") + QDir::toNativeSeparators(profile.databasePath));
    say(QStringLiteral("evidence: ") + QDir::toNativeSeparators(profile.evidencePath));

    // Construction order = bridge -> audit -> engine; destruction is the reverse.
    std::unique_ptr<BackendBridge> bridge = std::make_unique<BackendBridge>(profile.databasePath, nullptr);   // explicit path; never the default constructor
    QPointer<QQuickWindow> window;
    v16::AuditOptions auditOptions;
    auditOptions.runId = profile.runId;
    auditOptions.profileRoot = profile.root;
    auditOptions.limit = 4;
    auditOptions.faults = faults;
    // ONE physical lock of an existing window: the content is disabled (never enabled again) and the caption says why the window is silent.
    // A running request is neither cancelled nor hidden; the window is not closed here.
    const auto lockWindow = [&window] {
        if (!window) return;
        window->contentItem()->setEnabled(false);
        v16::showInputLockedNotice(window.data());
    };
    auditOptions.lockHook = [lockWindow] {
        // protection against an owner's mistake, observed AFTER the fact
        lockWindow();
    };
    std::unique_ptr<v16::RunAudit> audit = std::make_unique<v16::RunAudit>(bridge->providerConnectionController(), *sink, auditOptions);
    std::unique_ptr<QQmlApplicationEngine> engine;

    // A locked or faulted state may already exist here (run-start could not be written; a warning came while the bridge was built). The hook had no
    // window to disable, so the state is asked for directly: no engine, no window, no event loop.
    const auto lockedExitCode = [&audit] {
        const int code = audit->exitCode();
        return (code == 0 || code == 10) ? 11 : code;   // a lock always has a stop behind it; never report "complete" or "incomplete" here
    };

    int hostCode = 0;
    if (audit->inputMustBeLocked()) {
        say(QStringLiteral("refused: the audit is already locked (evidence writer or a Qt warning) - no window is created"));
        hostCode = lockedExitCode();
    } else if (!bridge->storageAvailable()) {
        audit->stop(QStringLiteral("storage.unavailable"));
        hostCode = kExitStorage;
    } else {
        engine = std::make_unique<QQmlApplicationEngine>();
        QVariantMap initialProperties;
        initialProperties.insert(QStringLiteral("backend"), QVariant::fromValue(bridge.get()));
        engine->setInitialProperties(initialProperties);
        QObject::connect(engine.get(), &QQmlApplicationEngine::objectCreationFailed, &app, [&audit] {
            if (audit) audit->stop(QStringLiteral("engine.failed"));
            QCoreApplication::exit(kExitEngine);
        }, Qt::QueuedConnection);
        engine->loadFromModule("UI_AI_Orchestrator", "Main");
        window = engine->rootObjects().isEmpty() ? nullptr : qobject_cast<QQuickWindow*>(engine->rootObjects().first());
        if (window == nullptr) {
            audit->stop(QStringLiteral("window.missing"));
            hostCode = kExitEngine;
        } else {
            window->setTitle(QStringLiteral("V16 manual host - run ") + profile.runId + QStringLiteral(" - ") + QDir::toNativeSeparators(profile.root));
            if (audit->inputMustBeLocked()) {
                // a stop/fault that happened before the window existed (also during the synchronous load): apply the lock NOW, before any input
                // can be admitted, and do not enter the event loop. Nothing is checked, requested or reloaded. No native frame, no show: this
                // branch never reaches the event loop, so there is no owner who would need a way out.
                lockWindow();
                say(QStringLiteral("refused: the audit was locked before the window existed - the window is disabled and the event loop is not entered"));
                hostCode = lockedExitCode();
            } else {
                // L1-7g (design section 121): ONLY for an admitted window and BEFORE exec(): the real Main.qml is frameless and its title bar (with the
                // QML close button) lives INSIDE contentItem(), which the lock disables. A native Windows frame with the system menu gives the owner a
                // way out that does not depend on the content: the top system X (or Alt+F4) is an ordinary close request through the event loop;
                // exec() returns, then the engine is destroyed and the ONE run-end is written as before. The content item is never enabled again.
                const v16::NativeFrameResult frame = v16::applyNativeFrame(*window);
                if (!frame.ok) {
                    // the native frame could not be confirmed: do not continue as if the fix worked
                    say(QStringLiteral("refused: the native window frame could not be confirmed (") + QLatin1String(frame.code) + QStringLiteral(") - the event loop is not entered"));
                    audit->stop(QStringLiteral("window.frame"));   // the lock hook disables the content
                    lockWindow();
                    hostCode = kExitWindowFrame;
                } else if (audit->inputMustBeLocked()) {
                    // a Qt warning raised while the frame was changed: same rule as above, nothing is admitted and the loop is not entered
                    lockWindow();
                    say(QStringLiteral("refused: the audit was locked while the native frame was applied - the window is disabled and the event loop is not entered"));
                    hostCode = lockedExitCode();
                }
            }
        }
    }

    int eventLoopCode = 0;
    if (hostCode == 0) eventLoopCode = app.exec();
    if (hostCode == 0 && eventLoopCode != 0) hostCode = eventLoopCode;

    // Follow-up R2: the engine is destroyed FIRST, with the audit, the sink and the Qt handler still alive; only then the ONE run-end is written.
    // finalize() accounts the mailbox synchronously (no event loop) and writes the fixed stop `qt.warning` before it, so a warning from the engine's
    // teardown cannot leave a "complete" run-end behind. Later events/queued kicks write nothing; the bridge is torn down after the audit and is
    // only a process-level fallback (exit 13), not part of a completed JSONL.
    engine.reset();
    audit->finalize(hostCode == 0 ? QStringLiteral("closed") : QStringLiteral("host-failure"));
    int exitCode = hostCode != 0 ? hostCode : audit->exitCode();
    const int accepted = audit->acceptedCount();
    const int diagnostics = faults->diagnosticCount();   // host-local clipboard retry diagnostics: never part of a lock or of the exit code
    const int reports = audit->reportsMatched();
    audit.reset();
    bridge.reset();   // stops and joins the worker as accepted in L1-5d; no time is promised
    if (exitCode == 0 && faults->count() > 0) exitCode = 13;   // a warning raised while the bridge was torn down
    say(QStringLiteral("end: accepted ids=") + QString::number(accepted) + QStringLiteral(", matching reports=") + QString::number(reports)
        + QStringLiteral(", clipboard retry diagnostics=") + QString::number(diagnostics)
        + QStringLiteral(", exit code=") + QString::number(exitCode) + QStringLiteral(" (0 is a complete AUDIT, not a V16 verdict)"));
    return exitCode;
}
