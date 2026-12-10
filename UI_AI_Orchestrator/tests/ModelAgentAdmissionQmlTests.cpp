#include "ModelAgentAdmissionQmlTests.hpp"

#include "../test_support/OwnedTempDirectory.hpp"
#include "../test_support/QtTestSupport.hpp"

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/backend/BackendRuntime.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/ModelAgentAdmissionProjection.hpp>
#include <ai/ui/ProviderCatalogController.hpp>
#include <ai/ui/RunController.hpp>

#include <QAbstractItemModel>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QMetaObject>
#include <QMouseEvent>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScreen>
#include <QTextOption>
#include <QWindow>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
namespace app = ai::application;
namespace adm = ai::ui::model_agent_admission;
namespace fs = std::filesystem;

// The readiness of the REAL production bridge is the compile predicate of the build (C2: the desktop composition opts in), never the getter under test.
#if defined(AIO_TEST_REAL_AGENT_SESSIONS)
constexpr bool kRealSessions = true;
#else
constexpr bool kRealSessions = false;
#endif

// ---- checks: they stay active under NDEBUG and say what failed ----------------------------------------------------------------------
void check(bool condition, const std::string& what)
{
    if (condition) return;
    std::fprintf(stderr, "[model-agent-admission-qml] FAILED: %s\n", what.c_str());
    std::fflush(stderr);
    std::abort();
}

void stage(const char* name)
{
    std::fprintf(stderr, "[model-agent-admission-qml] stage: %s\n", name);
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

bool inside(QObject* inner, const QRectF& outer)
{
    const QRectF rect = sceneRectOf(inner);
    return rect.left() >= outer.left() - 0.5 && rect.right() <= outer.right() + 0.5 && rect.top() >= outer.top() - 0.5
        && rect.bottom() <= outer.bottom() + 0.5;
}

void checkTextFits(QObject* text, const std::string& what)
{
    const double width = text->property("width").toDouble();
    const double height = text->property("height").toDouble();
    const bool fits = !text->property("truncated").toBool() && text->property("contentWidth").toDouble() <= width + 0.5
        && text->property("contentHeight").toDouble() <= height + 0.5;
    if (!fits) {
        std::fprintf(stderr, "[layout] %s does not fit: width=%.1f contentWidth=%.1f height=%.1f contentHeight=%.1f text='%s'\n", what.c_str(), width,
            text->property("contentWidth").toDouble(), height, text->property("contentHeight").toDouble(),
            text->property("text").toString().toUtf8().constData());
    }
    check(fits, what + " fits");
}

// C2-D1 diagnostics ONLY: what the existing reveal did at each Flickable. The collector is read by the failure dump; it never feeds a decision.
struct RevealStep {
    QQuickItem* flickable {nullptr};
    double contentYBefore {0};
    double centreInContentY {0};
    double viewport {0};
    double total {0};
    double maxContentY {0};
    double requestedContentY {0};
    bool setterAccepted {false};
    double contentYAfterSetter {0};
    double contentYAfterSettle {0};
};
struct RevealTrace {
    std::vector<RevealStep> steps;
};
RevealTrace* g_revealTrace = nullptr;

// Brings the centre of `target` into the visible part of every Flickable above it (innermost first), as an ordinary scroll does.
void revealInFlickables(QQuickItem* target)
{
    for (QQuickItem* parent = target->parentItem(); parent != nullptr; parent = parent->parentItem()) {
        if (parent->metaObject()->indexOfProperty("contentY") < 0 || parent->metaObject()->indexOfProperty("contentHeight") < 0) continue;
        auto* content = parent->property("contentItem").value<QQuickItem*>();
        if (content == nullptr) continue;
        const QPointF inContent = target->mapToItem(content, QPointF(target->width() / 2, target->height() / 2));
        const double viewport = parent->height();
        const double total = parent->property("contentHeight").toDouble();
        const double requested = std::clamp(inContent.y() - viewport / 2, 0.0, std::max(0.0, total - viewport));
        RevealStep* step = nullptr;
        if (g_revealTrace != nullptr) {
            RevealStep entry;
            entry.flickable = parent;
            entry.contentYBefore = parent->property("contentY").toDouble();
            entry.centreInContentY = inContent.y();
            entry.viewport = viewport;
            entry.total = total;
            entry.maxContentY = std::max(0.0, total - viewport);
            entry.requestedContentY = requested;
            g_revealTrace->steps.push_back(entry);
            step = &g_revealTrace->steps.back();
        }
        const bool accepted = parent->setProperty("contentY", requested);
        if (step != nullptr) {
            step->setterAccepted = accepted;
            step->contentYAfterSetter = parent->property("contentY").toDouble();
        }
    }
    settle(10);
    if (g_revealTrace != nullptr) {
        for (RevealStep& step : g_revealTrace->steps) step.contentYAfterSettle = step.flickable->property("contentY").toDouble();
    }
}

void collectNamed(QQuickItem* root, const QString& name, std::vector<QQuickItem*>& out)
{
    if (root->objectName() == name) out.push_back(root);
    for (QQuickItem* child : root->childItems()) collectNamed(child, name, out);
}

QObject* childNamed(QObject* root, const char* name) { return root->findChild<QObject*>(QString::fromLatin1(name)); }
QObject* mustChild(QObject* root, const char* name)
{
    QObject* found = childNamed(root, name);
    check(found != nullptr, std::string("the object is missing: ") + name);
    return found;
}
bool flag(QObject* object, const char* name) { return object->property(name).toBool(); }
QString textOf(QObject* object) { return object->property("text").toString(); }

// ---- the private catalog: the REAL A1 service over in-memory repositories and a counting double -------------------------------------------
class CountingModels final : public app::IModelRepository {
public:
    explicit CountingModels(const app::IProviderRepository& providers)
        : inner(providers)
    {
    }
    app::InMemoryModelRepository inner;
    int grants {0};
    int revokes {0};
    int updates {0};
    std::optional<ai::common::Error> listFailure;

    ai::common::Result<app::Model> insert(app::Model value) override { return inner.insert(std::move(value)); }
    ai::common::Result<app::Model> update(app::Model value) override
    {
        ++updates;
        return inner.update(std::move(value));
    }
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
    std::unique_ptr<ProviderCatalogController> controller;
    std::string providerId;
    std::string alpha;
    std::string beta;

    Catalog(bool available, const char* alphaName, const char* betaName = "Beta")
    {
        providerId = must(service.createProvider({"Local", "local", "http://127.0.0.1:18080/v1", true, std::nullopt}), "provider");
        alpha = addModel("qwen3:8b", alphaName);
        beta = addModel("mistral", betaName);
        controller = std::make_unique<ProviderCatalogController>(service, available);
    }
    std::string addModel(const char* apiModelId, const char* displayName)
    {
        app::CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = apiModelId;
        request.displayName = displayName;
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        return must(service.createModel(request), "model");
    }
};

// The directory is OWNED: created exclusively, deleted only as its own leaf, and an observable cleanup result (OwnedTempDirectory.hpp). The run
// function states that result AFTER the bridge and the runtime that use it are destroyed.
struct TempDatabase {
    ai::ui::test_support::OwnedTempDirectory directory {"aio-admission-qml-"};
    [[nodiscard]] fs::path path(const char* name) const { return directory.file(std::string("state/") + name); }
    [[nodiscard]] QString pathQt(const char* name) const { return QString::fromStdWString(path(name).wstring()); }
};

// ---- C6/C8: the real ProvidersPage ---------------------------------------------------------------------------------------------------
const char* kPageHarness = R"QML(
import QtQuick
import UI_AI_Orchestrator

Item {
    id: root
    property var hostRef
    property var colorsRef
    property var catalogRef
    property var bridgeRef
    width: 900
    height: 760

    // TEST-ONLY FACADE of the bridge's property names: the catalog is the private (ready or not ready) controller, the rest are the real
    // objects of a real bridge on its own database. It is not the BackendBridge and it never starts anything.
    QtObject {
        id: facade
        property var providerCatalog: root.catalogRef
        property var providerConnection: root.bridgeRef.providerConnection
        property var providerModels: root.bridgeRef.providerModels
        property var providerAddress: root.bridgeRef.providerAddress
        property var credentials: root.bridgeRef.credentials
        property var executionProfiles: root.bridgeRef.executionProfiles
    }

    ProvidersPage {
        objectName: "providersPage"
        anchors.fill: parent
        hostWindow: root.hostRef
        colors: root.colorsRef
        backend: facade
    }
}
)QML";

