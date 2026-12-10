// L1-7g (design section 121): the OWN main and the checks of the manual-V16-host WINDOW POLICY (V16HostWindowPolicy).
//
// Only synthetic windows of this process: a QGuiApplication, plain QQuickWindow objects with one counting item. No profile, SQLite, runtime, network,
// credential store, clipboard, QML load, BackendBridge or product Main. The REAL Windows platform is required (a real HWND): when it is not available the
// run FAILS (never an offscreen substitute and never a SKIP). The software scene graph is selected on purpose: the checks are about the native frame and
// the message path, not about the GPU, so a missing GPU/driver cannot decide the outcome.
//
//  W1 the initial frameless window really has no caption/system menu (control of the precondition); after the helper the CURRENT handle has WS_CAPTION,
//     WS_SYSMENU and an enabled SC_CLOSE, and the window is still visible;
//  W2 a pointer event delivered to the WINDOW reaches the item before the lock and does not after contentItem()->setEnabled(false); the policy never
//     enables the content again; the window stays open;
//  W3 WM_SYSCOMMAND/SC_CLOSE posted to the window's own current HWND (PostMessageW, success checked) makes `closing` arrive and the window disappear
//     while the content is disabled (NOT window.close() / quit()); this proves the native close MESSAGE path and the native frame, not a pixel-accurate
//     mouse click on the system X;
//  W4 the helper is repeatable and also works on a window that was configured before its first show; repeated lock does not break the native close; the
//     closed window is destroyed (QPointer + IsWindow). The helper has no callbacks/timers, so a "late delivery after destruction" scenario does not exist;
//  N1 (L1-7k, design sections 136/137) the lock notice: on a synthetic NATIVE window with disabled content the fixed caption is set, read back through
//     QWindow::title AND GetWindowTextW of the CURRENT HWND after a bounded pump, it replaces an earlier caption that carried a profile-like path, it is
//     idempotent and null-safe (also for a QPointer of a destroyed window), the content stays disabled, the window stays open and the native Close still
//     closes it. This proves the native caption API, NOT pixel visibility, DPI or the caption behaviour of the real Main.qml.
//  W5 every timeout, failed PostMessage, unexpected Qt warning/critical/fatal message and exception is a fault -> non-zero exit; the Qt message handler is
//     restored by RAII; windows are owned by unique_ptr and destroyed before the application.

#include "V16HostStopNotice.hpp"
#include "V16HostWindowPolicy.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QMouseEvent>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QThread>

#include <atomic>
#include <cstdio>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {

int g_checks = 0;
int g_failures = 0;
int g_faults = 0;      // fixture faults: timeout, failed PostMessage, cleanup problem, exception
// Unexpected Qt warning/critical/fatal messages. Qt may call an installed message handler from ANY thread at the same time (a reentrant handler is
// required by qlogging.cpp), so this counter is atomic; the checks/failures/faults above are written by the owner thread only.
std::atomic<int> g_qtMessages{0};

// The LOCAL receiver of the handler controls (see runHandlerControls): only messages that carry this exact marker AND arrive while the receiver is armed
// are counted here instead of the aggregate above. Static storage, so no handler call can outlive it; the workers are joined before it is disarmed.
constexpr const char* kControlMarker = "v16-control-expected";
struct ControlReceiver {
    std::atomic<bool> armed{false};
    std::atomic<int> seen{0};
};
ControlReceiver g_control;

bool isControlMessage(QtMsgType type, const QString& message)
{
    return type == QtWarningMsg && message.startsWith(QLatin1String(kControlMarker)) && g_control.armed.load();
}

void check(bool condition, const char* what)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
        std::fflush(stderr);
    }
}

void fault(const char* what)
{
    ++g_faults;
    std::fprintf(stderr, "FAULT: %s\n", what);
    std::fflush(stderr);
}

