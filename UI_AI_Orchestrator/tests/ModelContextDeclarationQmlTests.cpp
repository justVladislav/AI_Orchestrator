#include "ModelContextDeclarationQmlTests.hpp"

#include "../test_support/OwnedTempDirectory.hpp"
#include "../test_support/QtTestSupport.hpp"

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/backend/BackendRuntime.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/ModelContextDeclarationProjection.hpp>
#include <ai/ui/ProjectController.hpp>
#include <ai/ui/RunController.hpp>

#include <QColor>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QMetaObject>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickWindow>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
namespace app = ai::application;
namespace ctx = ai::ui::model_context_declaration;
namespace fs = std::filesystem;

// ---- checks: they stay active under NDEBUG and say what failed ----------------------------------------------------------------------
void check(bool condition, const std::string& what)
{
    if (condition) return;
    std::fprintf(stderr, "[model-context-declaration-qml] FAILED: %s\n", what.c_str());
    std::fflush(stderr);
    std::abort();
}

void stage(const char* name)
{
    std::fprintf(stderr, "[model-context-declaration-qml] stage: %s\n", name);
    std::fflush(stderr);
}

void settle(int cycles = 30)
{
    for (int cycle = 0; cycle < cycles; ++cycle) ai::ui::test_support::pumpOneEventCycle();
}

template<typename Predicate>
void until(const std::string& label, Predicate predicate)
{
    check(ai::ui::test_support::waitForCondition(label.c_str(), predicate, 10s), "timeout: " + label);
}

template<typename T>
T must(ai::common::Result<T> result, const std::string& what)
{
    check(result.success(), what + ": " + (result.success() ? std::string() : result.error()->code));
    return std::move(result.value());
}

void must(const ai::common::Result<void>& result, const std::string& what)
{
    check(result.success(), what + ": " + (result.success() ? std::string() : result.error()->code));
}

QRectF sceneRectOf(QObject* object)
{
    auto* item = qobject_cast<QQuickItem*>(object);
    check(item != nullptr, "a visual item");
    return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
}

// the same 0.5 tolerance as the accepted C7 comparator
bool inside(QObject* inner, const QRectF& outer)
{
    const QRectF rect = sceneRectOf(inner);
    return rect.left() >= outer.left() - 0.5 && rect.right() <= outer.right() + 0.5 && rect.top() >= outer.top() - 0.5 && rect.bottom() <= outer.bottom() + 0.5;
}

// the text lies inside the scene rectangle of EVERY ancestor that clips; a zero or negative viewport is a failure
bool insideEveryClip(QQuickItem* text)
{
    const QRectF target = sceneRectOf(text);
    for (QQuickItem* item = text->parentItem(); item != nullptr; item = item->parentItem()) {
        if (!item->clip()) continue;
        const QRectF clip = sceneRectOf(item);
        if (!(clip.width() > 0) || !(clip.height() > 0)) return false;
        if (!(target.left() >= clip.left() - 0.5 && target.right() <= clip.right() + 0.5 && target.top() >= clip.top() - 0.5 && target.bottom() <= clip.bottom() + 0.5)) return false;
    }
    return true;
}

// brings the centre of `target` into the visible part of every Flickable above it (innermost first), as an ordinary scroll does
void revealInFlickables(QQuickItem* target)
{
    for (QQuickItem* parent = target->parentItem(); parent != nullptr; parent = parent->parentItem()) {
        if (parent->metaObject()->indexOfProperty("contentY") < 0 || parent->metaObject()->indexOfProperty("contentHeight") < 0) continue;
        auto* content = parent->property("contentItem").value<QQuickItem*>();
        if (content == nullptr) continue;
        const QPointF inContent = target->mapToItem(content, QPointF(target->width() / 2, target->height() / 2));
        const double viewport = parent->height();
        const double total = parent->property("contentHeight").toDouble();
        parent->setProperty("contentY", std::clamp(inContent.y() - viewport / 2, 0.0, std::max(0.0, total - viewport)));
    }
    settle(10);
}

void collectNamed(QQuickItem* root, const QString& name, std::vector<QQuickItem*>& out)
{
    if (root->objectName() == name) out.push_back(root);
    for (QQuickItem* child : root->childItems()) collectNamed(child, name, out);
}

// the one primary footer button of the dialog (it has no object name): "Start test run" or "Queue real run"
void collectStart(QQuickItem* root, std::vector<QQuickItem*>& out)
{
    const QString text = root->property("text").toString();
    if (root->property("primary").toBool() && (text == QStringLiteral("Start test run") || text == QStringLiteral("Queue real run"))) out.push_back(root);
    for (QQuickItem* child : root->childItems()) collectStart(child, out);
}

