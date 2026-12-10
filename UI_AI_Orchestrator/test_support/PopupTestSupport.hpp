#pragma once

#include "QtTestSupport.hpp"

#include <QObject>
#include <QPointer>
#include <QVariant>

namespace ai::ui::test_support {

// Popup content can exist before a queued open() has run. Use the public
// lifecycle state, not the presence of delegates or an arbitrary event count.
inline bool waitForPopupOpened(QObject* popup,
    std::chrono::milliseconds timeout = std::chrono::seconds(5))
{
    const QPointer<QObject> guarded(popup);
    return waitForCondition("QML popup opened", [&] {
        return guarded && guarded->property("opened").toBool();
    }, [&] {
        if (!guarded) return std::string("popup destroyed or missing");
        return "visible=" + std::to_string(guarded->property("visible").toBool())
            + ", opened=" + std::to_string(guarded->property("opened").toBool());
    }, timeout);
}

} // namespace ai::ui::test_support