/// Counts and echoes every Qt warning/critical/fatal message; restores the previous handler on destruction (also when an exception leaves the scope).
class QtMessageCollector {
public:
    QtMessageCollector() { previous_ = qInstallMessageHandler(&QtMessageCollector::handle); }
    ~QtMessageCollector() { qInstallMessageHandler(previous_); }
    QtMessageCollector(const QtMessageCollector&) = delete;
    QtMessageCollector& operator=(const QtMessageCollector&) = delete;

private:
    static void handle(QtMsgType type, const QMessageLogContext&, const QString& message)
    {
        if (isControlMessage(type, message)) {   // an expected message of the handler control: counted locally, never printed, never in the aggregate
            g_control.seen.fetch_add(1);
            return;
        }
        if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg) {
            g_qtMessages.fetch_add(1);
            std::fprintf(stderr, "QT MESSAGE (type %d): %s\n", static_cast<int>(type), message.toLocal8Bit().constData());
            std::fflush(stderr);
        }
    }
    QtMessageHandler previous_ = nullptr;
};

/// Bounded pump: false on timeout (the caller turns that into a fault).
bool pumpUntil(const std::function<bool()>& done, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > timeoutMs) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
    return true;
}

/// One synthetic item that counts the presses it really receives (through the window's own delivery).
class PressCounter : public QQuickItem {
public:
    explicit PressCounter(QQuickItem* parent) : QQuickItem(parent) { setAcceptedMouseButtons(Qt::LeftButton); }
    int presses = 0;

protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        ++presses;
        event->accept();
    }
};

struct TestWindow {
    std::unique_ptr<QQuickWindow> window;
    PressCounter* counter = nullptr;   // owned by the window's content item
    int closing = 0;
};

std::unique_ptr<TestWindow> makeWindow(Qt::WindowFlags flags)
{
    auto result = std::make_unique<TestWindow>();
    result->window = std::make_unique<QQuickWindow>();
    result->window->setFlags(flags);
    result->window->resize(420, 300);
    result->counter = new PressCounter(result->window->contentItem());
    result->counter->setSize(QSizeF(400, 280));
    TestWindow* raw = result.get();
    QObject::connect(result->window.get(), &QQuickWindow::closing, result->window.get(), [raw] { ++raw->closing; });
    return result;
}

HWND hwndOf(QQuickWindow& window)
{
    return reinterpret_cast<HWND>(window.winId());
}

bool showAndExpose(QQuickWindow& window, const char* what)
{
    window.show();
    if (!pumpUntil([&window] { return window.isExposed(); }, 5000)) {
        fault(what);
        return false;
    }
    return true;
}

bool hasCaption(HWND hwnd)
{
    return (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) == WS_CAPTION;
}

bool hasSystemMenu(HWND hwnd)
{
    return (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_SYSMENU) != 0;
}

/// An independent look at the system menu (not the helper's own verification): SC_CLOSE must exist and must not be grayed/disabled.
bool closeCommandEnabled(HWND hwnd)
{
    const HMENU menu = GetSystemMenu(hwnd, FALSE);
    if (menu == nullptr) return false;
    const UINT state = GetMenuState(menu, SC_CLOSE, MF_BYCOMMAND);
    return state != static_cast<UINT>(-1) && (state & (MF_GRAYED | MF_DISABLED)) == 0;
}

/// A left press (and release) delivered to the WINDOW, never directly to the item.
void clickWindow(QQuickWindow& window)
{
    const QPointF local(60.0, 60.0);
    const QPointF global = window.mapToGlobal(local.toPoint());
    QMouseEvent press(QEvent::MouseButtonPress, local, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, local, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&window, &press);
    QCoreApplication::sendEvent(&window, &release);
}

/// Native Close request for the window's CURRENT handle. Not window.close(), not quit(). False (and a fault) if the message could not be posted.
bool postNativeClose(QQuickWindow& window, const char* what)
{
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr || !IsWindow(hwnd) || PostMessageW(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0) == 0) {
        fault(what);
        return false;
    }
    return true;
}