QObject* mustChild(QObject* root, const char* name)
{
    QObject* found = root->findChild<QObject*>(QString::fromLatin1(name));
    check(found != nullptr, std::string("the object is missing: ") + name);
    return found;
}
bool flag(QObject* object, const char* name) { return object->property(name).toBool(); }
QString textOf(QObject* object) { return object->property("text").toString(); }

// ---- the private catalog: the REAL service over in-memory repositories ---------------------------------------------------------------------
class CountingModels final : public app::IModelRepository {
public:
    explicit CountingModels(const app::IProviderRepository& providers)
        : inner(providers)
    {
    }
    app::InMemoryModelRepository inner;
    int grants {0};
    int revokes {0};
    std::optional<ai::common::Error> listFailure;

    ai::common::Result<app::Model> insert(app::Model value) override { return inner.insert(std::move(value)); }
    ai::common::Result<app::Model> update(app::Model value) override { return inner.update(std::move(value)); }
    [[nodiscard]] ai::common::Result<std::optional<app::Model>> findById(const app::ModelId& id) const override { return inner.findById(id); }
    [[nodiscard]] ai::common::Result<std::vector<app::Model>> listAll(const std::optional<app::ProviderId>& providerId = std::nullopt) const override
    {
        if (listFailure) return ai::common::Result<std::vector<app::Model>>::failure(*listFailure);
        return inner.listAll(providerId);
    }
    ai::common::Result<void> setDefaultModel(const app::ProviderId& providerId, const app::ModelId& modelId) override
    {
        return inner.setDefaultModel(providerId, modelId);
    }
    ai::common::Result<void> remove(const app::ModelId& id) override { return inner.remove(id); }
    ai::common::Result<void> grantAgentToolAdmission(const app::AgentToolAdmissionGrant& grant) override
    {
        ++grants;
        return inner.grantAgentToolAdmission(grant);
    }
    ai::common::Result<void> revokeAgentToolAdmission(const app::ModelId& id) override
    {
        ++revokes;
        return inner.revokeAgentToolAdmission(id);
    }
};

struct Catalog {
    app::InMemoryProviderRepository providers;
    CountingModels models {providers};
    app::ProviderCatalogService service {providers, models};
    std::string localId;
    std::string cloudId;
    // two local models carry ONE display name: their labels are identical, only the stable ids tell them apart
    std::string ordinary;   // 32768 / 4096
    std::string zeroWindow; // 0 / 4096, display name "Same" as well
    std::string exceeding;  // 4096 / 8192
    std::string zeroOutput; // 8192 / 0
    std::string bothZero;   // 0 / 0
    std::string cloud;      // 32768 / 4096

    Catalog()
    {
        localId = must(service.createProvider({"Local", "local", "http://127.0.0.1:18080/v1", true, std::nullopt}), "local provider");
        cloudId = must(service.createProvider({"Cloud", "openai", "https://api.openai.com", true, std::nullopt}), "cloud provider");
        ordinary = addModel(localId, "m-ordinary", "Same", 32768, 4096);
        zeroWindow = addModel(localId, "m-zero-window", "Same", 0, 4096);
        exceeding = addModel(localId, "m-exceeds", "Other", 4096, 8192);
        zeroOutput = addModel(localId, "m-zero-output", "Third", 8192, 0);
        bothZero = addModel(localId, "m-both-zero", "Fourth", 0, 0);
        cloud = addModel(cloudId, "gpt-x", "Cloud", 32768, 4096);
        must(service.setModelAgentToolAdmission(ordinary, true), "grant the ordinary model");
    }
    std::string addModel(const std::string& providerId, const char* apiModelId, const char* displayName, std::uint64_t window, std::uint64_t output)
    {
        app::CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = apiModelId;
        request.displayName = displayName;
        request.contextWindowTokens = window;
        request.maxOutputTokens = output;
        return must(service.createModel(request), "model");
    }
    void setSettings(const std::string& modelId, std::uint64_t window, std::uint64_t output)
    {
        const auto stored = must(service.findModel(modelId), "find the model");
        check(stored.has_value(), "the model exists");
        app::UpdateModelRequest request;
        request.id = modelId;
        request.apiModelId = stored->apiModelId;
        request.displayName = stored->displayName;
        request.contextWindowTokens = window;
        request.maxOutputTokens = output;
        must(service.updateModel(request), "update the settings");
    }
};