class PageHost {
public:
    PageHost(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, QObject* catalog, QObject* bridge, int width, int height)
    {
        QQmlComponent component(&engine);
        component.setData(kPageHarness, QUrl(QStringLiteral("qrc:/model-agent-admission/PageHarness.qml")));
        if (component.isError()) {
            for (const auto& error : component.errors()) std::fprintf(stderr, "[model-agent-admission-qml] %s\n", error.toString().toUtf8().constData());
        }
        check(component.isReady(), "the page harness compiles");
        QVariantMap initial;
        initial.insert(QStringLiteral("hostRef"), QVariant::fromValue(hostWindow));
        initial.insert(QStringLiteral("colorsRef"), colors);
        initial.insert(QStringLiteral("catalogRef"), QVariant::fromValue(catalog));
        initial.insert(QStringLiteral("bridgeRef"), QVariant::fromValue(bridge));
        owner_.reset(component.createWithInitialProperties(initial));
        root_ = qobject_cast<QQuickItem*>(owner_.get());
        check(root_ != nullptr, "the page harness is an item");
        window_.resize(width, height);
        root_->setWidth(width);
        root_->setHeight(height);
        root_->setParentItem(window_.contentItem());
        window_.show();
        until("the window is exposed", [&] { return window_.isExposed(); });
        until("the page exists", [&] { return root_->findChild<QObject*>(QStringLiteral("providersPage")) != nullptr; });
    }
    ~PageHost()
    {
        owner_.reset();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    PageHost(const PageHost&) = delete;
    PageHost& operator=(const PageHost&) = delete;

    QObject* page() { return mustChild(root_, "providersPage"); }
    QObject* dialog() { return mustChild(root_, "modelFormDialog"); }
    QObject* panel() { return mustChild(dialog(), "modelFormAdmissionPanel"); }
    QObject* item(const char* name) { return mustChild(panel(), name); }
    QQuickWindow& window() { return window_; }
    QQuickItem* rootItem() { return root_; }

    QVariantList snapshot() { return page()->property("modelsSnapshot").toList(); }
    QVariantMap snapshotOf(const std::string& modelId)
    {
        for (const QVariant& entry : snapshot()) {
            if (entry.toMap().value("modelId").toString().toStdString() == modelId) return entry.toMap();
        }
        return {};
    }

    void openEdit(const std::string& modelId)
    {
        until("the model is in the page snapshot", [&] { return !snapshotOf(modelId).isEmpty(); });
        check(QMetaObject::invokeMethod(dialog(), "openForEdit", Q_ARG(QVariant, QVariant(snapshotOf(modelId)))), "openForEdit");
        until("the form is open", [&] { return flag(dialog(), "opened"); });
        settle(20);
    }
    void closeForm()
    {
        if (flag(dialog(), "opened")) check(QMetaObject::invokeMethod(dialog(), "close"), "close");
        until("the form is closed", [&] { return !flag(dialog(), "opened"); });
    }

    // Brings the centre of `target` into the visible part of every Flickable above it, then taps it with a real mouse press/release.
    void reveal(QQuickItem* target)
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
    void tap(QObject* object)
    {
        auto* target = qobject_cast<QQuickItem*>(object);
        check(target != nullptr, "the tap target is an item");
        settle(10);
        reveal(target);
        const QPointF point = target->mapToScene(QPointF(target->width() / 2, target->height() / 2));
        check(QRectF(0, 0, window_.width(), window_.height()).contains(point), "the tap target is inside the window: " + object->objectName().toStdString());
        QMouseEvent press(QEvent::MouseButtonPress, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &release);
        settle(20);
    }
    // The N-th text input of the form: 0 model identifier, 1 name, 2 context, 3 max output, 4 input price, 5 output price.
    QObject* field(int ordinal)
    {
        int seen = 0;
        for (QQuickItem* candidate : dialog()->findChildren<QQuickItem*>()) {
            if (QString::fromLatin1(candidate->metaObject()->className()).startsWith(QStringLiteral("QQuickTextInput"))) {
                if (seen++ == ordinal) return candidate;
            }
        }
        check(false, "the text input is missing");
        return nullptr;
    }

private:
    QQuickWindow window_;
    std::unique_ptr<QObject> owner_;
    QQuickItem* root_ {nullptr};
};

void checkNoPermissionWrites(const Catalog& catalog, int grants, int revokes, const std::string& what)
{
    check(catalog.models.grants == grants && catalog.models.revokes == revokes,
        what + ": grants=" + std::to_string(catalog.models.grants) + " revokes=" + std::to_string(catalog.models.revokes) + ", expected "
            + std::to_string(grants) + "/" + std::to_string(revokes));
}

void readyComposition(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge)
{
    Catalog catalog(true, "Alpha");
    PageHost host(engine, hostWindow, colors, catalog.controller.get(), &bridge, 900, 760);
    until("both models are in the page snapshot", [&] { return host.snapshot().size() == 2; });
    check(flag(host.page(), "agentAdmissionAvailable"), "C6: the page sees the ready composition");

    stage("C6 open/cancel");
    // opening, Cancel and prefill write no permission
    host.openEdit(catalog.alpha);
    check(flag(host.panel(), "visible"), "C6: the edit form shows the panel");
    check(flag(mustChild(host.dialog(), "modelContextHelpText"), "visible") && flag(mustChild(host.dialog(), "modelMaxOutputHelpText"), "visible")
              && !flag(mustChild(host.dialog(), "modelAddAdmissionNextStep"), "visible"),
        "C6: Edit shows the two parameter explanations and no Add next step");
    check(textOf(host.item("agentAdmissionStateText")) == adm::textNotAdmitted(), "C6: the saved state is shown");
    QObject* allow = host.item("agentAdmissionCheck");
    check(flag(allow, "visible") && flag(allow, "enabled") && !flag(allow, "checked"), "C6: not allowed, and it can be allowed");
    check(textOf(allow) == "Allow agent tools for this model", "C6: the control text");
    check(textOf(host.item("agentAdmissionExplanation")).startsWith("The app validates tool arguments before execution."), "C6: the explanation");
    checkNoPermissionWrites(catalog, 0, 0, "C6: opening");
    host.tap(mustChild(host.dialog(), "modelCancelButton"));
    until("Cancel closes the form", [&] { return !flag(host.dialog(), "opened"); });
    checkNoPermissionWrites(catalog, 0, 0, "C6: Cancel");

    stage("C6 price/save");
    // a price edit and Save write the model, never the permission
    host.openEdit(catalog.alpha);
    host.field(4)->setProperty("text", QStringLiteral("1.5"));
    settle(10);
    checkNoPermissionWrites(catalog, 0, 0, "C6: typing a price");
    host.tap(mustChild(host.dialog(), "modelSaveButton"));
    until("Save closes the form", [&] { return !flag(host.dialog(), "opened"); });
    check(catalog.models.updates == 1, "C6: Save wrote the model once");
    checkNoPermissionWrites(catalog, 0, 0, "C6: Save");

    stage("C6 grant");
    // an explicit click is exactly one grant; the state shown is the re-read one
    host.openEdit(catalog.alpha);
    host.tap(host.item("agentAdmissionCheck"));
    checkNoPermissionWrites(catalog, 1, 0, "C6: one grant");
    until("the re-read state is admitted", [&] { return textOf(host.item("agentAdmissionStateText")) == adm::textAdmitted(); });
    check(flag(host.item("agentAdmissionCheck"), "checked"), "C6: checked comes from the re-read state");
    check(host.snapshotOf(catalog.alpha).value("agentAdmission").toMap().value("state") == "admitted", "C6: the page snapshot carries the state");

    stage("C6 revoke/unsaved");
    // with the permission given, an unsaved identifier edit still allows the REVOKE (it clears the saved value) and one click is one revoke
    host.field(0)->setProperty("text", QStringLiteral("qwen3:14b"));
    settle(10);
    check(flag(host.item("agentAdmissionCheck"), "enabled"), "C6: revoke stays available while the identifier is edited");
    host.tap(host.item("agentAdmissionCheck"));
    checkNoPermissionWrites(catalog, 1, 1, "C6: one revoke");
    until("the re-read state is not admitted", [&] { return textOf(host.item("agentAdmissionStateText")) == adm::textNotAdmitted(); });
    check(!flag(host.item("agentAdmissionCheck"), "checked"), "C6: unchecked after the re-read");
    // ... but an unsaved identifier cannot be allowed
    check(!flag(host.item("agentAdmissionCheck"), "enabled"), "C6: granting is disabled while the identifier is unsaved");
    check(flag(host.item("agentAdmissionHintText"), "visible")
              && textOf(host.item("agentAdmissionHintText")) == "Save the model changes, then reopen it to review agent tool permission.",
        "C6: the hint");
    host.tap(host.item("agentAdmissionCheck"));
    checkNoPermissionWrites(catalog, 1, 1, "C6: a disabled control gives no command");
    host.field(0)->setProperty("text", QStringLiteral("qwen3:8b"));
    settle(10);
    check(flag(host.item("agentAdmissionCheck"), "enabled") && !flag(host.item("agentAdmissionHintText"), "visible"), "C6: back to the saved identifier");
    host.tap(mustChild(host.dialog(), "modelCancelButton"));
    until("Cancel closes the form again", [&] { return !flag(host.dialog(), "opened"); });
    checkNoPermissionWrites(catalog, 1, 1, "C6: Cancel after edits");

    stage("C6 live catalog");
    // the OPEN form follows the live catalog: a change made underneath, an unreadable catalog, recovery
    host.openEdit(catalog.alpha);
    check(!flag(host.item("agentAdmissionCheck"), "checked"), "C6: not allowed before the change underneath");
    must(catalog.service.setModelAgentToolAdmission(catalog.alpha, true), "grant underneath");
    catalog.controller->refresh();
    until("the open form sees the change", [&] { return flag(host.item("agentAdmissionCheck"), "checked"); });
    check(textOf(host.item("agentAdmissionStateText")) == adm::textAdmitted(), "C6: the open form shows the new state");
    catalog.models.listFailure = ai::common::Error {"db.down", "detail"};
    catalog.controller->refresh();
    until("an unreadable catalog is unavailable", [&] { return textOf(host.item("agentAdmissionStateText")) == adm::textUnavailable(); });
    check(!flag(host.item("agentAdmissionCheck"), "visible") && !flag(host.item("agentAdmissionClearButton"), "visible"),
        "C6: nothing can be allowed or cleared while the state is unknown");
    catalog.models.listFailure.reset();
    catalog.controller->refresh();
    until("the recovered catalog shows it again", [&] { return flag(host.item("agentAdmissionCheck"), "checked"); });

    stage("C6 other model");
    // another model: its own map, never the previous one
    host.closeForm();
    host.openEdit(catalog.beta);
    check(textOf(host.item("agentAdmissionStateText")) == adm::textNotAdmitted() && !flag(host.item("agentAdmissionCheck"), "checked"),
        "C6: another model shows its own state");
    // a model that disappears underneath: unavailable, nothing to allow
    must(catalog.service.deleteModel(catalog.beta), "delete the second model underneath");
    catalog.controller->refresh();
    until("the vanished model is unavailable", [&] { return textOf(host.item("agentAdmissionStateText")) == adm::textUnavailable(); });
    check(!flag(host.item("agentAdmissionCheck"), "visible"), "C6: no control for a vanished model");
    const int grantsBefore = catalog.models.grants;
    host.closeForm();

    stage("C6 create");
    // create: no permission panel, a created model starts without one, and nothing writes it
    check(QMetaObject::invokeMethod(host.dialog(), "openForProvider", Q_ARG(QVariant, QVariant(QString::fromStdString(catalog.providerId)))), "openForProvider");
    until("the create form is open", [&] { return flag(host.dialog(), "opened"); });
    check(!flag(host.panel(), "visible"), "C6: the create form has no permission panel");
    check(flag(mustChild(host.dialog(), "modelContextHelpText"), "visible") && flag(mustChild(host.dialog(), "modelMaxOutputHelpText"), "visible")
              && flag(mustChild(host.dialog(), "modelAddAdmissionNextStep"), "visible"),
        "C6: Add shows the two parameter explanations and the next step to a permission");
    check(catalog.models.grants == grantsBefore, "C6: showing the next step wrote no permission");
    host.closeForm();
    check(QMetaObject::invokeMethod(host.page(), "addCustomModel", Q_ARG(QVariant, QVariant(QString::fromStdString(catalog.providerId))),
              Q_ARG(QVariant, QVariant(QStringLiteral("created-model"))), Q_ARG(QVariant, QVariant(QStringLiteral("Created"))),
              Q_ARG(QVariant, QVariant(QStringLiteral("32K"))), Q_ARG(QVariant, QVariant(QStringLiteral("0"))), Q_ARG(QVariant, QVariant(QStringLiteral("0")))),
        "addCustomModel");
    until("the created model is in the snapshot", [&] {
        for (const QVariant& entry : host.snapshot()) if (entry.toMap().value("name") == "Created") return true;
        return false;
    });
    for (const QVariant& entry : host.snapshot()) {
        if (entry.toMap().value("name") == "Created") {
            check(entry.toMap().value("agentAdmission").toMap().value("state") == "not_admitted", "C6: a created model has no permission");
        }
    }
    check(catalog.models.grants == grantsBefore, "C6: creating wrote no permission");
}

void unreadyComposition(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge)
{
    stage("C6 unready");
    Catalog catalog(false, "Alpha");
    PageHost host(engine, hostWindow, colors, catalog.controller.get(), &bridge, 900, 760);
    until("both models are in the page snapshot", [&] { return host.snapshot().size() == 2; });
    check(!flag(host.page(), "agentAdmissionAvailable"), "C6: the page sees the composition that is not ready");
    host.openEdit(catalog.alpha);
    check(textOf(host.item("agentAdmissionStateText")) == adm::textFeatureDisabled(), "C6: the feature text is shown");
    check(!flag(host.item("agentAdmissionCheck"), "visible") && !flag(host.item("agentAdmissionClearButton"), "visible")
              && !flag(host.item("agentAdmissionExplanation"), "visible"),
        "C6: no action and no explanation without readiness");
    // not even the page's own method nor the controller's reaches the service
    QVariant returned;
    check(QMetaObject::invokeMethod(host.page(), "setModelAgentAdmission", Q_RETURN_ARG(QVariant, returned),
              Q_ARG(QVariant, QVariant(QString::fromStdString(catalog.alpha))), Q_ARG(QVariant, QVariant(true))),
        "setModelAgentAdmission");
    check(!returned.toBool(), "C6: the page method refuses");
    check(!catalog.controller->setModelAgentToolAdmission(QString::fromStdString(catalog.alpha), true), "C6: the controller refuses");
    check(!catalog.controller->setModelAgentToolAdmission(QString::fromStdString(catalog.alpha), false), "C6: the controller refuses the revoke");
    checkNoPermissionWrites(catalog, 0, 0, "C6: nothing reached the service");
    host.closeForm();
}

// C2: the REAL production composition (the bridge's own catalog controller over its own database, no private facade catalog): the page sees the
// readiness of the build; in a real build the form shows the permission, and an explicit click grants and another revokes it - nothing starts.
void productionComposition(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, TempDatabase& database)
{
    stage("C2 production composition");
    auto bridge = std::make_unique<BackendBridge>(database.pathQt("production.sqlite"));
    check(bridge->storageAvailable(), "C2: the production bridge has its own storage");
    ProviderCatalogController& catalog = bridge->providerCatalogController();
    check(bridge->agentAdmissionAvailable() == kRealSessions && catalog.agentAdmissionAvailable() == kRealSessions, "C2: the production bridge and its catalog controller follow the build");
    const QString providerId = catalog.createProvider(QStringLiteral("Local"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:18080/v1"));
    const QString modelId = catalog.createModel(providerId, QStringLiteral("qwen3:8b"), QStringLiteral("Alpha"), 32768, 4096, 0, 0);
    check(!providerId.isEmpty() && !modelId.isEmpty(), "C2: a local model on the production bridge");
    int changed = 0;
    QObject listener;
    QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, &listener, [&] { ++changed; });
    {
        PageHost host(engine, hostWindow, colors, &catalog, bridge.get(), 900, 760);
        until("the model is in the page snapshot", [&] { return host.snapshot().size() == 1; });
        check(flag(host.page(), "agentAdmissionAvailable") == kRealSessions, "C2: the page sees the readiness of the production composition");
        const std::string id = modelId.toStdString();
        host.openEdit(id);
        check(host.snapshotOf(id).value("agentAdmission").toMap().value("state").toString() == "not_admitted", "C2: before any click the model is not admitted");
        if (kRealSessions) {
            QObject* allow = host.item("agentAdmissionCheck");
            check(flag(allow, "visible") && flag(allow, "enabled") && !flag(allow, "checked"), "C2: the permission control is there, unchecked");
            check(changed == 0, "C2: opening the form wrote nothing");
            host.tap(allow);
            until("the re-read state is admitted", [&] { return textOf(host.item("agentAdmissionStateText")) == adm::textAdmitted(); });
            check(changed == 1 && flag(host.item("agentAdmissionCheck"), "checked"), "C2: ONE explicit click is one grant, shown from the re-read state");
            check(host.snapshotOf(id).value("agentAdmission").toMap().value("state").toString() == "admitted", "C2: the page snapshot carries it");
            host.tap(host.item("agentAdmissionCheck"));
            until("the re-read state is not admitted", [&] { return textOf(host.item("agentAdmissionStateText")) == adm::textNotAdmitted(); });
            check(changed == 2 && !flag(host.item("agentAdmissionCheck"), "checked"), "C2: the next explicit click is one revoke");
        } else {
            check(textOf(host.item("agentAdmissionStateText")) == adm::textFeatureDisabled() && !flag(host.item("agentAdmissionCheck"), "visible"),
                "C2: a build without the real adapters shows the feature text and no action");
        }
        host.closeForm();
        check(catalog.models()->rowCount() == 1, "C2: one model, nothing else was created");
    }
    // no Run exists and none was started
    check(bridge->runController().model()->rowCount() == 0, "C2: no Run was started");
}

// L9-2: the explanations of the model form (Context / Max output in Add and Edit, the Add-only next step) are plain wrapped text that fits its box,
// lies inside the window after an ordinary scroll, and does not overlap the fields above or each other. Only the CONDITIONS and the geometry are
// checked here; the wording is read by the reviewer, not mirrored by the test.
void checkModelFormHelp(PageHost& host, const QRectF& windowRect, bool addMode, const std::string& what)
{
    QObject* scroller = mustChild(host.dialog(), "modelFormScroller");
    auto* content = scroller->property("contentItem").value<QQuickItem*>();
    check(content != nullptr, what + ": the form has a content item");
    std::vector<const char*> names {"modelContextHelpText", "modelMaxOutputHelpText"};
    check(flag(mustChild(host.dialog(), "modelAddAdmissionNextStep"), "visible") == addMode, what + ": the Add next step is shown in Add only");
    if (addMode) names.push_back("modelAddAdmissionNextStep");
    auto* field = qobject_cast<QQuickItem*>(mustChild(host.dialog(), "modelMaxOutputField"));
    double previousBottom = field->mapToItem(content, QPointF(0, field->height())).y();
    for (const char* name : names) {
        auto* text = qobject_cast<QQuickItem*>(mustChild(host.dialog(), name));
        check(text != nullptr && flag(text, "visible"), what + ": visible: " + name);
        check(text->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), what + ": plain text: " + name);
        check(text->property("wrapMode").toInt() == static_cast<int>(QTextOption::WordWrap), what + ": word wrap: " + name);
        check(text->width() > 0 && text->height() > 0 && !text->property("text").toString().isEmpty(), what + ": a real size and a text: " + name);
        host.reveal(text);
        check(inside(text, windowRect), what + ": inside the window after an ordinary scroll: " + name);
        checkTextFits(text, what + ": " + name);
        const double top = text->mapToItem(content, QPointF(0, 0)).y();
        check(top >= previousBottom - 0.5, what + ": does not overlap what is above it: " + name);
        previousBottom = text->mapToItem(content, QPointF(0, text->height())).y();
    }
    if (!addMode) {
        auto* panel = qobject_cast<QQuickItem*>(host.panel());
        check(panel->mapToItem(content, QPointF(0, 0)).y() >= previousBottom - 0.5, what + ": the permission panel is below the explanations");
    }
    check(inside(mustChild(host.dialog(), "modelSaveButton"), windowRect) && inside(mustChild(host.dialog(), "modelCancelButton"), windowRect),
        what + ": Save and Cancel stay inside the window");
}

void geometry(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge, int width, int height)
{
    const char* longName = "A very long <b>bold</b> &amp; <i>model</i> name that keeps going & going & going so that it can never fit one line";
    stage("C8 geometry");
    Catalog catalog(true, longName);
    PageHost host(engine, hostWindow, colors, catalog.controller.get(), &bridge, width, height);
    until("both models are in the page snapshot", [&] { return host.snapshot().size() == 2; });
    host.openEdit(catalog.alpha);
    const QRectF windowRect(0, 0, width, height);
    // Save and Cancel are the footer: reachable without any scroll
    check(inside(mustChild(host.dialog(), "modelSaveButton"), windowRect) && inside(mustChild(host.dialog(), "modelCancelButton"), windowRect),
        "C8: Save and Cancel are inside the window");
    const QRectF dialogRect = sceneRectOf(host.dialog()->findChild<QObject*>(QStringLiteral("modelFormScroller")));
    check(dialogRect.height() > 0 && dialogRect.bottom() <= height + 0.5, "C8: the form body fits the window");
    // every text of the panel is plain text and fits its own box
    for (const char* name : {"agentAdmissionStateText", "agentAdmissionExplanation", "agentAdmissionHintText"}) {
        QObject* text = host.item(name);
        check(text->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), std::string("C8: plain text: ") + name);
    }
    host.reveal(qobject_cast<QQuickItem*>(host.item("agentAdmissionExplanation")));
    checkTextFits(host.item("agentAdmissionStateText"), "C8 state text");
    checkTextFits(host.item("agentAdmissionExplanation"), "C8 explanation");
    checkModelFormHelp(host, windowRect, false, "C8 edit");
    // the permission control can be reached by an ordinary scroll and used; Save / Cancel stay reachable afterwards
    host.tap(host.item("agentAdmissionCheck"));
    until("the grant is shown", [&] { return flag(host.item("agentAdmissionCheck"), "checked"); });
    check(inside(mustChild(host.dialog(), "modelSaveButton"), windowRect) && inside(mustChild(host.dialog(), "modelCancelButton"), windowRect),
        "C8: Save and Cancel are still inside the window after the scroll");
    host.tap(mustChild(host.dialog(), "modelCancelButton"));
    until("Cancel closes the form", [&] { return !flag(host.dialog(), "opened"); });