void runW1toW3()
{
    // ---- W1: the frameless precondition, then the helper ----
    auto test = makeWindow(Qt::Window | Qt::FramelessWindowHint);
    QQuickWindow& window = *test->window;
    if (!showAndExpose(window, "W1: the frameless window was not exposed")) return;
    const HWND before = hwndOf(window);
    check(before != nullptr && IsWindow(before), "W1: the frameless window has a real native handle");
    check((window.flags() & Qt::FramelessWindowHint) != 0, "W1: precondition - the window starts frameless (Qt flag)");
    check(!hasCaption(before), "W1: precondition - the frameless window has NO caption on its Win32 style");
    check(!hasSystemMenu(before), "W1: precondition - the frameless window has NO system menu on its Win32 style");

    const v16::NativeFrameResult applied = v16::applyNativeFrame(window);
    check(applied.ok, "W1: applyNativeFrame succeeds on the shown frameless window");
    check(std::string(applied.code) == "ok", "W1: the success code is the fixed word ok");
    check((window.flags() & Qt::FramelessWindowHint) == 0, "W1: the Qt frameless flag is gone");
    check((window.flags() & Qt::WindowTitleHint) != 0 && (window.flags() & Qt::WindowSystemMenuHint) != 0 && (window.flags() & Qt::WindowCloseButtonHint) != 0,
          "W1: title, system menu and close hints are explicit");
    pumpUntil([] { return false; }, 50);   // a short settle; the result is not used (a timeout here is the normal outcome)
    const HWND current = hwndOf(window);   // the handle is read AGAIN: setFlags() may have replaced it
    check(current != nullptr && IsWindow(current), "W1: the window has a valid CURRENT native handle after the helper");
    check(hasCaption(current), "W1: the CURRENT handle has WS_CAPTION");
    check(hasSystemMenu(current), "W1: the CURRENT handle has WS_SYSMENU");
    check(closeCommandEnabled(current), "W1: SC_CLOSE exists and is enabled in the system menu of the CURRENT handle");
    check(window.isVisible() && IsWindowVisible(current) != FALSE, "W1: the window is still visible after the helper");
    if (g_failures != 0) return;

    // ---- W2: pointer delivery before and after the lock ----
    clickWindow(window);
    check(test->counter->presses == 1, "W2: before the lock a pointer press delivered to the window reaches the item exactly once");
    window.contentItem()->setEnabled(false);   // the host's lock
    clickWindow(window);
    clickWindow(window);
    check(test->counter->presses == 1, "W2: after the lock the same delivery path no longer reaches the item");
    check(!window.contentItem()->isEnabled(), "W2: the content stays disabled (the policy never enables it)");
    check(window.isVisible() && test->closing == 0, "W2: the locked window is still open");

    // ---- W3: the native Close message on the locked window ----
    QPointer<QQuickWindow> guard(&window);
    if (!postNativeClose(window, "W3: PostMessageW(WM_SYSCOMMAND, SC_CLOSE) failed")) return;
    const bool closed = pumpUntil([&test] { return test->closing > 0 && !test->window->isVisible(); }, 5000);
    if (!closed) fault("W3: the native Close did not close the locked window within 5 s");
    check(closed && test->closing == 1, "W3: closing arrived exactly once and the locked window became invisible after the native Close");
    check(test->counter->presses == 1, "W3: no input reached the item while the window was closed");
    check(!window.contentItem()->isEnabled(), "W3: the content is still disabled after the native Close");
    check(guard != nullptr, "W3: the closed window object still exists until the test destroys it");
}