// The directory is OWNED: created exclusively, deleted only as its own leaf, with an observable cleanup result. The run function states that
// result AFTER the bridge and the runtime that use it are destroyed.
struct TempDatabase {
    ai::ui::test_support::OwnedTempDirectory directory {"aio-context-qml-"};
    [[nodiscard]] fs::path path(const char* name) const { return directory.file(std::string("state/") + name); }
    [[nodiscard]] QString pathQt(const char* name) const { return QString::fromStdWString(path(name).wstring()); }
};

int indexOf(const QVariantList& choices, const std::string& modelId)
{
    for (int index = 0; index < choices.size(); ++index) {
        if (choices[index].toMap().value("modelId").toString().toStdString() == modelId) return index;
    }
    check(false, "the choice is missing: " + modelId);
    return -1;
}

// ---- the REAL RosterMemberRow ----------------------------------------------------------------------------------------------------------------
const char* kRowHarness = R"QML(
import QtQuick
import UI_AI_Orchestrator

Item {
    id: root
    property var hostRef
    property var colorsRef
    property var choices: []
    property bool manifest: false
    property int primaryIndex: 0
    property int fallbackIndex: -1
    property real rowWidth: 520
    readonly property color warningColor: colorsRef.warning
    readonly property color neutralColor: colorsRef.textSecondary
    width: 640
    height: 420

    QtObject { id: historyHolder; property string history: "[]" }

    RosterMemberRow {
        objectName: "row"
        x: 10
        y: 10
        width: root.rowWidth
        hostWindow: root.hostRef
        colors: root.colorsRef
        historyStore: historyHolder
        agentChoices: root.choices
        fallbackChoices: [({ label: "None" })].concat(root.choices)
        manifestRoster: root.manifest
        instructionsApplicable: false
        index: 1
        role: "worker"
        instructions: ""
        modelChoiceIndex: root.primaryIndex
        maxAttempts: 1
        fallbackChoiceIndex: root.fallbackIndex
        fallbackMissing: false
        workspaceAccess: false
    }
}
)QML";

// the trace of a FAILED geometry predicate, printed before the unchanged assert fires (it feeds no decision)
std::string rectString(const QRectF& rect)
{
    char buffer[160];
    std::snprintf(buffer, sizeof buffer, "x=%.2f y=%.2f w=%.2f h=%.2f (l=%.2f t=%.2f r=%.2f b=%.2f)", rect.x(), rect.y(), rect.width(), rect.height(), rect.left(), rect.top(), rect.right(), rect.bottom());
    return buffer;
}

void dumpRowFailure(const std::string& what, QObject* row, QObject* text, QQuickWindow& window)
{
    std::fprintf(stderr, "[model-context-declaration-qml] TRACE %s\n", what.c_str());
    std::fprintf(stderr, "[model-context-declaration-qml]  row   scene: %s implicit=%.2fx%.2f\n", rectString(sceneRectOf(row)).c_str(), row->property("implicitWidth").toDouble(),
        row->property("implicitHeight").toDouble());
    std::fprintf(stderr, "[model-context-declaration-qml]  text  scene: %s content=%.2fx%.2f truncated=%d lines=%d\n", rectString(sceneRectOf(text)).c_str(),
        text->property("contentWidth").toDouble(), text->property("contentHeight").toDouble(), text->property("truncated").toBool() ? 1 : 0, text->property("lineCount").toInt());
    std::fprintf(stderr, "[model-context-declaration-qml]  window: 0,0 %dx%d dpr=%.3f\n", window.width(), window.height(), window.devicePixelRatio());
    int depth = 0;
    for (QQuickItem* item = qobject_cast<QQuickItem*>(text); item != nullptr; item = item->parentItem(), ++depth) {
        std::fprintf(stderr, "[model-context-declaration-qml]  chain[%d] %s '%s' scene=%s clip=%d visible=%d\n", depth, item->metaObject()->className(),
            item->objectName().toUtf8().constData(), rectString(sceneRectOf(item)).c_str(), item->clip() ? 1 : 0, item->isVisible() ? 1 : 0);
    }
    std::fflush(stderr);
}