    // the create form of the same window size: the same explanations plus the Add-only next step, and no permission panel
    check(QMetaObject::invokeMethod(host.dialog(), "openForProvider", Q_ARG(QVariant, QVariant(QString::fromStdString(catalog.providerId)))), "C8: openForProvider");
    until("the create form is open", [&] { return flag(host.dialog(), "opened"); });
    settle(20);
    check(!flag(host.panel(), "visible"), "C8: the create form has no permission panel");
    checkModelFormHelp(host, windowRect, true, "C8 add");
    host.tap(mustChild(host.dialog(), "modelCancelButton"));
    until("Cancel closes the create form", [&] { return !flag(host.dialog(), "opened"); });
}

// The REAL NewRunDialog in a private harness (R2): the real hostWindow / colors, the real bridge as the backend, the choices of the real RunController. Its
// start signals are counted; nothing here presses Start Run.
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
    // C2-F1: the fixture follows the REAL logical client of its window (the window may be smaller than requested on a scaled screen)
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

// ---- C7: the real RosterMemberRow over the choices of the real RunController -------------------------------------------------------------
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

// ---- C2-D1: layout diagnostics (design 142.3). Everything below only PRINTS; the comparator `inside` and every assert stay as they were. -------------
constexpr const char* kDiag = "[c2-layout-diag]";
QElapsedTimer g_c7Clock;

