#include "DraftsPopupReadinessTests.hpp"
#include "../test_support/PopupTestSupport.hpp"

#include <QMetaObject>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QUrl>

#include <cstdio>
#include <cstdlib>
#include <memory>

namespace {

using namespace std::chrono_literals;

void check(bool condition, const char* message)
{
    if (condition) return;
    std::fprintf(stderr, "[drafts-popup-readiness] FAILED: %s\n", message);
    std::fflush(stderr);
    std::abort();
}

int countNamed(QQuickItem* root, const QString& name, bool visibleOnly = false)
{
    if (!root) return 0;
    int count = root->objectName() == name && (!visibleOnly || root->isVisible()) ? 1 : 0;
    for (auto* child : root->childItems()) count += countNamed(child, name, visibleOnly);
    return count;
}

} // namespace

void runDraftsPopupReadinessTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors)
{
    // Real DraftsDialog and the same Loader -> Qt.callLater(open) lifecycle as
    // RunsPage. No provider, database or substitute badge implementation.
    QQmlComponent component(&engine);
    component.setData(R"QML(
import QtQuick
import QtQuick.Controls
import UI_AI_Orchestrator
Item {
    id: root
    required property var hostRef
    required property var colorsRef
    property bool queueOpen: true
    width: 1000; height: 800
    function loadDrafts() { loader.active = true }
    Loader {
        id: loader
        objectName: "readinessLoader"
        anchors.fill: parent
        active: false
        sourceComponent: Component {
            DraftsDialog {
                hostWindow: root.hostRef
                colors: root.colorsRef
                projectsSnapshot: [{projectId: "p", name: "Project"}]
                draftsModel: [
                    {draftId: "a", projectId: "p", name: "Model task", updatedAt: new Date(0),
                     groupId: "g", groupTitle: "History page", groupOrdinal: 0, groupDraftCount: 2,
                     groupOrigin: "chat_message", dependsOnTitles: [], sourceRunCount: 0, edited: false,
                     task: "Create the model", launchMode: "custom_roster", roster: [], maxParallelism: 1},
                    {draftId: "b", projectId: "p", name: "View task", updatedAt: new Date(0),
                     groupId: "g", groupTitle: "History page", groupOrdinal: 1, groupDraftCount: 2,
                     groupOrigin: "chat_message", dependsOnTitles: ["Model task"], sourceRunCount: 0, edited: false,
                     task: "Create the view", launchMode: "custom_roster", roster: [], maxParallelism: 1}
                ]
                // A controlled transition proves that visible alone is not opened.
                enter: Transition { PauseAnimation { duration: 60 } }
                exit: Transition {}
                property bool sawEntering: false
                onVisibleChanged: if (visible && !opened) sawEntering = true
                onClosed: loader.active = false
            }
        }
        onActiveChanged: if (active && root.queueOpen) Qt.callLater(function () {
            if (loader.item) loader.item.open()
        })
    }
}
)QML", QUrl(QStringLiteral("qrc:/drafts-readiness/Harness.qml")));
    if (component.isError()) std::fprintf(stderr, "%s\n", component.errorString().toUtf8().constData());
    check(component.isReady(), "the real Drafts dialog harness compiles");

    QQuickWindow window;
    window.resize(1000, 800);
    std::unique_ptr<QObject> owner(component.createWithInitialProperties({
        {QStringLiteral("hostRef"), QVariant::fromValue(hostWindow)},
        {QStringLiteral("colorsRef"), colors}}));
    check(owner != nullptr, "the harness is created");
    auto* root = qobject_cast<QQuickItem*>(owner.get());
    check(root != nullptr, "the harness is an item");
    root->setParentItem(window.contentItem());
    window.show();
    check(ai::ui::test_support::waitForCondition("Drafts harness exposed", [&] { return window.isExposed(); }, 5s), "exposed");
    auto* loader = root->findChild<QObject*>(QStringLiteral("readinessLoader"));
    check(loader != nullptr, "the Loader exists");

    // First open and fresh Loader after closing: construction is deliberately
    // observed synchronously, before ANY event pump can deliver callLater.
    for (int opening = 0; opening < 2; ++opening) {
        check(QMetaObject::invokeMethod(root, "loadDrafts"), "activate the Loader");
        auto* popup = loader->property("item").value<QObject*>();
        check(popup != nullptr, "the dialog has been instantiated");
        auto* content = qobject_cast<QQuickItem*>(popup->property("contentItem").value<QObject*>());
        const bool oldPredicate = countNamed(content, QStringLiteral("draftGroupBadge")) == 2;
        const int beforeOrigin = countNamed(content, QStringLiteral("draftOriginBadge"), true);
        const int beforeDependency = countNamed(content, QStringLiteral("draftDependencyBadge"), true);
        check(oldPredicate && !popup->property("visible").toBool() && !popup->property("opened").toBool(),
            "the old delegate-count predicate accepts a not-yet-open dialog");
        check(beforeOrigin == 0 && beforeDependency == 0, "the original visibility assertion would fail before queued open");
        std::fprintf(stderr, "[drafts-popup-readiness] opening=%d oldPredicate=1 visible=0 opened=0 origin=%d dependency=%d\n",
            opening, beforeOrigin, beforeDependency);

        check(ai::ui::test_support::waitForPopupOpened(popup), "wait for the public opened state");
        check(countNamed(content, QStringLiteral("draftOriginBadge"), true) == 2
            && countNamed(content, QStringLiteral("draftDependencyBadge"), true) == 1
            && countNamed(content, QStringLiteral("draftEditedBadge"), true) == 0,
            "the unchanged 2/1/0 badge contract holds after opened");
        check(popup->property("sawEntering").toBool() && popup->property("opened").toBool(),
            "readiness waits beyond the visible-but-entering state");
        check(QMetaObject::invokeMethod(popup, "close"), "close the dialog");
        check(ai::ui::test_support::waitForCondition("Drafts Loader unloads", [&] {
            return !loader->property("active").toBool();
        }, 5s), "the next open must use a new instance");
    }

    check(root->setProperty("queueOpen", false), "disable dispatch of open in the negative control");
    check(QMetaObject::invokeMethod(root, "loadDrafts"), "instantiate a dialog that is never opened");
    auto* closedPopup = loader->property("item").value<QObject*>();
    check(closedPopup != nullptr, "closed negative control exists");
    check(!ai::ui::test_support::waitForPopupOpened(closedPopup, 20ms), "an unopened popup times out instead of passing");
    std::fprintf(stderr, "[drafts-popup-readiness] queued open, transition, reopening and unopened refusal passed\n");
}