void runW4()
{
    // A: apply before the first show, apply twice, lock twice, native close, then destruction.
    auto first = makeWindow(Qt::Window | Qt::FramelessWindowHint);
    QPointer<QQuickWindow> guard(first->window.get());
    check(first->window->handle() == nullptr, "W4: precondition - the window has no platform window before the first helper call");
    const v16::NativeFrameResult one = v16::applyNativeFrame(*first->window);
    check(one.ok, "W4: applyNativeFrame succeeds on a window that was never shown");
    const v16::NativeFrameResult two = v16::applyNativeFrame(*first->window);
    check(two.ok && std::string(two.code) == "ok", "W4: a second call is idempotent");
    if (!showAndExpose(*first->window, "W4: the configured window was not exposed")) return;
    HWND hwnd = hwndOf(*first->window);
    check(hasCaption(hwnd) && hasSystemMenu(hwnd) && closeCommandEnabled(hwnd), "W4: the native frame is present on the shown window");
    first->window->contentItem()->setEnabled(false);
    first->window->contentItem()->setEnabled(false);   // repeated lock
    const v16::NativeFrameResult three = v16::applyNativeFrame(*first->window);   // the helper after the lock
    check(three.ok, "W4: the helper still succeeds on an already locked window");
    check(!first->window->contentItem()->isEnabled(), "W4: the helper did not enable the locked content");
    clickWindow(*first->window);
    check(first->counter->presses == 0, "W4: the locked window admits no input");
    hwnd = hwndOf(*first->window);   // current handle again
    if (!postNativeClose(*first->window, "W4: PostMessageW(WM_SYSCOMMAND, SC_CLOSE) failed")) return;
    const bool closed = pumpUntil([&first] { return first->closing > 0 && !first->window->isVisible(); }, 5000);
    if (!closed) fault("W4: the native Close did not close the window within 5 s");
    check(closed, "W4: the native Close works after repeated apply and lock");

    // destruction: no callback or timer of the helper may touch the window afterwards
    first->counter = nullptr;
    first->window.reset();
    pumpUntil([] { return false; }, 50);
    check(guard == nullptr, "W4: the destroyed window object is gone");
    check(!IsWindow(hwnd), "W4: its native handle was destroyed with it");
}

/// The native caption of the CURRENT handle (what the system really shows in the title bar), empty on failure.
QString nativeCaption(QQuickWindow& window)
{
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr || !IsWindow(hwnd)) return QString();
    const int length = GetWindowTextLengthW(hwnd);
    if (length <= 0) return QString();
    std::wstring buffer(static_cast<std::size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, buffer.data(), length + 1);
    return QString::fromWCharArray(buffer.c_str(), copied);
}

void runN1()
{
    const QString expected = QStringLiteral("V16 INPUT LOCKED - wait for report; close top X");   // literal, not read from the helper
    const QString earlier = QStringLiteral("V16 manual host - run N1 - C:\\v16-profile-marker-N1\\leaf");   // what the host sets at start (a path)

    v16::showInputLockedNotice(nullptr);   // null-safe: no action, no crash
    check(true, "N1: a null window is ignored");

    auto test = makeWindow(Qt::Window | Qt::FramelessWindowHint);
    QQuickWindow& window = *test->window;
    QPointer<QQuickWindow> guard(&window);
    window.setTitle(earlier);
    if (!showAndExpose(window, "N1: the window was not exposed")) return;
    const v16::NativeFrameResult applied = v16::applyNativeFrame(window);
    check(applied.ok, "N1: the native frame was applied before the notice");
    pumpUntil([] { return false; }, 50);
    window.contentItem()->setEnabled(false);   // the host's lock
    check(nativeCaption(window) == earlier, "N1: precondition - the native caption shows the earlier (path) caption");

    v16::showInputLockedNotice(&window);
    pumpUntil([] { return false; }, 100);   // bounded settle; a timeout here is the normal outcome
    check(window.title() == expected, "N1: QWindow::title is the fixed text");
    check(nativeCaption(window) == expected, "N1: GetWindowTextW of the CURRENT handle returns the fixed text after the pump");
    check(!nativeCaption(window).contains(QStringLiteral("v16-profile-marker")) && !window.title().contains(QLatin1Char('\\')),
          "N1: the earlier path-like caption is gone; no profile path or backslash in the caption");
    check(expected.contains(QStringLiteral("INPUT LOCKED")), "N1: the fixed text says INPUT LOCKED");

    v16::showInputLockedNotice(&window);
    v16::showInputLockedNotice(&window);
    pumpUntil([] { return false; }, 50);
    check(window.title() == expected && nativeCaption(window) == expected, "N1: repeated calls leave exactly the same caption (idempotent, nothing accumulates)");

    check(!window.contentItem()->isEnabled(), "N1: the notice did not enable the content");
    clickWindow(window);
    check(test->counter->presses == 0, "N1: the locked window still admits no input");
    check(window.isVisible() && test->closing == 0, "N1: the notice did not close the window");

    const HWND hwnd = hwndOf(window);
    if (!postNativeClose(window, "N1: PostMessageW(WM_SYSCOMMAND, SC_CLOSE) failed")) return;
    const bool closed = pumpUntil([&test] { return test->closing > 0 && !test->window->isVisible(); }, 5000);
    if (!closed) fault("N1: the native Close did not close the notified window within 5 s");
    check(closed && test->closing == 1, "N1: the native Close still closes the notified, locked window (closing arrived once)");

    // a QPointer of a destroyed window hands over nullptr: the helper is never called with a dangling pointer
    test->counter = nullptr;
    test->window.reset();
    pumpUntil([] { return false; }, 50);
    check(guard.isNull() && !IsWindow(hwnd), "N1: the window and its native handle are gone");
    v16::showInputLockedNotice(guard.data());
    check(guard.data() == nullptr, "N1: the QPointer of the destroyed window yields nullptr and the helper ignored it");

    // a window that was never shown: the caption is set on the QWindow, repeated calls stay idempotent, no native window is created by the helper
    auto fresh = makeWindow(Qt::Window | Qt::FramelessWindowHint);
    fresh->window->setTitle(earlier);
    v16::showInputLockedNotice(fresh->window.get());
    v16::showInputLockedNotice(fresh->window.get());
    check(fresh->window->title() == expected && fresh->window->handle() == nullptr, "N1: on a never-shown window the title is set and the helper created no native window");
}

