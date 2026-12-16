#pragma once

// L1-7k (design sections 136 and 137.3): the visible side of the host's input lock.
//
// The lock hook disables the content item, which looks like a hang to the owner (the launcher redirects stderr to a file, so the window is the only
// channel). showInputLockedNotice() changes ONLY the native caption to one fixed text. It does not close the window, run an event loop, show a dialog,
// enable the content, log, or read the audit; the caption is correct for the normal limit lock as well as for a stop. A null window is ignored. Owner
// thread only.

class QQuickWindow;

namespace v16 {

void showInputLockedNotice(QQuickWindow* window);

} // namespace v16