void diagStamp(const char* what)
{
    std::fprintf(stderr, "%s t+%lldms %s\n", kDiag, static_cast<long long>(g_c7Clock.isValid() ? g_c7Clock.elapsed() : -1), what);
    std::fflush(stderr);
}

std::string rectText(const QRectF& rect)
{
    char buffer[200];
    std::snprintf(buffer, sizeof buffer, "x=%.2f y=%.2f w=%.2f h=%.2f (l=%.2f t=%.2f r=%.2f b=%.2f)", rect.x(), rect.y(), rect.width(), rect.height(), rect.left(),
        rect.top(), rect.right(), rect.bottom());
    return buffer;
}

std::string pointerText(const void* pointer)
{
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%p", pointer);
    return buffer;
}

void dumpWindow(const char* label, QWindow* window)
{
    if (window == nullptr) {
        std::fprintf(stderr, "%s %s: null\n", kDiag, label);
        return;
    }
    const QRect geometry = window->geometry();
    const QRect frame = window->frameGeometry();
    QScreen* screen = window->screen();
    std::fprintf(stderr,
        "%s %s: ptr=%s class=%s objectName='%s' size=%dx%d pos=(%d,%d) geometry=(%d,%d %dx%d) frame=(%d,%d %dx%d) exposed=%d visible=%d visibility=%d dpr=%.3f screen='%s'\n",
        kDiag, label, pointerText(window).c_str(), window->metaObject()->className(), window->objectName().toUtf8().constData(), window->width(), window->height(), window->x(),
        window->y(), geometry.x(), geometry.y(), geometry.width(), geometry.height(), frame.x(), frame.y(), frame.width(), frame.height(), window->isExposed() ? 1 : 0,
        window->isVisible() ? 1 : 0, static_cast<int>(window->visibility()), window->devicePixelRatio(), screen != nullptr ? screen->name().toUtf8().constData() : "(none)");
}

void dumpScreens()
{
    const QList<QScreen*> screens = QGuiApplication::screens();
    std::fprintf(stderr, "%s screens: %d, primary='%s'\n", kDiag, static_cast<int>(screens.size()),
        QGuiApplication::primaryScreen() != nullptr ? QGuiApplication::primaryScreen()->name().toUtf8().constData() : "(none)");
    for (QScreen* screen : screens) {
        const QRect geometry = screen->geometry();
        const QRect available = screen->availableGeometry();
        std::fprintf(stderr, "%s screen '%s': geometry=(%d,%d %dx%d) available=(%d,%d %dx%d) dpr=%.3f logicalDpi=%.2f physicalDpi=%.2f refresh=%.2fHz\n", kDiag,
            screen->name().toUtf8().constData(), geometry.x(), geometry.y(), geometry.width(), geometry.height(), available.x(), available.y(), available.width(),
            available.height(), screen->devicePixelRatio(), screen->logicalDotsPerInch(), screen->physicalDotsPerInch(), screen->refreshRate());
    }
}

// Once, when the C7 dialog is open: the requested and the actual windows, the scenes the rectangles belong to, the screens and the host scale.
void dumpLayoutDiag(QQuickWindow& dialogWindow, QQuickItem* dialogRoot, QObject* dialog, QObject* hostWindow, const QRectF& windowRect, const QSize& requested)
{
    std::fprintf(stderr, "%s ---- layout diagnostic (C7 dialog is open) ----\n", kDiag);
    std::fprintf(stderr, "%s requested dialogWindow size=%dx%d; windowRect as the test uses it: %s\n", kDiag, requested.width(), requested.height(), rectText(windowRect).c_str());
    dumpWindow("fixture dialogWindow", &dialogWindow);
    std::fprintf(stderr, "%s dialogWindow.contentItem: %s; dialogRoot: %s\n", kDiag, rectText(sceneRectOf(dialogWindow.contentItem())).c_str(), rectText(sceneRectOf(dialogRoot)).c_str());
    auto* content = dialog->property("contentItem").value<QQuickItem*>();
    auto* popupParent = dialog->property("parent").value<QQuickItem*>();
    std::fprintf(stderr, "%s dialog: opened=%d visible=%d x=%.2f y=%.2f w=%.2f h=%.2f popupType=%s window=%s\n", kDiag, flag(dialog, "opened") ? 1 : 0, flag(dialog, "visible") ? 1 : 0,
        dialog->property("x").toDouble(), dialog->property("y").toDouble(), dialog->property("width").toDouble(), dialog->property("height").toDouble(),
        dialog->property("popupType").isValid() ? dialog->property("popupType").toString().toUtf8().constData() : "(n/a)",
        pointerText(dialog->property("window").value<QObject*>()).c_str());
    std::fprintf(stderr, "%s dialog.contentItem: %s window=%s (is the fixture window: %d)\n", kDiag, content != nullptr ? rectText(sceneRectOf(content)).c_str() : "(null)",
        content != nullptr ? pointerText(content->window()).c_str() : "-", content != nullptr && content->window() == &dialogWindow ? 1 : 0);
    std::fprintf(stderr, "%s dialog.parent: %s window=%s\n", kDiag, popupParent != nullptr ? rectText(sceneRectOf(popupParent)).c_str() : "(null)",
        popupParent != nullptr ? pointerText(popupParent->window()).c_str() : "-");
    dumpWindow("outer hostWindow", qobject_cast<QWindow*>(hostWindow));
    const QVariant scale = hostWindow->property("scaleFactor");
    std::fprintf(stderr, "%s hostWindow.scaleFactor=%s\n", kDiag, scale.isValid() ? scale.toString().toUtf8().constData() : "(n/a)");
    dumpScreens();
    std::fprintf(stderr, "%s ---- end of layout diagnostic ----\n", kDiag);
    std::fflush(stderr);
}