QtMessageHandler currentMessageHandler()
{
    const QtMessageHandler current = qInstallMessageHandler(nullptr);   // owner thread, no worker alive: nothing can call the handler meanwhile
    qInstallMessageHandler(current);
    return current;
}

std::atomic<int> g_probeSeen{0};
void probeHandler(QtMsgType, const QMessageLogContext&, const QString&)
{
    g_probeSeen.fetch_add(1);
}

void emitControlWarnings(int count)
{
    for (int i = 0; i < count; ++i) qWarning("%s %d", kControlMarker, i);
}

/// Controls of the message collector itself (design section 123): (1) two threads emit warnings while the owner reads the counters - the local receiver
/// ends at exactly 2N and the aggregate does not move; (2) the RAII collector gives the previous handler back on a normal exit and on an exception,
/// proven by a real later message. Both workers are joined before anything is disarmed or restored.
void runHandlerControls()
{
    constexpr int kPerThread = 100;

    // classification: only a warning with the marker, and only while armed
    check(!isControlMessage(QtWarningMsg, QString::fromLatin1(kControlMarker)), "H0: a marker message is NOT a control message while the receiver is disarmed");
    g_control.armed.store(true);
    check(isControlMessage(QtWarningMsg, QString::fromLatin1(kControlMarker) + QStringLiteral(" 1")), "H0: a marker warning is a control message while armed");
    check(!isControlMessage(QtWarningMsg, QStringLiteral("an unexpected warning")), "H0: an unmarked warning is never a control message");
    check(!isControlMessage(QtCriticalMsg, QString::fromLatin1(kControlMarker)), "H0: a marker message of another severity is never a control message");
    g_control.armed.store(false);

    // H1: concurrent warnings
    const int aggregateBefore = g_qtMessages.load();
    g_control.seen.store(0);
    g_control.armed.store(true);
    int lastSeen = 0;
    bool monotonic = true;
    bool finished = false;
    {
        std::jthread first([] { emitControlWarnings(kPerThread); });
        std::jthread second([] { emitControlWarnings(kPerThread); });
        QElapsedTimer timer;
        timer.start();
        while (g_control.seen.load() < 2 * kPerThread) {   // the owner reads the live counter while both workers write
            const int now = g_control.seen.load();
            if (now < lastSeen) monotonic = false;
            lastSeen = now;
            if (timer.elapsed() > 10000) break;
            QThread::msleep(1);
        }
        finished = g_control.seen.load() >= 2 * kPerThread;
    }   // both jthreads are joined here, BEFORE the receiver is disarmed
    g_control.armed.store(false);
    if (!finished) fault("H1: the two workers did not deliver their warnings within 10 s");
    check(finished && g_control.seen.load() == 2 * kPerThread, "H1: after the join the local receiver holds exactly 2N expected warnings");
    check(monotonic, "H1: the live counter never went backwards while the owner read it");
    check(g_qtMessages.load() == aggregateBefore, "H1: the expected warnings did not reach the aggregate counter (nothing was subtracted or reset)");

    // H2: the RAII collector gives the previous handler back (normal exit and exception)
    const QtMessageHandler original = currentMessageHandler();
    check(original != nullptr, "H2: the main collector's handler is installed");
    qInstallMessageHandler(&probeHandler);
    check(currentMessageHandler() == &probeHandler, "H2: the local probe handler is installed");
    const int aggregateH2 = g_qtMessages.load();
    {
        QtMessageCollector inner;
        check(currentMessageHandler() != &probeHandler, "H2: the inner collector replaced the probe handler while it lives");
    }
    check(currentMessageHandler() == &probeHandler, "H2: a normal scope exit restored the previous (probe) handler");
    g_probeSeen.store(0);
    qWarning("v16-probe after the normal exit");
    check(g_probeSeen.load() == 1, "H2: a real later message reaches the restored probe handler after the normal exit");

    bool caught = false;
    try {
        QtMessageCollector inner;
        throw std::runtime_error("handler control");
    } catch (const std::runtime_error&) {
        caught = true;   // the exception reached the outer catch
    }
    check(caught, "H2: the exception reached the outer catch");
    check(currentMessageHandler() == &probeHandler, "H2: an exception exit restored the previous (probe) handler");
    g_probeSeen.store(0);
    qWarning("v16-probe after the exception");
    check(g_probeSeen.load() == 1, "H2: a real later message reaches the restored probe handler after the exception");
    check(g_qtMessages.load() == aggregateH2, "H2: the probe messages did not reach the aggregate counter");

    qInstallMessageHandler(original);   // the original handler is back at the end of the controls
    check(currentMessageHandler() == original, "H2: the main collector's handler was restored at the end of the controls");
}

