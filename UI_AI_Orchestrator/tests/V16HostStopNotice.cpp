#include "V16HostStopNotice.hpp"

#include <QQuickWindow>
#include <QString>

namespace v16 {

void showInputLockedNotice(QQuickWindow* window)
{
    if (window == nullptr) return;
    const QString text = QStringLiteral("V16 INPUT LOCKED - wait for report; close top X");
    if (window->title() != text) window->setTitle(text);   // repeated calls leave the caption as it is
}

} // namespace v16