// The full snapshot of one FAILED reachability check, printed before the unchanged assert fires.
void dumpReachFailure(const char* label, QObject* panel, QQuickItem* text, const QRectF& before, const QRectF& after, const QRectF& expectedWindowRect,
    QQuickWindow& dialogWindow, const RevealTrace& trace, qint64 revealMs)
{
    const QRectF current(0, 0, dialogWindow.width(), dialogWindow.height());
    std::fprintf(stderr, "%s ==== CHECK FAILED: '%s is inside the window after the scroll' ====\n", kDiag, label);
    std::fprintf(stderr, "%s panel='%s' (index property of its row: see chain) text.visible=%d size=%.2fx%.2f contentWidth=%.2f contentHeight=%.2f truncated=%d text='%s'\n", kDiag,
        panel->objectName().toUtf8().constData(), text->isVisible() ? 1 : 0, text->width(), text->height(), text->property("contentWidth").toDouble(),
        text->property("contentHeight").toDouble(), text->property("truncated").toBool() ? 1 : 0, text->property("text").toString().toUtf8().constData());
    std::fprintf(stderr, "%s local rect: x=0 y=0 w=%.2f h=%.2f\n", kDiag, text->width(), text->height());
    std::fprintf(stderr, "%s scene rect BEFORE the reveal: %s\n", kDiag, rectText(before).c_str());
    std::fprintf(stderr, "%s scene rect AFTER reveal+settle (%lld ms): %s\n", kDiag, static_cast<long long>(revealMs), rectText(after).c_str());
    std::fprintf(stderr, "%s expected windowRect (captured by the test): %s\n", kDiag, rectText(expectedWindowRect).c_str());
    std::fprintf(stderr, "%s fresh current windowRect (0,0,window.width,window.height): %s; equal to the captured one: %d\n", kDiag, rectText(current).c_str(),
        current == expectedWindowRect ? 1 : 0);
    const QPointF globalTopLeft = text->mapToGlobal(QPointF(0, 0));
    const QPointF globalBottomRight = text->mapToGlobal(QPointF(text->width(), text->height()));
    std::fprintf(stderr, "%s global (only to match screens): text top-left=(%.2f,%.2f) bottom-right=(%.2f,%.2f); window.mapToGlobal(0,0)=(%d,%d); text.window()==fixture window: %d\n", kDiag,
        globalTopLeft.x(), globalTopLeft.y(), globalBottomRight.x(), globalBottomRight.y(), dialogWindow.mapToGlobal(QPoint(0, 0)).x(), dialogWindow.mapToGlobal(QPoint(0, 0)).y(),
        text->window() == &dialogWindow ? 1 : 0);
    // which of the four borders of the unchanged comparator is violated, and by how much (same logical units, same 0.5 epsilon)
    const double epsilon = 0.5;
    const double leftOver = (expectedWindowRect.left() - epsilon) - after.left();
    const double rightOver = after.right() - (expectedWindowRect.right() + epsilon);
    const double topOver = (expectedWindowRect.top() - epsilon) - after.top();
    const double bottomOver = after.bottom() - (expectedWindowRect.bottom() + epsilon);
    std::fprintf(stderr, "%s violation (positive = outside): left=%.2f right=%.2f top=%.2f bottom=%.2f -> violated: %s%s%s%s\n", kDiag, leftOver, rightOver, topOver, bottomOver,
        leftOver > 0 ? "LEFT " : "", rightOver > 0 ? "RIGHT " : "", topOver > 0 ? "TOP " : "", bottomOver > 0 ? "BOTTOM " : "");
    const bool invalid = !(after.width() > 0) || !(after.height() > 0) || !(expectedWindowRect.width() > 0) || !(expectedWindowRect.height() > 0)
        || after.isNull() || expectedWindowRect.isNull() || std::isnan(after.x()) || std::isnan(after.y());
    std::fprintf(stderr, "%s invalid or zero geometry: %s (target rect empty=%d null=%d, window rect empty=%d null=%d)\n", kDiag, invalid ? "YES" : "no", after.isEmpty() ? 1 : 0,
        after.isNull() ? 1 : 0, expectedWindowRect.isEmpty() ? 1 : 0, expectedWindowRect.isNull() ? 1 : 0);
    int depth = 0;
    for (QQuickItem* item = text; item != nullptr; item = item->parentItem(), ++depth) {
        std::fprintf(stderr, "%s chain[%d] class=%s objectName='%s' rect=(x=%.2f y=%.2f w=%.2f h=%.2f) scene=(%s) clip=%d visible=%d opacity=%.2f", kDiag, depth,
            item->metaObject()->className(), item->objectName().toUtf8().constData(), item->x(), item->y(), item->width(), item->height(),
            rectText(sceneRectOf(item)).c_str(), item->clip() ? 1 : 0, item->isVisible() ? 1 : 0, item->opacity());
        const QVariant index = item->property("index");
        if (index.isValid()) std::fprintf(stderr, " index=%d", index.toInt());
        if (item->metaObject()->indexOfProperty("contentY") >= 0 && item->metaObject()->indexOfProperty("contentHeight") >= 0) {
            auto* contentItem = item->property("contentItem").value<QQuickItem*>();
            std::fprintf(stderr, " FLICKABLE contentX=%.2f contentY=%.2f originX=%.2f originY=%.2f contentWidth=%.2f contentHeight=%.2f viewport=%.2fx%.2f contentItem=%s",
                item->property("contentX").toDouble(), item->property("contentY").toDouble(), item->property("originX").toDouble(), item->property("originY").toDouble(),
                item->property("contentWidth").toDouble(), item->property("contentHeight").toDouble(), item->width(), item->height(),
                contentItem != nullptr ? rectText(QRectF(contentItem->x(), contentItem->y(), contentItem->width(), contentItem->height())).c_str() : "(null)");
        }
        std::fprintf(stderr, "\n");
    }
    for (std::size_t index = 0; index < trace.steps.size(); ++index) {
        const RevealStep& step = trace.steps[index];
        std::fprintf(stderr,
            "%s reveal step %d: flickable=%s objectName='%s' contentY before=%.2f; target centre in content y=%.2f; viewport=%.2f total=%.2f; clamp [0, %.2f]; requested=%.2f; setter accepted=%d; after setter=%.2f; after settle=%.2f\n",
            kDiag, static_cast<int>(index), step.flickable->metaObject()->className(), step.flickable->objectName().toUtf8().constData(), step.contentYBefore,
            step.centreInContentY, step.viewport, step.total, step.maxContentY, step.requestedContentY, step.setterAccepted ? 1 : 0, step.contentYAfterSetter,
            step.contentYAfterSettle);
    }
    if (trace.steps.empty()) std::fprintf(stderr, "%s reveal: no Flickable above the target\n", kDiag);
    std::fprintf(stderr, "%s ==== end of the failure snapshot ====\n", kDiag);
    std::fflush(stderr);
}

// C2-F1: the visible text must lie inside the scene rectangle of EVERY ancestor that clips (a Flickable viewport included); a zero or negative clip is a failure.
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

// the failure snapshot of the clipping check: root/client, the target, every clip rectangle, before/after the reveal, screen and DPR
void dumpClipFailure(const char* label, QQuickItem* text, const QRectF& before, const QRectF& windowRect, QQuickItem* dialogRoot, QQuickWindow& dialogWindow, qint64 revealMs)
{
    std::fprintf(stderr, "%s ==== CLIP CHECK FAILED: '%s' ====\n", kDiag, label);
    std::fprintf(stderr, "%s client (window logical)=%s; dialogRoot=%s; contentItem=%s\n", kDiag, rectText(windowRect).c_str(), rectText(sceneRectOf(dialogRoot)).c_str(),
        rectText(sceneRectOf(dialogWindow.contentItem())).c_str());
    std::fprintf(stderr, "%s target BEFORE reveal: %s; AFTER reveal+settle (%lld ms): %s\n", kDiag, rectText(before).c_str(), static_cast<long long>(revealMs),
        rectText(sceneRectOf(text)).c_str());
    int depth = 0;
    for (QQuickItem* item = text->parentItem(); item != nullptr; item = item->parentItem(), ++depth) {
        if (!item->clip()) continue;
        std::fprintf(stderr, "%s clip[%d] class=%s objectName='%s' scene=(%s) viewport=%.2fx%.2f\n", kDiag, depth, item->metaObject()->className(), item->objectName().toUtf8().constData(),
            rectText(sceneRectOf(item)).c_str(), item->width(), item->height());
    }
    QScreen* screen = dialogWindow.screen();
    std::fprintf(stderr, "%s screen='%s' dpr=%.3f window dpr=%.3f window=%dx%d\n", kDiag, screen != nullptr ? screen->name().toUtf8().constData() : "(none)",
        screen != nullptr ? screen->devicePixelRatio() : 0.0, dialogWindow.devicePixelRatio(), dialogWindow.width(), dialogWindow.height());
    std::fflush(stderr);
}