void runAll()
{
    runW1toW3();
    runW4();
    runN1();
}

} // namespace

int main(int argc, char* argv[])
{
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);   // before the first window; see the file comment
    QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("AIOrchestratorV16HostWindowPolicyTests"));

    int exitCode = 0;
    {
        QtMessageCollector collector;   // destroyed (handler restored) before the application object
        if (QGuiApplication::platformName() != QLatin1String("windows")) {
            fault("the real Windows platform plugin is required (a real HWND); no offscreen substitute");
        } else {
            try {
                runHandlerControls();
            } catch (const std::exception& error) {
                fault("an exception left the handler controls");
                std::fprintf(stderr, "exception: %s\n", error.what());
            } catch (...) {
                fault("a non-standard exception left the handler controls");
            }
            try {
                runAll();
            } catch (const std::exception& error) {
                fault("an exception left a check");
                std::fprintf(stderr, "exception: %s\n", error.what());
            } catch (...) {
                fault("a non-standard exception left a check");
            }
        }
    }

    std::cout << "V16 host window policy tests: " << g_checks << " checks, " << g_failures << " failures, " << g_faults << " fixture faults, " << g_qtMessages
              << " Qt warnings\n";
    if (g_checks == 0) {
        std::cerr << "FAIL: no check ran\n";
        exitCode = 1;
    }
    if (g_failures != 0 || g_faults != 0 || g_qtMessages != 0) exitCode = 1;
    if (exitCode == 0) std::cout << "PASS\n";
    return exitCode;
}
