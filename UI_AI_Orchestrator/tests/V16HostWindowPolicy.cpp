// L1-7g (design section 121): see V16HostWindowPolicy.hpp. Qt window flags + a read-only look at the Win32 state of the current native handle.

#include "V16HostWindowPolicy.hpp"

#include <QGuiApplication>
#include <QQuickWindow>
#include <QString>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace v16 {

namespace {

NativeFrameResult refused(const char* code)
{
    NativeFrameResult result;
    result.ok = false;
    result.code = code;
    return result;
}

#if defined(_WIN32)
/// Reads the real Win32 state of the window's CURRENT native handle; "ok" only when a caption, a system menu and an ENABLED Close command exist.
const char* verifyNativeFrame(QQuickWindow& window)
{
    const WId id = window.winId();   // creates the platform window if it does not exist yet; never a handle remembered from before setFlags()
    if (id == 0) return "native.handle";
    const HWND hwnd = reinterpret_cast<HWND>(id);
    if (!IsWindow(hwnd)) return "native.handle";
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CAPTION) != WS_CAPTION || (style & WS_SYSMENU) == 0) return "native.style";
    const HMENU menu = GetSystemMenu(hwnd, FALSE);   // FALSE: the window's own copy, nothing to destroy
    if (menu == nullptr) return "native.sysmenu";
    const UINT state = GetMenuState(menu, SC_CLOSE, MF_BYCOMMAND);
    if (state == static_cast<UINT>(-1)) return "native.close";   // no Close command at all
    if ((state & (MF_GRAYED | MF_DISABLED)) != 0) return "native.close";
    return nullptr;
}
#endif

} // namespace

NativeFrameResult applyNativeFrame(QQuickWindow& window)
{
#if defined(_WIN32)
    // A native frame is a Windows concept: offscreen/minimal platforms cannot confirm it, so they are refused instead of "succeeding".
    if (QGuiApplication::platformName() != QLatin1String("windows")) return refused("native.platform");

    const bool wasVisible = window.isVisible();
    Qt::WindowFlags flags = window.flags();
    flags &= ~Qt::FramelessWindowHint;
    flags |= Qt::Window | Qt::WindowTitleHint | Qt::WindowSystemMenuHint | Qt::WindowCloseButtonHint;
    if (window.flags() != flags) window.setFlags(flags);   // may change the style, the frame and (depending on Qt) the native handle

    // Qt may hide a window while it changes the frame; only a window that WAS visible (and so passed admission) is shown again.
    if (wasVisible && !window.isVisible()) window.setVisible(true);

    if ((window.flags() & Qt::FramelessWindowHint) != 0) return refused("native.flags");
    const char* problem = verifyNativeFrame(window);
    if (problem != nullptr) return refused(problem);

    NativeFrameResult result;
    result.ok = true;
    result.code = "ok";
    return result;
#else
    (void)window;
    return refused("native.platform");
#endif
}

} // namespace v16