void rowScenarios(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, Catalog& catalog, RunController& ready)
{
    stage("row");
    const int idxOrdinary = indexOf(ready.agentChoices(), catalog.ordinary);
    const int idxZeroWindow = indexOf(ready.agentChoices(), catalog.zeroWindow);
    const int idxExceeding = indexOf(ready.agentChoices(), catalog.exceeding);
    const int idxZeroOutput = indexOf(ready.agentChoices(), catalog.zeroOutput);
    const int idxBothZero = indexOf(ready.agentChoices(), catalog.bothZero);
    const int idxCloud = indexOf(ready.agentChoices(), catalog.cloud);
    check(ready.agentChoices()[idxOrdinary].toMap().value("label") == ready.agentChoices()[idxZeroWindow].toMap().value("label"),
        "row: two choices have the SAME label");

    QQmlComponent component(&engine);
    component.setData(kRowHarness, QUrl(QStringLiteral("qrc:/model-context-declaration/RowHarness.qml")));
    if (component.isError()) {
        for (const auto& error : component.errors()) std::fprintf(stderr, "[model-context-declaration-qml] %s\n", error.toString().toUtf8().constData());
    }
    check(component.isReady(), "row: the harness compiles");
    QQuickWindow window;
    window.resize(660, 440);
    QVariantMap initial;
    initial.insert(QStringLiteral("hostRef"), QVariant::fromValue(hostWindow));
    initial.insert(QStringLiteral("colorsRef"), colors);
    initial.insert(QStringLiteral("choices"), ready.agentChoices());
    std::unique_ptr<QObject> owner(component.createWithInitialProperties(initial));
    auto* root = qobject_cast<QQuickItem*>(owner.get());
    check(root != nullptr, "row: the harness is an item");
    root->setParentItem(window.contentItem());
    window.show();
    until("the row window is exposed", [&] { return window.isExposed(); });
    until("the row harness agrees with the window client", [&] {
        return window.width() > 0 && window.height() > 0 && std::abs(window.contentItem()->width() - window.width()) <= 0.5
            && std::abs(window.contentItem()->height() - window.height()) <= 0.5 && root->width() > 0 && root->height() > 0;
    });
    settle();

    QObject* row = mustChild(root, "row");
    QObject* contextText = mustChild(row, "rosterPrimaryContext");
    QObject* primary = mustChild(row, "rosterPrimaryAdmission");
    QObject* fallback = mustChild(row, "rosterFallbackAdmission");
    const auto setRoot = [&](const char* name, const QVariant& value) {
        root->setProperty(name, value);
        settle(15);
    };
    const auto shown = [&] { return flag(contextText, "visible") ? textOf(contextText) : QString(); };
    const QColor warning = root->property("warningColor").value<QColor>();
    const QColor neutral = root->property("neutralColor").value<QColor>();
    check(warning.isValid() && neutral.isValid() && warning != neutral, "row: the theme has two distinct colors for the notice");
    const auto contextColor = [&] { return contextText->property("color").value<QColor>(); };

    // each state has its own text, taken from the settings of the chosen model by its stable id
    setRoot("primaryIndex", idxOrdinary);
    check(shown() == ctx::textDeclared(32768, 4096) && contextColor() == neutral, "row: the ordinary model: a neutral statement");
    setRoot("primaryIndex", idxZeroWindow);
    check(shown() == ctx::textWindowNotDeclared() && contextColor() == warning, "row: the same label, another id: its own text, a warning color");
    setRoot("primaryIndex", idxExceeding);
    check(shown() == ctx::textOutputExceedsWindow(4096, 8192) && contextColor() == warning, "row: 4096 / 8192");
    setRoot("primaryIndex", idxZeroOutput);
    check(shown() == ctx::textOutputNotDeclared() && contextColor() == warning, "row: output not set");
    setRoot("primaryIndex", idxBothZero);
    check(shown() == ctx::textWindowNotDeclared(), "row: both zero is the window text (no 128K default appears)");
    check(!shown().contains(QStringLiteral("128")), "row: no default number appears");
    // a cloud model and no selection state nothing
    setRoot("primaryIndex", idxCloud);
    check(!flag(contextText, "visible") && shown().isEmpty(), "row: a cloud model adds no context text");
    setRoot("primaryIndex", -1);
    check(!flag(contextText, "visible") && shown().isEmpty(), "row: no selection, no context text");
    setRoot("primaryIndex", 100);
    check(!flag(contextText, "visible"), "row: an index outside the list, no text");

    // the fallback panel keeps its own admission state and has NO context text of its own; the primary text is not replaced by it
    setRoot("primaryIndex", idxOrdinary);
    setRoot("fallbackIndex", idxZeroWindow);
    check(shown() == ctx::textDeclared(32768, 4096) && flag(fallback, "visible"), "row: the fallback does not replace the primary context text");
    check(mustChild(fallback, "agentAdmissionStateText") != nullptr, "row: the fallback admission panel is the existing one");
    // a Manifest roster hides the fallback, the primary context text stays
    setRoot("manifest", true);
    check(!flag(fallback, "visible") && shown() == ctx::textDeclared(32768, 4096), "row: a Manifest roster hides the fallback and keeps the primary text");
    setRoot("manifest", false);
    setRoot("fallbackIndex", -1);

    // changed settings in the catalog, a re-read, new choices: the same selection shows the new numbers
    catalog.setSettings(catalog.ordinary, 16384, 2048);
    ready.refreshAgentChoices();
    until("the new settings are read", [&] {
        return !ready.agentChoicesLoading() && ready.agentChoices()[idxOrdinary].toMap().value("modelContextDeclarationMessage").toString() == ctx::textDeclared(16384, 2048);
    });
    setRoot("choices", ready.agentChoices());
    check(shown() == ctx::textDeclared(16384, 2048), "row: changed choices update the text of the same selection");
    check(primary != nullptr && flag(primary, "visible"), "row: the admission panel is still shown for the local model");

    // a failed read: an applicable choice says unavailable, a cloud choice still says nothing
    catalog.models.listFailure = ai::common::Error {"db.down", "detail"};
    ready.refreshAgentChoices();
    until("the stale choices", [&] { return !ready.agentChoicesLoading() && ready.agentChoices()[idxOrdinary].toMap().value("modelContextDeclarationState") == "unavailable"; });
    setRoot("choices", ready.agentChoices());
    check(shown() == ctx::textUnavailable() && contextColor() == warning, "row: after a failed read the local choice is unavailable");
    setRoot("primaryIndex", idxCloud);
    check(!flag(contextText, "visible"), "row: a cloud choice stays silent after a failed read");
    catalog.models.listFailure.reset();
    ready.refreshAgentChoices();
    until("the choices are restored", [&] { return !ready.agentChoicesLoading() && ready.agentChoices()[idxOrdinary].toMap().value("modelContextDeclarationState") == "declared"; });
    setRoot("choices", ready.agentChoices());
    setRoot("primaryIndex", idxOrdinary);
    check(shown() == ctx::textDeclared(16384, 2048), "row: a later read restores the statement");
    // the permission was never touched by any of this
    check(catalog.models.grants == 1 && catalog.models.revokes == 0, "row: no permission write");

    // geometry: an ordinary and a narrow row, plain wrapped text inside the row, the window and every clip
    for (const double rowWidth : {420.0, 300.0}) {
        setRoot("rowWidth", rowWidth);
        for (const int selected : {idxOrdinary, idxExceeding, idxZeroWindow}) {
            setRoot("primaryIndex", selected);
            const std::string what = "row width " + std::to_string(static_cast<int>(rowWidth)) + ", choice " + std::to_string(selected);
            check(flag(contextText, "visible"), what + ": visible");
            check(contextText->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), what + ": plain text");
            check(contextText->property("wrapMode").toInt() != 0, what + ": wraps (not NoWrap)");
            const double width = contextText->property("width").toDouble();
            const double height = contextText->property("height").toDouble();
            check(!contextText->property("truncated").toBool() && contextText->property("contentWidth").toDouble() <= width + 0.5
                      && contextText->property("contentHeight").toDouble() <= height + 0.5,
                what + ": the text fits its own box");
            if (!inside(contextText, sceneRectOf(row))) dumpRowFailure(what, row, contextText, window);
            check(inside(contextText, sceneRectOf(row)), what + ": inside the row");
            check(inside(contextText, QRectF(0, 0, window.width(), window.height())), what + ": inside the window");
            check(insideEveryClip(qobject_cast<QQuickItem*>(contextText)), what + ": inside every clipping viewport");
        }
    }

    // the catalog is the next scenario's starting point: the settings this scenario changed are put back and re-read
    catalog.setSettings(catalog.ordinary, 32768, 4096);
    ready.refreshAgentChoices();
    until("the original settings are read", [&] {
        return !ready.agentChoicesLoading() && ready.agentChoices()[idxOrdinary].toMap().value("modelContextDeclarationMessage").toString() == ctx::textDeclared(32768, 4096);
    });
}