void rosterScenarios(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge, TempDatabase& database)
{
    g_c7Clock.start();
    diagStamp("C7 roster start");
    stage("C7 roster");
    ai::backend::BackendRuntime runtime({database.path("runtime.sqlite")});
    check(runtime.storageAvailable(), "C7: a private runtime on its own database");
    // both local models carry ONE display name: their labels are identical, only the stable ids tell them apart
    Catalog catalog(true, "Alpha", "Alpha");
    const std::string cloudProvider = must(catalog.service.createProvider({"Cloud", "openai", "https://api.openai.com", true, std::nullopt}), "cloud provider");
    app::CreateModelRequest cloudRequest;
    cloudRequest.providerId = cloudProvider;
    cloudRequest.apiModelId = "gpt-x";
    cloudRequest.displayName = "<b>Cloud</b> & model";
    cloudRequest.contextWindowTokens = 32768;
    cloudRequest.maxOutputTokens = 4096;
    const std::string cloudModel = must(catalog.service.createModel(cloudRequest), "cloud model");
    must(catalog.service.setModelAgentToolAdmission(catalog.alpha, true), "grant the first model");

    // the choices are produced by the REAL RunController (no Run is started; its list stays empty)
    RunController ready(runtime.orchestrationService(), runtime.artifactService(), catalog.service, runtime.manifestVerificationManualHandoffReadModelService(), true);
    RunController notReady(runtime.orchestrationService(), runtime.artifactService(), catalog.service, runtime.manifestVerificationManualHandoffReadModelService());
    until("the choices load", [&] { return !ready.agentChoicesLoading() && !notReady.agentChoicesLoading(); });
    check(ready.agentChoices().size() == 3 && ready.model()->rowCount() == 0, "C7: three choices, no Run");

    const auto indexOf = [](const QVariantList& choices, const std::string& modelId) {
        for (int index = 0; index < choices.size(); ++index) {
            if (choices[index].toMap().value("modelId").toString().toStdString() == modelId) return index;
        }
        check(false, "C7: the choice is missing: " + modelId);
        return -1;
    };
    const int idxAlpha = indexOf(ready.agentChoices(), catalog.alpha);
    const int idxBeta = indexOf(ready.agentChoices(), catalog.beta);
    const int idxCloud = indexOf(ready.agentChoices(), cloudModel);

    QQmlComponent component(&engine);
    component.setData(kRowHarness, QUrl(QStringLiteral("qrc:/model-agent-admission/RowHarness.qml")));
    if (component.isError()) {
        for (const auto& error : component.errors()) std::fprintf(stderr, "[model-agent-admission-qml] %s\n", error.toString().toUtf8().constData());
    }
    check(component.isReady(), "C7: the row harness compiles");
    QQuickWindow window;
    window.resize(660, 440);
    QVariantMap initial;
    initial.insert(QStringLiteral("hostRef"), QVariant::fromValue(hostWindow));
    initial.insert(QStringLiteral("colorsRef"), colors);
    initial.insert(QStringLiteral("choices"), ready.agentChoices());
    std::unique_ptr<QObject> owner(component.createWithInitialProperties(initial));
    auto* root = qobject_cast<QQuickItem*>(owner.get());
    check(root != nullptr, "C7: the row harness is an item");
    root->setParentItem(window.contentItem());
    window.show();
    until("the row window is exposed", [&] { return window.isExposed(); });
    settle();

    QObject* row = mustChild(root, "row");
    QObject* primary = mustChild(row, "rosterPrimaryAdmission");
    QObject* fallback = mustChild(row, "rosterFallbackAdmission");
    const auto primaryText = [&] { return textOf(mustChild(primary, "agentAdmissionStateText")); };
    const auto fallbackText = [&] { return textOf(mustChild(fallback, "agentAdmissionStateText")); };
    const auto setRoot = [&](const char* name, const QVariant& value) {
        root->setProperty(name, value);
        settle(15);
    };
    const auto checkFits = [&](QObject* panel, const char* what) {
        if (!flag(panel, "visible")) return;
        QObject* text = mustChild(panel, "agentAdmissionStateText");
        checkTextFits(text, what);
        check(text->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), std::string(what) + " is plain text");
        check(inside(text, sceneRectOf(row)), std::string(what) + " stays inside the row");
    };

    // the primary and the fallback show their OWN state
    setRoot("primaryIndex", idxAlpha);
    setRoot("fallbackIndex", -1);
    check(flag(primary, "visible") && primaryText() == adm::textAdmitted(), "C7: the primary model is allowed");
    check(!flag(fallback, "visible"), "C7: no fallback chosen, nothing shown for it");
    setRoot("fallbackIndex", idxBeta);
    check(flag(fallback, "visible") && fallbackText() == adm::textNotAdmitted() && primaryText() == adm::textAdmitted(),
        "C7: the fallback shows ITS state, the primary keeps its own");
    checkFits(primary, "C7 primary");
    checkFits(fallback, "C7 fallback");
    // a changed selection changes the text
    setRoot("primaryIndex", idxBeta);
    check(primaryText() == adm::textNotAdmitted(), "C7: the new primary shows its state");
    // a cloud model adds nothing, as primary or as fallback
    setRoot("primaryIndex", idxCloud);
    check(!flag(primary, "visible"), "C7: a cloud primary adds nothing");
    setRoot("primaryIndex", idxAlpha);
    setRoot("fallbackIndex", idxCloud);
    check(!flag(fallback, "visible"), "C7: a cloud fallback adds nothing");
    setRoot("fallbackIndex", idxBeta);
    // a Manifest roster has no fallback
    setRoot("manifest", true);
    check(!flag(fallback, "visible") && flag(primary, "visible"), "C7: a Manifest roster shows no fallback");
    setRoot("manifest", false);

    // changed choices (a revoke in the catalog, then a re-read) update the text of the same selection
    must(catalog.service.setModelAgentToolAdmission(catalog.alpha, false), "revoke");
    ready.refreshAgentChoices();
    until("the revoked choice is read", [&] {
        return !ready.agentChoicesLoading() && ready.agentChoices()[idxAlpha].toMap().value("agentToolAdmissionState") == "not_admitted";
    });
    setRoot("choices", ready.agentChoices());
    check(primaryText() == adm::textNotAdmitted(), "C7: changed choices update the text");

    // the composition that is not ready: every local model says so, a cloud model still adds nothing
    setRoot("choices", notReady.agentChoices());
    setRoot("primaryIndex", idxAlpha);
    setRoot("fallbackIndex", idxBeta);
    check(primaryText() == adm::textFeatureDisabled() && fallbackText() == adm::textFeatureDisabled(), "C7: not ready: the feature text for both");
    setRoot("primaryIndex", idxCloud);
    check(!flag(primary, "visible"), "C7: not ready: a cloud model adds nothing");
    setRoot("primaryIndex", idxAlpha);
    checkFits(primary, "C7 not-ready primary");

    // choices that carry none of the fields (an older composition) show nothing and warn about nothing
    QVariantList legacy;
    legacy.push_back(QVariantMap {{"providerId", "p"}, {"modelId", "m"}, {"label", "Legacy"}});
    setRoot("choices", legacy);
    setRoot("primaryIndex", 0);
    setRoot("fallbackIndex", 0);
    check(!flag(primary, "visible") && !flag(fallback, "visible"), "C7: choices without the fields show nothing");
    check(ready.model()->rowCount() == 0, "C7: nothing started a Run");
    window.hide();

    stage("C7 new run dialog");
    // ---- R2: the REAL NewRunDialog with its nested RosterSetupSection and RosterMemberRows -------------------------------------------
    // The row scenarios above left Alpha revoked: the dialog starts from a stated catalog (Alpha allowed, Beta not), re-read by both controllers.
    must(catalog.service.setModelAgentToolAdmission(catalog.alpha, true), "allow Alpha for the dialog scenario");
    ready.refreshAgentChoices();
    notReady.refreshAgentChoices();
    until("the dialog scenario starts from the stated catalog", [&] {
        return !ready.agentChoicesLoading() && !notReady.agentChoicesLoading()
            && ready.agentChoices()[idxAlpha].toMap().value("agentToolAdmissionState") == "admitted"
            && ready.agentChoices()[idxBeta].toMap().value("agentToolAdmissionState") == "not_admitted";
    });
    check(ready.agentChoices()[idxAlpha].toMap().value("label") == ready.agentChoices()[idxBeta].toMap().value("label"),
        "C7 dialog: the two local choices have the SAME display label");
    QQmlComponent dialogComponent(&engine);
    dialogComponent.setData(kDialogHarness, QUrl(QStringLiteral("qrc:/model-agent-admission/DialogHarness.qml")));
    if (dialogComponent.isError()) {
        for (const auto& error : dialogComponent.errors()) std::fprintf(stderr, "[model-agent-admission-qml] %s\n", error.toString().toUtf8().constData());
    }
    check(dialogComponent.isReady(), "C7 dialog: the harness compiles");
    QQuickWindow dialogWindow;
    dialogWindow.resize(1220, 940);
    QVariantMap dialogInitial;
    dialogInitial.insert(QStringLiteral("hostRef"), QVariant::fromValue(hostWindow));
    dialogInitial.insert(QStringLiteral("colorsRef"), colors);
    dialogInitial.insert(QStringLiteral("bridgeRef"), QVariant::fromValue<QObject*>(&bridge));
    dialogInitial.insert(QStringLiteral("choices"), ready.agentChoices());
    std::unique_ptr<QObject> dialogOwner(dialogComponent.createWithInitialProperties(dialogInitial));
    auto* dialogRoot = qobject_cast<QQuickItem*>(dialogOwner.get());
    check(dialogRoot != nullptr, "C7 dialog: the harness is an item");
    dialogRoot->setParentItem(dialogWindow.contentItem());
    dialogWindow.show();
    until("the dialog window is exposed", [&] { return dialogWindow.isExposed(); });
    diagStamp("dialog window exposed");
    // C2-F1: the root and the contentItem agree with the ACTUAL logical client of the window (not with the requested 1220x940), same 0.5 tolerance
    until("the dialog root follows the logical client of its window", [&] {
        const QRectF client(0, 0, dialogWindow.width(), dialogWindow.height());
        const QRectF rootScene = dialogRoot->mapRectToScene(QRectF(0, 0, dialogRoot->width(), dialogRoot->height()));
        const QRectF contentScene = dialogWindow.contentItem()->mapRectToScene(QRectF(0, 0, dialogWindow.contentItem()->width(), dialogWindow.contentItem()->height()));
        const auto closeTo = [](const QRectF& a, const QRectF& b) {
            return std::abs(a.left() - b.left()) <= 0.5 && std::abs(a.top() - b.top()) <= 0.5 && std::abs(a.right() - b.right()) <= 0.5
                && std::abs(a.bottom() - b.bottom()) <= 0.5;
        };
        return client.width() > 0 && client.height() > 0 && dialogRoot->width() > 0 && dialogRoot->height() > 0 && closeTo(rootScene, client) && closeTo(contentScene, client);
    });
    diagStamp("dialog root agrees with the window client");
    QObject* dialog = mustChild(dialogRoot, "newRunDialog");

    const auto stableId = [](const QVariantList& choices, int index) { return choices[index].toMap().value("modelId").toString(); };
    const auto entry = [&](const char* name, int position, const std::string& modelId, const std::string& providerId, const std::string& fallbackModelId,
                           const std::string& fallbackProviderId) {
        QVariantMap value;
        value.insert(QStringLiteral("agentName"), QString::fromLatin1(name));
        value.insert(QStringLiteral("role"), QString::fromLatin1(name));
        value.insert(QStringLiteral("instructions"), QString());
        value.insert(QStringLiteral("providerId"), QString::fromStdString(providerId));
        value.insert(QStringLiteral("modelId"), QString::fromStdString(modelId));
        value.insert(QStringLiteral("fallbackProviderId"), QString::fromStdString(fallbackProviderId));
        value.insert(QStringLiteral("fallbackModelId"), QString::fromStdString(fallbackModelId));
        value.insert(QStringLiteral("maxAttempts"), 1);
        value.insert(QStringLiteral("workspaceAccess"), false);
        value.insert(QStringLiteral("stageType"), position == 0 ? QStringLiteral("architect") : QStringLiteral("agent-%1").arg(position + 1));
        value.insert(QStringLiteral("position"), position);
        value.insert(QStringLiteral("leadArchitect"), position == 0);
        value.insert(QStringLiteral("dependencies"), QVariantList());
        value.insert(QStringLiteral("timeoutMs"), 300000);
        return value;
    };
    // the existing prefill path of the dialog: a per-Run roster of three members. The lead has a primary and no fallback; the second has a
    // primary and a fallback; the third is a cloud model with a local fallback.
    QVariantMap prefill;
    prefill.insert(QStringLiteral("title"), QStringLiteral("Admission roster"));
    prefill.insert(QStringLiteral("task"), QStringLiteral("A task"));
    prefill.insert(QStringLiteral("projectId"), QString());
    prefill.insert(QStringLiteral("workspacePath"), QString());
    prefill.insert(QStringLiteral("launchMode"), QStringLiteral("custom_roster"));
    prefill.insert(QStringLiteral("workflowId"), QString());
    prefill.insert(QStringLiteral("maxParallelism"), 2);
    prefill.insert(QStringLiteral("providerBudget"), QVariantMap());
    prefill.insert(QStringLiteral("interfaceContracts"), QVariantList());
    prefill.insert(QStringLiteral("isDraft"), false);
    prefill.insert(QStringLiteral("allowEvidenceBackedNoChanges"), false);
    prefill.insert(QStringLiteral("automaticVerificationRepair"), true);
    prefill.insert(QStringLiteral("roster"), QVariantList {
        entry("lead", 0, catalog.alpha, catalog.providerId, "", ""),
        entry("worker-a", 1, catalog.beta, catalog.providerId, catalog.alpha, catalog.providerId),
        entry("worker-b", 2, cloudModel, cloudProvider, catalog.beta, catalog.providerId)});
    check(dialog->setProperty("prefillData", prefill), "C7 dialog: the prefill is set");
    check(QMetaObject::invokeMethod(dialog, "open"), "C7 dialog: open");
    until("the dialog is open", [&] { return flag(dialog, "opened"); });
    settle(30);
    diagStamp("the dialog is open and settled (first open)");

    // R1 of the C2 follow-up, now FIRST (C2-D1): "fallbackMissing" is ALWAYS a Boolean. It is read from the dialog's OWN ListModel (the model every
    // delegate is built from), never through the typed row delegate, which may already have converted a wrong value. ONE list model for every case:
    // the same object after clear / prefill / reopen. A stated fallback is any id; it is missing when no choice matches the pair.
    int roleCases = 0;
    {
        stage("C7 fallbackMissing role");
        auto* rosterModel = qobject_cast<QAbstractItemModel*>(mustChild(dialog, "rosterModel"));
        check(rosterModel != nullptr, "R1: the dialog's roster is an item model");
        int missingRole = -1;
        int modelChoiceRole = -1;
        int agentNameRole = -1;
        const QHash<int, QByteArray> roleNames = rosterModel->roleNames();
        for (auto it = roleNames.constBegin(); it != roleNames.constEnd(); ++it) {
            if (it.value() == "fallbackMissing") missingRole = it.key();
            if (it.value() == "modelChoiceIndex") modelChoiceRole = it.key();
            if (it.value() == "agentName") agentNameRole = it.key();
        }
        check(missingRole >= 0 && modelChoiceRole >= 0 && agentNameRole >= 0, "R1: the roster model has the roles it is read through");
        const auto reopenWith = [&](const QVariantMap& rosterEntry) {
            if (flag(dialog, "opened")) {
                check(QMetaObject::invokeMethod(dialog, "close"), "R1: close");
                until("R1: the dialog is closed", [&] { return !flag(dialog, "opened"); });
            }
            QVariantMap again = prefill;
            again.insert(QStringLiteral("roster"), QVariantList {rosterEntry});
            check(dialog->setProperty("prefillData", again), "R1: the prefill is set");
            check(QMetaObject::invokeMethod(dialog, "open"), "R1: open");
            until("R1: the dialog is open", [&] { return flag(dialog, "opened"); });
            settle(30);
        };
        const auto expectRole = [&](const QVariantMap& rosterEntry, bool expectedMissing, const std::string& what) {
            reopenWith(rosterEntry);
            check(qobject_cast<QAbstractItemModel*>(mustChild(dialog, "rosterModel")) == rosterModel, "R1 " + what + ": the SAME list model object");
            check(rosterModel->rowCount() == 1, "R1 " + what + ": one roster row (" + std::to_string(rosterModel->rowCount()) + ")");
            const QVariant value = rosterModel->data(rosterModel->index(0, 0), missingRole);
            check(value.typeId() == QMetaType::Bool && value.toBool() == expectedMissing,
                "R1 " + what + ": the model role is a Bool " + (expectedMissing ? "true" : "false") + " (type " + std::string(value.typeName() ? value.typeName() : "invalid")
                    + ", value '" + value.toString().toStdString() + "')");
            check(flag(dialog, "invalidPrefillTarget") == expectedMissing, "R1 " + what + ": invalidPrefillTarget keeps its meaning");
            check(rosterModel->data(rosterModel->index(0, 0), agentNameRole).toString() == QStringLiteral("lead")
                      && rosterModel->data(rosterModel->index(0, 0), modelChoiceRole).toInt() == idxAlpha,
                "R1 " + what + ": the primary is the chosen Alpha (nothing was replaced by a stand-in)");
            ++roleCases;
        };
        const QVariantMap noFallback = entry("lead", 0, catalog.alpha, catalog.providerId, "", "");
        QVariantMap absent = noFallback;
        absent.remove(QStringLiteral("fallbackProviderId"));
        absent.remove(QStringLiteral("fallbackModelId"));
        expectRole(noFallback, false, "both fallback ids empty");
        expectRole(absent, false, "both fallback ids absent");
        expectRole(entry("lead", 0, catalog.alpha, catalog.providerId, "", catalog.providerId), true, "only the fallback provider");
        expectRole(entry("lead", 0, catalog.alpha, catalog.providerId, catalog.beta, ""), true, "only the fallback model");
        expectRole(entry("lead", 0, catalog.alpha, catalog.providerId, catalog.beta, catalog.providerId), false, "a complete existing pair");
        expectRole(entry("lead", 0, catalog.alpha, catalog.providerId, "no-such-model", "no-such-provider"), true, "a complete unresolvable pair");
        const int tableCases = roleCases;
        // none -> an unresolvable fallback -> none again, on the same model and the same dialog object
        expectRole(noFallback, false, "sequence: no fallback");
        expectRole(entry("lead", 0, catalog.alpha, catalog.providerId, "no-such-model", "no-such-provider"), true, "sequence: an unresolvable fallback");
        expectRole(noFallback, false, "sequence: no fallback again");
        check(dialogRoot->property("startSignals").toInt() == 0, "R1: no start signal was emitted");
        std::fprintf(stderr, "[model-agent-admission-qml] R1 role contract passed: %d table cases + a sequence of %d (total %d), one list model, no start signal\n", tableCases,
            roleCases - tableCases, roleCases);
        std::fflush(stderr);
    }
    diagStamp("R1 role contract done");

    // restore the ORIGINAL three-member prefill, exactly as the first open had it (the same catalog and choices: Alpha allowed, Beta not)
    if (flag(dialog, "opened")) {
        check(QMetaObject::invokeMethod(dialog, "close"), "C7 dialog: close before the restore");
        until("the dialog is closed before the restore", [&] { return !flag(dialog, "opened"); });
    }
    check(dialog->setProperty("prefillData", prefill), "C7 dialog: the three-member prefill is restored");
    check(QMetaObject::invokeMethod(dialog, "open"), "C7 dialog: open again");
    until("the dialog is open again", [&] { return flag(dialog, "opened"); });
    settle(30);
    diagStamp("the original three-member prefill is restored and settled");

    // from here on EVERY row pointer is taken after the restore
    const auto rows = [&] {
        std::vector<QQuickItem*> found;
        collectNamed(qobject_cast<QQuickItem*>(dialog->property("contentItem").value<QObject*>()), QStringLiteral("rosterMemberRow"), found);
        std::sort(found.begin(), found.end(), [](QQuickItem* left, QQuickItem* right) { return left->property("index").toInt() < right->property("index").toInt(); });
        return found;
    };
    until("the three roster rows exist", [&] { return rows().size() == 3; });
    const std::vector<QQuickItem*> memberRows = rows();
    QObject* section = mustChild(dialog, "rosterSetupSection");
    check(flag(section, "visible"), "C7 dialog: the nested roster section is visible");

    const auto panelOf = [&](QQuickItem* memberRow, const char* name) { return mustChild(memberRow, name); };
    const auto shownText = [&](QObject* panel) { return flag(panel, "visible") ? textOf(mustChild(panel, "agentAdmissionStateText")) : QString(); };
    const auto windowRect = QRectF(0, 0, dialogWindow.width(), dialogWindow.height());
    dumpLayoutDiag(dialogWindow, dialogRoot, dialog, hostWindow, windowRect, QSize(1220, 940));
    // a visible text is reached by an ordinary scroll, lies in the window and fits its own box
    const auto checkReachable = [&](QObject* panel, const char* what) {
        if (!flag(panel, "visible")) return;
        QObject* text = mustChild(panel, "agentAdmissionStateText");
        // C2-D1: only the collection of data is new; the reveal, the comparator and the assert are exactly the ones that were here
        const QRectF before = sceneRectOf(text);
        RevealTrace trace;
        g_revealTrace = &trace;
        QElapsedTimer revealClock;
        revealClock.start();
        revealInFlickables(qobject_cast<QQuickItem*>(text));
        const qint64 revealMs = revealClock.elapsed();
        g_revealTrace = nullptr;
        const bool reachable = inside(text, windowRect);
        if (reachable) {
            std::fprintf(stderr, "%s ok '%s' scene=%s reveal+settle=%lldms t+%lldms\n", kDiag, what, rectText(sceneRectOf(text)).c_str(), static_cast<long long>(revealMs),
                static_cast<long long>(g_c7Clock.elapsed()));
        } else {
            dumpReachFailure(what, panel, qobject_cast<QQuickItem*>(text), before, sceneRectOf(text), windowRect, dialogWindow, trace, revealMs);
        }
        check(inside(text, windowRect), std::string(what) + " is inside the window after the scroll");
        // C2-F1: and inside every clipping viewport above it (one scene), not only inside the window
        const bool clipped = insideEveryClip(qobject_cast<QQuickItem*>(text));
        if (!clipped) dumpClipFailure(what, qobject_cast<QQuickItem*>(text), before, windowRect, dialogRoot, dialogWindow, revealMs);
        check(clipped, std::string(what) + " is inside every clipping viewport after the scroll");
        checkTextFits(text, what);
    };
    const auto expectRow = [&](int position, const QString& primaryExpected, const QString& fallbackExpected, const char* what) {
        QObject* primaryPanel = panelOf(memberRows[position], "rosterPrimaryAdmission");
        QObject* fallbackPanel = panelOf(memberRows[position], "rosterFallbackAdmission");
        const QString primaryActual = shownText(primaryPanel);
        const QString fallbackActual = shownText(fallbackPanel);
        if (primaryActual != primaryExpected || fallbackActual != fallbackExpected) {
            std::fprintf(stderr, "[model-agent-admission-qml] %s: primary='%s' (expected '%s') fallback='%s' (expected '%s')\n", what,
                primaryActual.toUtf8().constData(), primaryExpected.toUtf8().constData(), fallbackActual.toUtf8().constData(),
                fallbackExpected.toUtf8().constData());
        }
        check(primaryActual == primaryExpected && fallbackActual == fallbackExpected, std::string("C7 dialog: ") + what);
        checkReachable(primaryPanel, what);
        checkReachable(fallbackPanel, what);
    };

    // 1. each row selected the stable id of ITS models (identical labels did not confuse the selection), and the "No fallback" entry did
    // not shift the fallback index
    check(memberRows[0]->property("modelChoiceIndex").toInt() == idxAlpha && memberRows[0]->property("fallbackChoiceIndex").toInt() == -1,
        "C7 dialog: row 0 selected Alpha and no fallback");
    check(memberRows[1]->property("modelChoiceIndex").toInt() == idxBeta && memberRows[1]->property("fallbackChoiceIndex").toInt() == idxAlpha,
        "C7 dialog: row 1 selected Beta with the Alpha fallback by id (not by the identical label)");
    check(memberRows[2]->property("modelChoiceIndex").toInt() == idxCloud && memberRows[2]->property("fallbackChoiceIndex").toInt() == idxBeta,
        "C7 dialog: row 2 selected the cloud model with the Beta fallback");
    expectRow(0, adm::textAdmitted(), QString(), "row 0: Alpha allowed, no fallback panel");
    expectRow(1, adm::textNotAdmitted(), adm::textAdmitted(), "row 1: Beta off, its fallback Alpha allowed");
    expectRow(2, QString(), adm::textNotAdmitted(), "row 2: a cloud primary adds nothing, its fallback Beta is off");
    const QObject* const dialogBefore = dialog;
    const std::vector<QQuickItem*> rowsBefore = memberRows;

    // 2. the parent's choices change (Alpha is revoked, Beta is allowed): the nested panels follow WITHOUT a new dialog or new rows
    must(catalog.service.setModelAgentToolAdmission(catalog.alpha, false), "revoke Alpha");
    must(catalog.service.setModelAgentToolAdmission(catalog.beta, true), "allow Beta");
    ready.refreshAgentChoices();
    notReady.refreshAgentChoices();
    until("both controllers re-read the catalog", [&] {
        return !ready.agentChoicesLoading() && !notReady.agentChoicesLoading()
            && ready.agentChoices()[idxBeta].toMap().value("agentToolAdmissionState") == "admitted";
    });
    check(dialogRoot->setProperty("choices", ready.agentChoices()), "C7 dialog: the parent gives the new choices");
    settle(30);
    check(dialog == dialogBefore && rows() == rowsBefore && flag(dialog, "opened"), "C7 dialog: the same dialog and the same rows");
    expectRow(0, adm::textNotAdmitted(), QString(), "after the change, row 0: Alpha off");
    expectRow(1, adm::textAdmitted(), adm::textNotAdmitted(), "after the change, row 1: Beta allowed, fallback Alpha off");
    expectRow(2, QString(), adm::textAdmitted(), "after the change, row 2: cloud silent, fallback Beta allowed");
    check(stableId(ready.agentChoices(), idxAlpha).toStdString() == catalog.alpha, "C7 dialog: the choice ids are the stable ids");

    // 3. a changed selection (the same route the ComboBox takes) updates only that row's panels; "No fallback" removes the fallback panel
    check(QMetaObject::invokeMethod(memberRows[2], "fieldChanged", Q_ARG(QString, QStringLiteral("modelChoiceIndex")), Q_ARG(QVariant, QVariant(idxAlpha))),
        "C7 dialog: select Alpha for row 2");
    check(QMetaObject::invokeMethod(memberRows[2], "fieldChanged", Q_ARG(QString, QStringLiteral("fallbackChoiceIndex")), Q_ARG(QVariant, QVariant(-1))),
        "C7 dialog: no fallback for row 2");
    check(QMetaObject::invokeMethod(memberRows[0], "fieldChanged", Q_ARG(QString, QStringLiteral("fallbackChoiceIndex")), Q_ARG(QVariant, QVariant(idxBeta))),
        "C7 dialog: Beta as the fallback of row 0");
    settle(30);
    expectRow(0, adm::textNotAdmitted(), adm::textAdmitted(), "after the selection, row 0 gained a Beta fallback");
    expectRow(1, adm::textAdmitted(), adm::textNotAdmitted(), "after the selection, row 1 is unchanged");
    expectRow(2, adm::textNotAdmitted(), QString(), "after the selection, row 2: Alpha primary, no fallback panel");

    // 4. a Manifest roster has no fallback: every fallback panel is gone, the primary ones stay
    check(section->setProperty("manifestChecked", true), "C7 dialog: switch to the Manifest roster");
    settle(30);
    check(flag(dialog, "manifestRoster"), "C7 dialog: the dialog is in the Manifest roster mode");
    const std::vector<QQuickItem*> manifestRows = rows();
    check(manifestRows.size() >= 2, "C7 dialog: a Manifest roster keeps its members");
    for (QQuickItem* memberRow : manifestRows) {
        check(!flag(panelOf(memberRow, "rosterFallbackAdmission"), "visible"), "C7 dialog: a Manifest member shows no fallback permission");
    }
    check(section->setProperty("manifestChecked", false), "C7 dialog: back to the plain roster");
    settle(30);

    // 5. the composition that is not ready: every local model says so, a cloud model stays silent, and there is no action anywhere
    check(dialogRoot->setProperty("choices", notReady.agentChoices()), "C7 dialog: choices of a composition that is not ready");
    settle(30);
    const std::vector<QQuickItem*> finalRows = rows();
    check(finalRows.size() >= 3, "C7 dialog: the rows are still there");
    bool sawFeatureText = false;
    for (QQuickItem* memberRow : finalRows) {
        for (const char* name : {"rosterPrimaryAdmission", "rosterFallbackAdmission"}) {
            QObject* panel = panelOf(memberRow, name);
            if (!flag(panel, "visible")) continue;
            check(shownText(panel) == adm::textFeatureDisabled(), "C7 dialog: not ready: the feature text for every local model");
            sawFeatureText = true;
            check(!flag(mustChild(panel, "agentAdmissionCheck"), "visible") && !flag(mustChild(panel, "agentAdmissionClearButton"), "visible"),
                "C7 dialog: no grant or revoke action in the roster");
        }
    }
    check(sawFeatureText, "C7 dialog: at least one local model showed the feature text");
    // a cloud primary adds nothing even here
    check(QMetaObject::invokeMethod(finalRows[2], "fieldChanged", Q_ARG(QString, QStringLiteral("modelChoiceIndex")), Q_ARG(QVariant, QVariant(idxCloud))), "C7 dialog: the cloud model as the primary of row 2");
    settle(30);
    check(!flag(panelOf(finalRows[2], "rosterPrimaryAdmission"), "visible"), "C7 dialog: a cloud model adds nothing, ready or not");

    // 6. nothing started: no Run, no start signal, no command of the dialog
    check(dialogRoot->property("startSignals").toInt() == 0, "C7 dialog: no start signal was emitted");
    check(ready.model()->rowCount() == 0 && notReady.model()->rowCount() == 0, "C7 dialog: no Run exists");
    check(QMetaObject::invokeMethod(dialog, "close"), "C7 dialog: close");
    until("the dialog is closed", [&] { return !flag(dialog, "opened"); });

    dialogWindow.hide();
}

} // namespace

void runModelAgentAdmissionQmlTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors)
{
    auto& sink = ai::ui::test_support::FaultSink::shared();
    const std::size_t faultsBefore = sink.count();
    TempDatabase database;
    {
        stage("bridge");
        BackendBridge bridge(database.pathQt("bridge.sqlite"));
        check(bridge.storageAvailable(), "the bridge has its own storage");
        check(bridge.agentAdmissionAvailable() == kRealSessions && bridge.providerCatalogController().agentAdmissionAvailable() == kRealSessions,
            "the production bridge follows the build (the desktop opt-in)");

        stage("C6 ready");
        readyComposition(engine, hostWindow, colors, bridge);
        unreadyComposition(engine, hostWindow, colors, bridge);
        productionComposition(engine, hostWindow, colors, database);
        geometry(engine, hostWindow, colors, bridge, 900, 760);
        geometry(engine, hostWindow, colors, bridge, 800, 600);
        rosterScenarios(engine, hostWindow, colors, bridge, database);
    }
    // the bridge and the runtime are destroyed: the cleanup result is stated now, and a fault is a failure
    const bool clean = database.directory.finish();
    for (std::size_t index = faultsBefore; index < sink.count(); ++index) {
        std::fprintf(stderr, "[model-agent-admission-qml] fixture fault: %s\n", sink.messages()[index].c_str());
    }
    check(clean && sink.count() == faultsBefore, "the owned temporary directory was cleaned");
    std::fprintf(stderr, "[model-agent-admission-qml] provider form, geometry, roster and New Run dialog scenarios passed\n");
}
