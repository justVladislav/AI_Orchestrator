// L1-7g (design section 121): the window policy of the NON-SHIPPED manual V16 host.
//
// Why it exists: the real `Main.qml` is FRAMELESS and draws its own title bar INSIDE the window content. The host's fail-closed lock disables
// `contentItem()`, so after a Qt warning the owner could not use that QML close button either (L1-7f, design section 120). The fix is a SECOND, native
// way out: an ordinary Windows frame with the system menu and the Close button, which does not depend on the content item at all.
//
// Contract (no external text, only the fixed codes below):
//   - the argument is a REFERENCE: a null window is not a valid input (the caller already holds the real window); nothing here is dereferenced blindly;
//   - the helper changes ONLY the window flags (removes FramelessWindowHint, makes WindowTitleHint / WindowSystemMenuHint / WindowCloseButtonHint
//     explicit), restores the window's visibility if Qt changed it, and then VERIFIES the real Win32 state of the CURRENT native handle (it never keeps
//     an older handle): WS_CAPTION, WS_SYSMENU and an enabled SC_CLOSE in the system menu;
//   - it never enables or disables the content item, never closes, hides or shows a window that was not visible, and has no callbacks or timers;
//   - it touches no catalog, audit, network, database or credential store.
// A refusal means "the native frame could NOT be confirmed": the host must stop with a non-zero exit and must not pretend the fix works.

#pragma once

class QQuickWindow;

namespace v16 {

struct NativeFrameResult {
    bool ok = false;
    /// One of the fixed ASCII codes: "ok", "native.platform", "native.flags", "native.handle", "native.style", "native.sysmenu", "native.close".
    const char* code = "native.platform";
};

/// Gives `window` an ordinary system frame (title, system menu, Close) and confirms it on the current native handle. Call it ONLY for a window that
/// has passed the host's admission checks, before the event loop is entered.
NativeFrameResult applyNativeFrame(QQuickWindow& window);

} // namespace v16