// ---- the REAL NewRunDialog -------------------------------------------------------------------------------------------------------------------
const char* kDialogHarness = R"QML(
import QtQuick
import UI_AI_Orchestrator

Item {
    id: root
    property var hostRef
    property var colorsRef
    property var bridgeRef
    property var choices: []
    property int startSignals: 0
    anchors.fill: parent

    NewRunDialog {
        id: dlg
        objectName: "newRunDialog"
        hostWindow: root.hostRef
        colors: root.colorsRef
        backend: root.bridgeRef
        projectsModel: root.bridgeRef.projects.model
        executionProfilesModel: root.bridgeRef.executionProfiles.runnableProfiles
        agentChoices: root.choices
        onRunAccepted: root.startSignals += 1
        onRosterRunAccepted: root.startSignals += 1
    }
}
)QML";

void dialogScenarios(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge, Catalog& catalog, RunController& ready,
    TempDatabase& database)
{
    stage("dialog");
    // a real project, so that Start can be enabled by the dialog's OWN predicates (title, task, project, roster)
    const fs::path projectRoot = database.directory.file("project-root");
    fs::create_directories(projectRoot);
    const QString projectId = bridge.projectController().createProject(
        QStringLiteral("Context notice project"), QStringLiteral("L5-1"), QString::fromStdWString(projectRoot.wstring()));
    check(!projectId.isEmpty(), "dialog: a project exists");
    until("the project is listed", [&] { return bridge.projectController().model()->rowCount() > 0; });

    QQmlComponent component(&engine);
    component.setData(kDialogHarness, QUrl(QStringLiteral("qrc:/model-context-declaration/DialogHarness.qml")));
    if (component.isError()) {
        for (const auto& error : component.errors()) std::fprintf(stderr, "[model-context-declaration-qml] %s\n", error.toString().toUtf8().constData());
    }
    check(component.isReady(), "dialog: the harness compiles");
    QQuickWindow dialogWindow;
    dialogWindow.resize(1220, 940);
    QVariantMap initial;
    initial.insert(QStringLiteral("hostRef"), QVariant::fromValue(hostWindow));
    initial.insert(QStringLiteral("colorsRef"), colors);
    initial.insert(QStringLiteral("bridgeRef"), QVariant::fromValue<QObject*>(&bridge));
    initial.insert(QStringLiteral("choices"), ready.agentChoices());
    std::unique_ptr<QObject> owner(component.createWithInitialProperties(initial));
    auto* root = qobject_cast<QQuickItem*>(owner.get());
    check(root != nullptr, "dialog: the harness is an item");
    root->setParentItem(dialogWindow.contentItem());
    dialogWindow.show();
    until("the dialog window is exposed", [&] { return dialogWindow.isExposed(); });
    // the root and the contentItem follow the ACTUAL logical client of the window (the accepted C7 fixture rule), never a requested size
    until("the dialog root follows the logical client of its window", [&] {
        const QRectF client(0, 0, dialogWindow.width(), dialogWindow.height());
        const auto closeTo = [&](QQuickItem* item) {
            const QRectF scene = item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
            return std::abs(scene.left() - client.left()) <= 0.5 && std::abs(scene.top() - client.top()) <= 0.5 && std::abs(scene.right() - client.right()) <= 0.5
                && std::abs(scene.bottom() - client.bottom()) <= 0.5;
        };
        return client.width() > 0 && client.height() > 0 && root->width() > 0 && root->height() > 0 && closeTo(root) && closeTo(dialogWindow.contentItem());
    });
    QObject* dialog = mustChild(root, "newRunDialog");

    const auto entry = [&](const char* name, int position, const std::string& modelId) {
        QVariantMap value;
        value.insert(QStringLiteral("agentName"), QString::fromLatin1(name));
        value.insert(QStringLiteral("role"), QString::fromLatin1(name));
        value.insert(QStringLiteral("instructions"), QString());
        value.insert(QStringLiteral("providerId"), QString::fromStdString(modelId == catalog.cloud ? catalog.cloudId : catalog.localId));
        value.insert(QStringLiteral("modelId"), QString::fromStdString(modelId));
        value.insert(QStringLiteral("fallbackProviderId"), QString());
        value.insert(QStringLiteral("fallbackModelId"), QString());
        value.insert(QStringLiteral("maxAttempts"), 1);
        value.insert(QStringLiteral("workspaceAccess"), false);
        value.insert(QStringLiteral("stageType"), position == 0 ? QStringLiteral("architect") : QStringLiteral("agent-%1").arg(position + 1));
        value.insert(QStringLiteral("position"), position);
        value.insert(QStringLiteral("leadArchitect"), position == 0);
        value.insert(QStringLiteral("dependencies"), QVariantList());
        value.insert(QStringLiteral("timeoutMs"), 300000);
        return value;
    };
    QVariantMap prefill;
    prefill.insert(QStringLiteral("title"), QStringLiteral("Context notice roster"));
    prefill.insert(QStringLiteral("task"), QStringLiteral("A task"));
    prefill.insert(QStringLiteral("projectId"), projectId);
    prefill.insert(QStringLiteral("workspacePath"), QString());
    prefill.insert(QStringLiteral("launchMode"), QStringLiteral("custom_roster"));
    prefill.insert(QStringLiteral("workflowId"), QString());
    prefill.insert(QStringLiteral("maxParallelism"), 2);
    prefill.insert(QStringLiteral("providerBudget"), QVariantMap());
    prefill.insert(QStringLiteral("interfaceContracts"), QVariantList());
    prefill.insert(QStringLiteral("isDraft"), false);
    prefill.insert(QStringLiteral("allowEvidenceBackedNoChanges"), false);
    prefill.insert(QStringLiteral("automaticVerificationRepair"), true);
    // the lead has ordinary settings, the second member has a zero window (the SAME label), the third is a cloud model
    prefill.insert(QStringLiteral("roster"), QVariantList {entry("lead", 0, catalog.ordinary), entry("worker-a", 1, catalog.zeroWindow), entry("worker-b", 2, catalog.cloud)});
    check(dialog->setProperty("prefillData", prefill), "dialog: the prefill is set");
    check(QMetaObject::invokeMethod(dialog, "open"), "dialog: open");
    until("the dialog is open", [&] { return flag(dialog, "opened"); });
    settle(30);

    const auto rows = [&] {
        std::vector<QQuickItem*> found;
        collectNamed(qobject_cast<QQuickItem*>(dialog->property("contentItem").value<QObject*>()), QStringLiteral("rosterMemberRow"), found);
        std::sort(found.begin(), found.end(), [](QQuickItem* left, QQuickItem* right) { return left->property("index").toInt() < right->property("index").toInt(); });
        return found;
    };
    until("the three roster rows exist", [&] { return rows().size() == 3; });
    check(!flag(dialog, "invalidPrefillTarget"), "dialog: every prefilled model was found by its id");

    const auto startButton = [&]() -> QQuickItem* {
        std::vector<QQuickItem*> found;
        // the buttons live in the footer of the Dialog (outside its contentItem)
        for (const char* part : {"contentItem", "footer"}) {
            if (auto* item = qobject_cast<QQuickItem*>(dialog->property(part).value<QObject*>())) collectStart(item, found);
        }
        check(found.size() == 1, "dialog: exactly one Start button was found (" + std::to_string(found.size()) + ")");
        return found.front();
    };
    // the notice never decides Start: the button is enabled by the dialog's own predicates, the same before and after every notice change
    const bool startEnabledBefore = startButton()->isEnabled();
    check(startEnabledBefore, "dialog: Start is enabled by the dialog's own predicates (project, title, task, roster)");
    const auto contextOf = [&](int position) {
        QObject* text = mustChild(rows()[position], "rosterPrimaryContext");
        return flag(text, "visible") ? textOf(text) : QString();
    };
    const auto expectContext = [&](int position, const QString& expected, const char* what) {
        const QString actual = contextOf(position);
        if (actual != expected) {
            std::fprintf(stderr, "[model-context-declaration-qml] %s: row %d shows '%s', expected '%s'\n", what, position, actual.toUtf8().constData(), expected.toUtf8().constData());
        }
        check(actual == expected, what);
    };
    const auto checkVisible = [&](int position, const char* what) {
        QObject* text = mustChild(rows()[position], "rosterPrimaryContext");
        if (!flag(text, "visible")) return;
        auto* item = qobject_cast<QQuickItem*>(text);
        revealInFlickables(item);
        const QRectF windowRect(0, 0, dialogWindow.width(), dialogWindow.height());
        check(inside(text, windowRect), std::string(what) + " is inside the window after the scroll");
        check(insideEveryClip(item), std::string(what) + " is inside every clipping viewport after the scroll");
        check(!text->property("truncated").toBool() && text->property("contentHeight").toDouble() <= text->property("height").toDouble() + 0.5,
            std::string(what) + " fits its box");
        check(text->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), std::string(what) + " is plain text");
    };

    expectContext(0, ctx::textDeclared(32768, 4096), "dialog: the lead shows its settings");
    expectContext(1, ctx::textWindowNotDeclared(), "dialog: the second member (same label) shows ITS own notice");
    expectContext(2, QString(), "dialog: a cloud member shows nothing");
    checkVisible(0, "dialog lead");
    checkVisible(1, "dialog worker-a");
    check(startButton()->isEnabled() == startEnabledBefore, "dialog: the notices did not change Start");

    // a re-read with changed settings updates the same rows by their ids, without a new dialog or new rows
    const std::vector<QQuickItem*> rowsBefore = rows();
    catalog.setSettings(catalog.zeroWindow, 4096, 8192);
    ready.refreshAgentChoices();
    until("the new settings are read", [&] {
        return !ready.agentChoicesLoading()
            && ready.agentChoices()[indexOf(ready.agentChoices(), catalog.zeroWindow)].toMap().value("modelContextDeclarationState") == "output_exceeds_window";
    });
    check(root->setProperty("choices", ready.agentChoices()), "dialog: the parent gives the new choices");
    settle(30);
    check(rows() == rowsBefore, "dialog: the same rows (no rebuild)");
    check(contextOf(0) == ctx::textDeclared(32768, 4096) && contextOf(1) == ctx::textOutputExceedsWindow(4096, 8192) && contextOf(2).isEmpty(),
        "dialog: only the changed model's notice changed");
    checkVisible(1, "dialog worker-a changed");
    check(startButton()->isEnabled() == startEnabledBefore, "dialog: Start unchanged after the change");

    // an unreadable catalog: the local notices say unavailable, the cloud member stays silent, Start is still decided by its own predicates
    catalog.models.listFailure = ai::common::Error {"db.down", "detail"};
    ready.refreshAgentChoices();
    until("the stale choices", [&] { return !ready.agentChoicesLoading() && ready.agentChoices()[indexOf(ready.agentChoices(), catalog.ordinary)].toMap().value("modelContextDeclarationState") == "unavailable"; });
    check(root->setProperty("choices", ready.agentChoices()), "dialog: the stale choices are given");
    settle(30);
    check(contextOf(0) == ctx::textUnavailable() && contextOf(1) == ctx::textUnavailable() && contextOf(2).isEmpty(), "dialog: unavailable for local members only");
    check(startButton()->isEnabled() == startEnabledBefore, "dialog: Start unchanged while the settings are unavailable");
    catalog.models.listFailure.reset();
    ready.refreshAgentChoices();
    until("the choices are restored", [&] { return !ready.agentChoicesLoading() && ready.agentChoices()[indexOf(ready.agentChoices(), catalog.ordinary)].toMap().value("modelContextDeclarationState") == "declared"; });
    check(root->setProperty("choices", ready.agentChoices()), "dialog: the restored choices are given");
    settle(30);
    check(contextOf(0) == ctx::textDeclared(32768, 4096) && contextOf(1) == ctx::textOutputExceedsWindow(4096, 8192), "dialog: restored");

    // nothing was started, written or granted
    check(root->property("startSignals").toInt() == 0, "dialog: no start signal was emitted");
    check(ready.model()->rowCount() == 0, "dialog: no Run exists");
    check(catalog.models.grants == 1 && catalog.models.revokes == 0, "dialog: no permission write");
    check(startButton()->isEnabled() == startEnabledBefore, "dialog: Start is still decided by its own predicates only");
    check(QMetaObject::invokeMethod(dialog, "close"), "dialog: close");
    until("the dialog is closed", [&] { return !flag(dialog, "opened"); });
}

} // namespace

void runModelContextDeclarationQmlTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors)
{
    auto& sink = ai::ui::test_support::FaultSink::shared();
    const std::size_t faultsBefore = sink.count();
    TempDatabase database;
    {
        stage("bridge");
        BackendBridge bridge(database.pathQt("bridge.sqlite"));
        check(bridge.storageAvailable(), "the bridge has its own storage");
        ai::backend::BackendRuntime runtime({database.path("runtime.sqlite")});
        check(runtime.storageAvailable(), "a private runtime on its own database");
        Catalog catalog;
        // the choices are produced by the REAL RunController (no Run is started; its list stays empty)
        RunController ready(runtime.orchestrationService(), runtime.artifactService(), catalog.service, runtime.manifestVerificationManualHandoffReadModelService(), true);
        until("the choices load", [&] { return !ready.agentChoicesLoading(); });
        check(ready.agentChoices().size() == 6 && ready.model()->rowCount() == 0, "six choices, no Run");
        rowScenarios(engine, hostWindow, colors, catalog, ready);
        dialogScenarios(engine, hostWindow, colors, bridge, catalog, ready, database);
    }
    // the bridge and the runtime are destroyed: the cleanup result is stated now, and a fault is a failure
    const bool clean = database.directory.finish();
    for (std::size_t index = faultsBefore; index < sink.count(); ++index) {
        std::fprintf(stderr, "[model-context-declaration-qml] fixture fault: %s\n", sink.messages()[index].c_str());
    }
    check(clean && sink.count() == faultsBefore, "the owned temporary directory was cleaned");
    std::fprintf(stderr, "[model-context-declaration-qml] row and New Run dialog scenarios passed\n");
}
