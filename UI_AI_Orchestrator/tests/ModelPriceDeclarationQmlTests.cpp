#include "ModelPriceDeclarationQmlTests.hpp"

#include "../test_support/OwnedTempDirectory.hpp"
#include "../test_support/QtTestSupport.hpp"

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/ModelListModel.hpp>
#include <ai/ui/ProviderCatalogController.hpp>

#include <QAccessible>
#include <QCoreApplication>
#include <QMetaObject>
#include <QMouseEvent>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickWindow>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// L2-2 (design section 131.3), the real forms:
//   N1  the NORMAL path on the REAL ProvidersPage over a REAL ProviderCatalogController on a private SQLite database: open the pricing form with the
//       ordinary "$" control of the model row, choose Free with a real click, Save, see the stored declaration and the label in the details panel;
//       then Use rates, type the rates, Save, see the exact rates
//   N2  the command traces on a private counting repository under the same real page and controller (failure hooks only add failures): the ordered
//       repository writes of every sequence, a failed first or second step, a failed reload, and the next explicit Save
//   N3  the models of one name, a reload underneath and a model that disappears: the form stays on ITS model
//   N4  external text is plain text
//   N5  900x760 and 800x600: the whole form is inside the window and reachable by an ordinary scroll
//   N6  (L9-1) the create form saves the Max output the user typed, refuses an invalid one, and a model without a price shows "Price not set" in the row
// Only private data: in-memory repositories or a BackendBridge on its own temporary database. No app, no network, no owner profile.

namespace {

using namespace std::chrono_literals;
namespace app = ai::application;
namespace fs = std::filesystem;

// The readiness of the REAL production bridge is the compile predicate of the build (C2: the desktop composition opts in), never the getter under test.
#if defined(AIO_TEST_REAL_AGENT_SESSIONS)
constexpr bool kRealSessions = true;
#else
constexpr bool kRealSessions = false;
#endif

constexpr const char* kTag = "[model-price-declaration-qml]";

void check(bool condition, const std::string& what)
{
    if (condition) return;
    std::fprintf(stderr, "%s FAILED: %s\n", kTag, what.c_str());
    std::fflush(stderr);
    std::abort();
}

void stage(const char* name)
{
    std::fprintf(stderr, "%s stage: %s\n", kTag, name);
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

void mustVoid(const ai::common::Result<void>& result, const std::string& what)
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
        parent->setProperty("contentY", std::clamp(inContent.y() - viewport / 2, 0.0, std::max(0.0, total - viewport)));
    }
    settle(10);
}

void collectIf(QQuickItem* root, const std::function<bool(QQuickItem*)>& predicate, std::vector<QQuickItem*>& out)
{
    if (predicate(root)) out.push_back(root);
    for (QQuickItem* child : root->childItems()) collectIf(child, predicate, out);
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

const char* const kRateFields[] = {"inputPriceField", "outputPriceField", "cacheWritePriceField", "cacheReadPriceField",
    "cacheWriteOneHourPriceField", "longContextInputPriceField", "longContextOutputPriceField", "longContextCacheWritePriceField",
    "longContextCacheReadPriceField", "longContextCacheWriteOneHourPriceField"};

// ---- the private catalog: the REAL service over in-memory repositories and a counting repository with failure hooks --------------------------
class SpyModels final : public app::IModelRepository {
public:
    explicit SpyModels(const app::IProviderRepository& providers)
        : inner(providers)
    {
    }

    app::InMemoryModelRepository inner;
    // every WRITE in order: "update" / "declare:free" / "declare:unspecified", and the model each one named
    std::vector<std::string> writes;
    std::vector<std::string> writeIds;
    std::optional<ai::common::Error> updateFailure;
    std::optional<ai::common::Error> declarationFailure;
    std::optional<ai::common::Error> listFailure;
    // after the NEXT successful write of that kind the catalog read fails (the write happened, the reload does not)
    std::optional<ai::common::Error> listFailureAfterUpdate;
    std::optional<ai::common::Error> listFailureAfterDeclaration;

    ai::common::Result<app::Model> insert(app::Model value) override { return inner.insert(std::move(value)); }
    ai::common::Result<app::Model> update(app::Model value) override
    {
        writes.push_back("update");
        writeIds.push_back(value.id);
        if (updateFailure) return ai::common::Result<app::Model>::failure(*updateFailure);
        auto result = inner.update(std::move(value));
        if (result.success() && listFailureAfterUpdate) listFailure = listFailureAfterUpdate;
        return result;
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
    ai::common::Result<void> grantAgentToolAdmission(const app::AgentToolAdmissionGrant& grant) override { return inner.grantAgentToolAdmission(grant); }
    ai::common::Result<void> revokeAgentToolAdmission(const app::ModelId& id) override { return inner.revokeAgentToolAdmission(id); }
    ai::common::Result<void> setPriceDeclaration(const app::ModelId& id, app::ModelPriceDeclaration declaration) override
    {
        writes.push_back(declaration == app::ModelPriceDeclaration::ExplicitFree ? "declare:free" : "declare:unspecified");
        writeIds.push_back(id);
        if (declarationFailure) return ai::common::Result<void>::failure(*declarationFailure);
        auto result = inner.setPriceDeclaration(id, declaration);
        if (result.success() && listFailureAfterDeclaration) listFailure = listFailureAfterDeclaration;
        return result;
    }
};

struct PriceCatalog {
    app::InMemoryProviderRepository providers;
    SpyModels models {providers};
    app::ProviderCatalogService service {providers, models};
    std::unique_ptr<ProviderCatalogController> controller;
    QObject listener;
    std::string providerId;
    int catalogChanged {0};

    PriceCatalog()
    {
        providerId = must(service.createProvider({"Local", "local", "http://127.0.0.1:18080/v1", true, std::nullopt}), "provider");
        controller = std::make_unique<ProviderCatalogController>(service);   // an explicitly OFF composition: the permission readiness is false
        QObject::connect(controller.get(), &ProviderCatalogController::catalogChanged, &listener, [this] { ++catalogChanged; });
    }

    std::string addModel(const char* apiModelId, const char* displayName, std::uint64_t input = 0, std::uint64_t output = 0)
    {
        app::CreateModelRequest request;
        request.providerId = providerId;
        request.apiModelId = apiModelId;
        request.displayName = displayName;
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        request.inputPriceMicrosPerMillionTokens = input;
        request.outputPriceMicrosPerMillionTokens = output;
        const std::string id = must(service.createModel(request), "model");
        controller->refresh();
        return id;
    }
    void declareFreeUnderneath(const std::string& id)
    {
        mustVoid(service.setModelPriceDeclaration(id, app::ModelPriceDeclaration::ExplicitFree), "declare free underneath");
        controller->refresh();
    }
    void clearWrites()
    {
        models.writes.clear();
        models.writeIds.clear();
    }
    [[nodiscard]] app::Model stored(const std::string& id) const
    {
        const auto found = must(models.inner.findById(id), "read the stored model");
        check(found.has_value(), "the stored model exists");
        return *found;
    }
    [[nodiscard]] QVariant role(const std::string& id, const char* name) const
    {
        QAbstractItemModel* list = controller->models();
        const auto names = list->roleNames();
        int roleId = -1;
        for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
            if (it.value() == name) roleId = it.key();
        }
        check(roleId >= 0, std::string("the role exists: ") + name);
        for (int row = 0; row < list->rowCount(); ++row) {
            if (list->data(list->index(row, 0), ModelListModel::ModelIdRole).toString().toStdString() == id) return list->data(list->index(row, 0), roleId);
        }
        check(false, "the model is in the read model: " + id);
        return {};
    }
    [[nodiscard]] QString mode(const std::string& id) const { return role(id, "priceMode").toString(); }
};

// The directory is OWNED: created exclusively, deleted only as its own leaf, an observable cleanup result (OwnedTempDirectory.hpp). The run function
// states that result AFTER the bridge and the runtime that use it are destroyed.
struct TempDatabase {
    ai::ui::test_support::OwnedTempDirectory directory {"aio-pricedecl-qml-"};
    [[nodiscard]] fs::path path(const char* name) const { return directory.file(std::string("state/") + name); }
    [[nodiscard]] QString pathQt(const char* name) const { return QString::fromStdWString(path(name).wstring()); }
};

// ---- the real ProvidersPage ----------------------------------------------------------------------------------------------------------------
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

    // TEST-ONLY FACADE of the bridge's property names: the catalog is the private (real) controller, the rest are the real objects of a real bridge on
    // its own database. It is not the BackendBridge and it never starts anything.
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
        component.setData(kPageHarness, QUrl(QStringLiteral("qrc:/model-price-declaration/PageHarness.qml")));
        if (component.isError()) {
            for (const auto& error : component.errors()) std::fprintf(stderr, "%s %s\n", kTag, error.toString().toUtf8().constData());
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
    QObject* dialog() { return mustChild(root_, "pricingDialog"); }
    QObject* panel() { return mustChild(root_, "providerDetailsPanel"); }
    QObject* item(const char* name) { return mustChild(dialog(), name); }
    // the model form (create and edit) of the page
    QObject* modelDialog() { return mustChild(root_, "modelFormDialog"); }
    QString formText(const char* name) { return textOf(mustChild(modelDialog(), name)); }
    void typeForm(const char* name, const char* value)
    {
        check(mustChild(modelDialog(), name)->setProperty("text", QString::fromLatin1(value)), "type into a model form field");
        settle(10);
    }
    void openCreate(const std::string& providerId)
    {
        check(QMetaObject::invokeMethod(modelDialog(), "openForProvider", Q_ARG(QVariant, QVariant(QString::fromStdString(providerId)))), "openForProvider");
        until("the create form is open", [&] { return flag(modelDialog(), "opened"); });
        settle(20);
    }
    // the real Add / Save control and the real Cancel control of the model form
    void saveCreate()
    {
        tap(mustChild(modelDialog(), "modelSaveButton"));
        until("the model form is closed after Save", [&] { return !flag(modelDialog(), "opened"); });
    }
    void closeCreate()
    {
        tap(mustChild(modelDialog(), "modelCancelButton"));
        until("the model form is closed after Cancel", [&] { return !flag(modelDialog(), "opened"); });
    }
    QQuickWindow& window() { return window_; }
    QRectF windowRect() { return QRectF(0, 0, window_.width(), window_.height()); }

    QVariantList snapshot() { return page()->property("modelsSnapshot").toList(); }
    QVariantMap snapshotOf(const std::string& modelId)
    {
        for (const QVariant& entry : snapshot()) {
            if (entry.toMap().value("modelId").toString().toStdString() == modelId) return entry.toMap();
        }
        return {};
    }
    void waitForModels(std::size_t count)
    {
        until("the models are in the page snapshot", [&] { return snapshot().size() == static_cast<qsizetype>(count); });
    }

    // The model's row in the details panel (the real delegate), found by the id it carries.
    QQuickItem* rowOf(const std::string& modelId)
    {
        std::vector<QQuickItem*> found;
        collectIf(qobject_cast<QQuickItem*>(panel()), [&](QQuickItem* candidate) {
            return candidate->metaObject()->indexOfProperty("deleteConfirming") >= 0
                && candidate->property("modelId").toString().toStdString() == modelId;
        }, found);
        check(found.size() == 1, "exactly one details row for the model " + modelId + " (" + std::to_string(found.size()) + ")");
        return found.front();
    }
    QObject* rowChild(const std::string& modelId, const char* name) { return mustChild(rowOf(modelId), name); }
    QString rowPriceText(const std::string& modelId) { return textOf(rowChild(modelId, "modelPriceText")); }

    // Brings the centre of `target` into the visible part of every Flickable above it, then taps it with a real mouse press/release.
    void tap(QObject* object)
    {
        auto* target = qobject_cast<QQuickItem*>(object);
        check(target != nullptr, "the tap target is an item");
        settle(10);
        revealInFlickables(target);
        const QPointF point = target->mapToScene(QPointF(target->width() / 2, target->height() / 2));
        check(windowRect().contains(point), "the tap target is inside the window: " + object->objectName().toStdString());
        QMouseEvent press(QEvent::MouseButtonPress, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &release);
        settle(20);
    }

    // The ordinary user control: the "$" of the model's row in the details panel.
    void openPricing(const std::string& modelId)
    {
        until("the model is in the page snapshot", [&] { return !snapshotOf(modelId).isEmpty(); });
        std::vector<QQuickItem*> dollars;
        collectIf(rowOf(modelId), [](QQuickItem* candidate) {
            return QString::fromLatin1(candidate->metaObject()->className()).startsWith(QStringLiteral("QQuickText")) && textOf(candidate) == QStringLiteral("$");
        }, dollars);
        check(dollars.size() == 1, "exactly one pricing control in the row of " + modelId);
        tap(dollars.front());
        until("the pricing form is open", [&] { return flag(dialog(), "opened"); });
        settle(20);
        check(dialog()->property("modelId").toString().toStdString() == modelId, "the form is pinned to the model that was opened");
    }
    void closeForm()
    {
        if (flag(dialog(), "opened")) tap(item("cancelPricingButton"));
        until("the form is closed", [&] { return !flag(dialog(), "opened"); });
    }
    void save() { tap(item("savePricingButton")); }
    void chooseFree() { tap(item("priceModeFreeButton")); }
    void chooseRates() { tap(item("priceModeRatesButton")); }
    void typeRate(const char* field, const char* value)
    {
        check(item(field)->setProperty("text", QString::fromLatin1(value)), "type into a rate field");
        settle(10);
    }
    QString fieldText(const char* field) { return textOf(item(field)); }
    QString notification() { return page()->property("notificationText").toString(); }
    // The notification of an earlier success is still on show for a few seconds: a case that says "no success" clears it first.
    void clearNotification() { check(page()->setProperty("notificationText", QString()), "clear the notification"); }

private:
    QQuickWindow window_;
    std::unique_ptr<QObject> owner_;
    QQuickItem* root_ {nullptr};
};

void checkWrites(const PriceCatalog& catalog, const std::vector<std::string>& expected, const std::string& what)
{
    std::string actual;
    for (const std::string& entry : catalog.models.writes) actual += entry + ' ';
    std::string wanted;
    for (const std::string& entry : expected) wanted += entry + ' ';
    check(catalog.models.writes == expected, what + ": the repository writes were [" + actual + "], expected [" + wanted + "]");
}

void checkTenZeros(PageHost& host, const std::string& what)
{
    for (const char* name : kRateFields) {
        check(host.fieldText(name) == QStringLiteral("0"), what + ": " + name + " shows 0 (" + host.fieldText(name).toStdString() + ")");
        check(flag(host.item(name), "locked"), what + ": " + name + " is read-only");
    }
}

void checkRatesEditable(PageHost& host, const std::string& what)
{
    for (const char* name : kRateFields) check(!flag(host.item(name), "locked"), what + ": " + name + " is editable");
    for (const char* name : {"inputPriceField", "outputPriceField", "cacheWritePriceField", "cacheReadPriceField", "cacheWriteOneHourPriceField"}) {
        check(host.fieldText(name) == QStringLiteral("0"), what + ": the flat " + name + " is back to what it was (" + host.fieldText(name).toStdString() + ")");
    }
}

// ---- N1: the normal path on the real page, the real catalog controller and its own SQLite database -----------------------------------------------
void normalPath(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge)
{
    stage("N1 normal path");
    ProviderCatalogController& catalog = bridge.providerCatalogController();
    const QString providerId = catalog.createProvider(QStringLiteral("Local"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:18080/v1"));
    check(!providerId.isEmpty(), "N1: a provider");
    const QString modelQ = catalog.createModel(providerId, QStringLiteral("qwen3:8b"), QStringLiteral("Qwen 3"), 32768, 4096, 3'000'000, 9'000'000);
    check(!modelQ.isEmpty(), "N1: a model with rates");
    const std::string id = modelQ.toStdString();
    int changed = 0;
    QObject listener;
    QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, &listener, [&] { ++changed; });

    PageHost host(engine, hostWindow, colors, &catalog, &bridge, 900, 760);
    host.waitForModels(1);
    check(flag(host.page(), "agentAdmissionAvailable") == kRealSessions, "N1: the production composition's readiness follows the build; the price does not depend on it");
    check(host.snapshotOf(id).value("priceMode").toString() == "rates_entered", "N1: the snapshot carries the Backend's mode");
    check(host.rowPriceText(id) == "$3.00 / $9.00", "N1: the row shows the rates");

    // open: the form shows the saved state and the stored rates; nothing is written
    host.openPricing(id);
    check(textOf(host.item("priceStoredStateText")) == "Saved state: Rates entered", "N1: the saved state is shown");
    check(host.fieldText("inputPriceField") == "3" && host.fieldText("outputPriceField") == "9", "N1: the stored rates are prefilled");
    check(flag(host.item("priceModeRatesButton"), "primary") && !flag(host.item("priceModeFreeButton"), "primary"), "N1: rates is the chosen mode");
    check(flag(host.item("savePricingButton"), "enabled") && !flag(host.item("priceReloadButton"), "visible"), "N1: Save is available, there is nothing to reload");
    check(changed == 0, "N1: opening wrote nothing");

    // a real click on Free: ten visible zeros, read-only; still nothing written
    host.chooseFree();
    check(flag(host.item("priceModeFreeButton"), "primary") && flag(host.item("priceModeExplanation"), "visible"), "N1: Free is chosen and explained");
    check(textOf(host.item("priceModeExplanation")).contains("hardware and electricity"), "N1: the explanation names hardware and electricity");
    checkTenZeros(host, "N1 Free chosen");
    check(changed == 0 && host.snapshotOf(id).value("priceMode").toString() == "rates_entered"
              && host.snapshotOf(id).value("inputPriceMicros").toULongLong() == 3'000'000,
        "N1: choosing a mode wrote nothing");

    // Save: ONE user operation, one notification, the stored declaration, the label in the details panel
    host.save();
    until("Save closes the form", [&] { return !flag(host.dialog(), "opened"); });
    check(changed == 2, "N1: the operation made two writes and two catalogChanged (" + std::to_string(changed) + ")");
    until("the snapshot says free", [&] { return host.snapshotOf(id).value("priceMode").toString() == "free"; });
    check(host.snapshotOf(id).value("priceModeLabel").toString() == "Free (declared by you)" && host.snapshotOf(id).value("inputPriceMicros").toULongLong() == 0
              && host.snapshotOf(id).value("outputPriceMicros").toULongLong() == 0,
        "N1: Free with zero rates");
    check(host.rowPriceText(id) == "Free (declared by you)", "N1: the details panel says Free, not a warning with zeros (" + host.rowPriceText(id).toStdString() + ")");
    check(host.notification() == "Free (declared by you) saved", "N1: exactly one notification for the whole operation");

    // reopen: the saved state is Free and the ten rates are locked zeros
    host.openPricing(id);
    check(textOf(host.item("priceStoredStateText")) == "Saved state: Free (declared by you)", "N1: the saved state is Free");
    check(flag(host.item("priceModeFreeButton"), "primary"), "N1: a Free model opens in the Free mode");
    checkTenZeros(host, "N1 reopened Free");
    // Use rates: the fields are editable again, the text says what Save will do, and nothing is written yet
    changed = 0;
    host.chooseRates();
    check(flag(host.item("priceModeRatesButton"), "primary") && textOf(host.item("priceModeExplanation")).contains("removes the Free declaration first"),
        "N1: the effect of Save is explained before it");
    checkRatesEditable(host, "N1 Use rates");
    host.typeRate("inputPriceField", "4.5");
    host.typeRate("outputPriceField", "9");
    check(changed == 0 && host.snapshotOf(id).value("priceMode").toString() == "free", "N1: nothing is written before Save");
    host.save();
    until("Save closes the form again", [&] { return !flag(host.dialog(), "opened"); });
    check(changed == 2, "N1: the revoke and the rates are two writes");
    until("the snapshot says rates", [&] { return host.snapshotOf(id).value("priceMode").toString() == "rates_entered"; });
    check(host.snapshotOf(id).value("inputPriceMicros").toULongLong() == 4'500'000 && host.snapshotOf(id).value("outputPriceMicros").toULongLong() == 9'000'000,
        "N1: the exact rates");
    check(host.rowPriceText(id) == "$4.50 / $9.00", "N1: the row shows the new rates (" + host.rowPriceText(id).toStdString() + ")");
    check(host.notification() == "Rates saved; the Free declaration was removed", "N1: one notification");
    check(catalog.lastError().isEmpty(), "N1: no error remained");
}

// ---- N2: the ordered writes of every sequence, failures and the next explicit Save ------------------------------------------------------------
void commandTraces(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge)
{
    stage("N2 traces");
    PriceCatalog catalog;
    const std::string m1 = catalog.addModel("m1", "Rated one", 2'000'000, 0);
    const std::string m2 = catalog.addModel("m2", "Unset two");
    PageHost host(engine, hostWindow, colors, catalog.controller.get(), &bridge, 900, 760);
    host.waitForModels(2);

    // open, change the mode back and forth, Cancel: no write at all
    host.openPricing(m1);
    host.chooseFree();
    host.chooseRates();
    host.chooseFree();
    check(flag(host.item("priceModeFreeButton"), "primary"), "N2: Free is chosen locally");
    host.closeForm();
    checkWrites(catalog, {}, "N2: open, mode changes and Cancel");
    check(catalog.mode(m1) == "rates_entered" && catalog.stored(m1).inputPriceMicrosPerMillionTokens == 2'000'000, "N2: the model is as it was");
    host.openPricing(m1);
    check(host.fieldText("inputPriceField") == "2" && !flag(host.item("inputPriceField"), "locked"), "N2: a new open starts from the saved state, not from the abandoned choice");
    host.closeForm();

    // rates -> Free: the pricing write with ten zeros, THEN the declaration
    host.openPricing(m1);
    host.chooseFree();
    host.save();
    until("Free closes the form", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"update", "declare:free"}, "N2: rates -> Free");
    check(catalog.models.writeIds == std::vector<std::string> {m1, m1}, "N2: both writes named the model of the form");
    check(catalog.mode(m1) == "free" && catalog.stored(m1).inputPriceMicrosPerMillionTokens == 0, "N2: free, zero rates");

    // Free -> rates: the declaration is removed FIRST, THEN the rates are written
    catalog.clearWrites();
    host.openPricing(m1);
    host.chooseRates();
    host.typeRate("inputPriceField", "5");
    host.typeRate("outputPriceField", "6");
    host.save();
    until("rates close the form", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"declare:unspecified", "update"}, "N2: Free -> rates");
    check(catalog.mode(m1) == "rates_entered" && catalog.stored(m1).inputPriceMicrosPerMillionTokens == 5'000'000, "N2: the exact rates, no declaration");

    // the ordinary rates save of a model that is not Free is one write and no declaration
    catalog.clearWrites();
    host.openPricing(m1);
    host.typeRate("inputPriceField", "6");
    host.save();
    until("a rates save closes the form", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"update"}, "N2: the legacy rates path");
    check(host.notification() == "Model pricing updated", "N2: the legacy notification");

    stage("N2 failed first step, grant");
    // a failed FIRST step of Free: no declaration is written, the form stays open, one Save is one attempt
    catalog.clearWrites();
    catalog.models.updateFailure = ai::common::Error {"model.boom", "<b>boom</b> & more"};
    host.openPricing(m2);
    host.chooseFree();
    host.save();
    settle(30);
    checkWrites(catalog, {"update"}, "N2: grant, first step refused");
    check(flag(host.dialog(), "opened") && host.dialog()->property("errorText").toString() == "The Free declaration was not changed. <b>boom</b> & more",
        "N2: the form stays open with the honest text");
    check(textOf(host.item("pricingErrorText")) == "The Free declaration was not changed. <b>boom</b> & more", "N2: the error is shown");
    check(catalog.mode(m2) == "unknown", "N2: the model is still without a price");
    check(host.dialog()->property("priceMode").toString() == "free", "N2: the owner's local choice is kept");
    host.save();
    settle(30);
    checkWrites(catalog, {"update", "update"}, "N2: a second explicit Save is one more attempt, and nothing happens by itself");
    catalog.models.updateFailure.reset();
    host.save();
    until("the next Save completes and closes", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"update", "update", "update", "declare:free"}, "N2: the next explicit Save");
    check(catalog.mode(m2) == "free", "N2: free");

    stage("N2 failed first step, revoke");
    // a failed FIRST step of Free -> rates: the rates are NOT written over the active Free
    catalog.clearWrites();
    catalog.models.declarationFailure = ai::common::Error {"persistence.write_failed", "SECRET-DETAIL"};
    host.openPricing(m2);
    host.chooseRates();
    host.typeRate("inputPriceField", "1");
    host.save();
    settle(30);
    checkWrites(catalog, {"declare:unspecified"}, "N2: revoke refused, the rates are not written");
    check(flag(host.dialog(), "opened") && host.dialog()->property("errorText").toString()
              == "Switching to rates stopped at the first step. The catalog storage is not available. Try again later.",
        "N2: the stopped sequence is named, with a fixed storage text");
    check(!host.dialog()->property("errorText").toString().contains("SECRET"), "N2: nothing of the repository text");
    check(catalog.mode(m2) == "free" && catalog.stored(m2).inputPriceMicrosPerMillionTokens == 0, "N2: still Free, no rate over it");
    check(host.fieldText("inputPriceField") == "1", "N2: what the owner typed is still there");
    catalog.models.declarationFailure.reset();
    host.save();
    until("the retry by the owner completes", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"declare:unspecified", "declare:unspecified", "update"}, "N2: the explicit next Save");
    check(catalog.mode(m2) == "rates_entered" && catalog.stored(m2).inputPriceMicrosPerMillionTokens == 1'000'000, "N2: rates");

    stage("N2 failed second step, grant");
    const std::string m3 = catalog.addModel("m3", "Unset three");
    catalog.clearWrites();
    catalog.models.declarationFailure = ai::common::Error {"weird.thing", "DETAIL"};
    host.openPricing(m3);
    host.chooseFree();
    host.clearNotification();
    host.save();
    settle(30);
    checkWrites(catalog, {"update", "declare:free"}, "N2: grant, second step refused");
    check(flag(host.dialog(), "opened") && host.dialog()->property("errorText").toString()
              == "Zero rates were saved, but Free is not confirmed. Could not save the price declaration.",
        "N2: the partial state is told as it is");
    check(host.notification().isEmpty(), "N2: no success notification (" + host.notification().toStdString() + ")");
    check(catalog.mode(m3) == "unknown", "N2: between the steps the model is 'price not set', not free");
    check(flag(host.item("savePricingButton"), "enabled"), "N2: the state is confirmed, Save stays available");
    settle(30);
    checkWrites(catalog, {"update", "declare:free"}, "N2: no automatic retry");
    catalog.models.declarationFailure.reset();
    host.save();
    until("the next Save completes", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"update", "declare:free", "update", "declare:free"}, "N2: the next explicit Save repeats both steps");
    check(catalog.mode(m3) == "free", "N2: free");

    stage("N2 failed second step, revoke");
    // the declaration was removed and the rates were refused: the next Save is decided by the RE-READ state, not by the state at open time
    catalog.clearWrites();
    catalog.models.updateFailure = ai::common::Error {"model.boom", "pricing refused"};
    host.openPricing(m3);
    host.chooseRates();
    host.typeRate("inputPriceField", "7");
    host.save();
    settle(30);
    checkWrites(catalog, {"declare:unspecified", "update"}, "N2: revoke done, the rates refused");
    check(flag(host.dialog(), "opened") && host.dialog()->property("errorText").toString() == "Free declaration removed. pricing refused",
        "N2: 'Free declaration removed' and the concrete result");
    check(catalog.mode(m3) == "unknown" && !flag(host.dialog(), "storedFree"), "N2: the re-read state is 'price not set'");
    check(textOf(host.item("priceStoredStateText")) == "Saved state: Price not set", "N2: the form shows the re-read state");
    catalog.models.updateFailure.reset();
    host.save();
    until("the next Save completes", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"declare:unspecified", "update", "update"}, "N2: the next Save is ONE pricing write (the model is no longer Free)");
    check(catalog.mode(m3) == "rates_entered" && catalog.stored(m3).inputPriceMicrosPerMillionTokens == 7'000'000, "N2: the rates");

    stage("N2 reload failed, grant first step");
    // the first write happened and the reload did not: nothing looks fresh, nothing continues until an explicit reload
    const std::string m4 = catalog.addModel("m4", "Unset four");
    catalog.clearWrites();
    catalog.models.listFailureAfterUpdate = ai::common::Error {"persistence.read_failed", "SECRET-DETAIL"};
    host.openPricing(m4);
    host.chooseFree();
    host.save();
    settle(30);
    checkWrites(catalog, {"update"}, "N2: the reload failed after the first step, the second step did not run");
    check(flag(host.dialog(), "opened") && host.dialog()->property("errorText").toString()
              == "The Free declaration was not changed. Saved, but the state was not re-read; reload before continuing.",
        "N2: honest: saved, not re-read");
    check(!flag(host.dialog(), "stateAvailable") && !flag(host.item("savePricingButton"), "enabled") && flag(host.item("priceReloadButton"), "visible"),
        "N2: Save is blocked and the reload is offered");
    check(textOf(host.item("priceStoredStateText")) == "Saved state: Price state unavailable", "N2: the form does not show an old state");
    check(host.rowPriceText(m4) == "Price state unavailable", "N2: the details row does not show an old state");
    host.save();
    settle(20);
    checkWrites(catalog, {"update"}, "N2: a blocked Save writes nothing");
    // the page method itself refuses too (a hook: the control above is disabled)
    check(QMetaObject::invokeMethod(host.page(), "savePriceOperation", Q_ARG(QVariant, QVariant(QString::fromStdString(m4))), Q_ARG(QVariant, QVariant(true)),
              Q_ARG(QVariant, QVariant(QStringLiteral("0"))), Q_ARG(QVariant, QVariant(QStringLiteral("0"))), Q_ARG(QVariant, QVariant(QStringLiteral("0"))),
              Q_ARG(QVariant, QVariant(QStringLiteral("0"))), Q_ARG(QVariant, QVariant(QStringLiteral("0"))), Q_ARG(QVariant, QVariant(false)),
              Q_ARG(QVariant, QVariant(QString())), Q_ARG(QVariant, QVariant(QString())), Q_ARG(QVariant, QVariant(QString())),
              Q_ARG(QVariant, QVariant(QString())), Q_ARG(QVariant, QVariant(QString())), Q_ARG(QVariant, QVariant(QString()))),
        "the page command");
    checkWrites(catalog, {"update"}, "N2: the page command refuses an unconfirmed state before any write");
    check(host.dialog()->property("errorText").toString() == "The saved price state could not be confirmed. Reload it before saving.", "N2: its text");
    catalog.models.listFailureAfterUpdate.reset();
    catalog.models.listFailure.reset();
    host.tap(host.item("priceReloadButton"));
    until("the reload confirms the state", [&] { return flag(host.dialog(), "stateAvailable"); });
    checkWrites(catalog, {"update"}, "N2: the reload wrote nothing");
    check(host.dialog()->property("errorText").toString().isEmpty() && flag(host.item("savePricingButton"), "enabled"), "N2: the error is gone, Save is back");
    check(textOf(host.item("priceStoredStateText")) == "Saved state: Price not set", "N2: the real state after the reload");
    host.save();
    until("the next Save completes", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"update", "update", "declare:free"}, "N2: after the reload the sequence runs from the start");
    check(catalog.mode(m4) == "free", "N2: free");

    stage("N2 reload failed, grant second step");
    const std::string m5 = catalog.addModel("m5", "Unset five");
    catalog.clearWrites();
    catalog.models.listFailureAfterDeclaration = ai::common::Error {"persistence.read_failed", "SECRET-DETAIL"};
    host.openPricing(m5);
    host.chooseFree();
    host.clearNotification();
    host.save();
    settle(30);
    checkWrites(catalog, {"update", "declare:free"}, "N2: the reload failed after the declaration");
    check(flag(host.dialog(), "opened") && host.dialog()->property("errorText").toString()
              == "Zero rates were saved, but Free is not confirmed. Saved, but the state was not re-read; reload before continuing.",
        "N2: the text does not claim that Free was not written");
    check(catalog.stored(m5).priceDeclaration == app::ModelPriceDeclaration::ExplicitFree, "N2: Free IS stored");
    check(host.rowPriceText(m5) == "Price state unavailable" && !flag(host.dialog(), "stateAvailable"), "N2: the old state is not shown as fresh, and not as Free either");
    check(host.notification().isEmpty(), "N2: no success notification (" + host.notification().toStdString() + ")");
    catalog.models.listFailureAfterDeclaration.reset();
    catalog.models.listFailure.reset();
    host.tap(host.item("priceReloadButton"));
    until("the reload confirms Free", [&] { return flag(host.dialog(), "stateAvailable"); });
    check(host.rowPriceText(m5) == "Free (declared by you)" && textOf(host.item("priceStoredStateText")) == "Saved state: Free (declared by you)", "N2: the real state is Free");
    checkWrites(catalog, {"update", "declare:free"}, "N2: the reload wrote nothing");
    // Free -> Free: the declaration is neither removed nor written again
    host.save();
    until("Free -> Free completes", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"update", "declare:free", "update"}, "N2: Free in Free mode is ONE pricing write and no declaration write");
    check(catalog.mode(m5) == "free" && host.notification() == "Model pricing updated", "N2: still Free");

    stage("N2 reload failed, revoke");
    catalog.clearWrites();
    catalog.models.listFailureAfterDeclaration = ai::common::Error {"persistence.read_failed", "x"};
    host.openPricing(m5);
    host.chooseRates();
    host.typeRate("inputPriceField", "3");
    host.save();
    settle(30);
    checkWrites(catalog, {"declare:unspecified"}, "N2: the reload failed after the revoke: the rates are not written");
    check(host.dialog()->property("errorText").toString() == "Switching to rates stopped at the first step. Saved, but the state was not re-read; reload before continuing.",
        "N2: honest text for an unconfirmed revoke");
    check(catalog.stored(m5).priceDeclaration == app::ModelPriceDeclaration::Unspecified && host.rowPriceText(m5) == "Price state unavailable",
        "N2: the revoke IS stored and the old Free is not shown");
    catalog.models.listFailureAfterDeclaration.reset();
    catalog.models.listFailure.reset();
    host.tap(host.item("priceReloadButton"));
    until("the reload confirms", [&] { return flag(host.dialog(), "stateAvailable"); });
    host.save();
    until("the next Save completes", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"declare:unspecified", "update"}, "N2: after the reload the model is not Free: ONE pricing write");
    check(catalog.mode(m5) == "rates_entered" && catalog.stored(m5).inputPriceMicrosPerMillionTokens == 3'000'000, "N2: the rates");
    check(!flag(host.page(), "agentAdmissionAvailable"), "N2: every price command ran with the permission flag off");
}

// ---- N3: the form stays on ITS model ---------------------------------------------------------------------------------------------------------
void pinnedModel(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge)
{
    stage("N3 pinned model");
    PriceCatalog catalog;
    const std::string p = catalog.addModel("twin-a", "Twin");
    const std::string q = catalog.addModel("twin-b", "Twin");
    PageHost host(engine, hostWindow, colors, catalog.controller.get(), &bridge, 900, 760);
    host.waitForModels(2);

    host.openPricing(q);
    // a reload underneath, and a change of another model underneath: the form keeps ITS model
    catalog.controller->refresh();
    mustVoid(catalog.service.setModelPriceDeclaration(p, app::ModelPriceDeclaration::ExplicitFree), "the other model becomes free underneath");
    catalog.controller->refresh();
    catalog.clearWrites();
    settle(20);
    check(host.dialog()->property("modelId").toString().toStdString() == q, "N3: still pinned to the second model");
    check(textOf(host.item("priceStoredStateText")) == "Saved state: Price not set", "N3: its own saved state, not the other model's");
    host.chooseFree();
    host.save();
    until("the save closes the form", [&] { return !flag(host.dialog(), "opened"); });
    checkWrites(catalog, {"update", "declare:free"}, "N3: the sequence");
    check(catalog.models.writeIds == std::vector<std::string> {q, q}, "N3: every write named the pinned model, never the one with the same name");
    check(catalog.mode(q) == "free" && catalog.mode(p) == "free", "N3: both are free, each by its own command");

    // the model disappears underneath: the form cannot save, and nothing is written for any other model
    catalog.clearWrites();
    host.openPricing(q);
    host.chooseRates();
    host.typeRate("inputPriceField", "8");
    mustVoid(catalog.service.deleteModel(q), "the model is deleted underneath");
    catalog.controller->refresh();
    settle(30);
    check(flag(host.dialog(), "opened") && host.dialog()->property("modelId").toString().toStdString() == q, "N3: the form still holds the id it was opened for");
    check(!flag(host.dialog(), "stateAvailable") && !flag(host.item("savePricingButton"), "enabled"), "N3: the vanished model cannot be saved");
    check(QMetaObject::invokeMethod(host.page(), "savePriceOperation", Q_ARG(QVariant, QVariant(QString::fromStdString(q))), Q_ARG(QVariant, QVariant(false)),
              Q_ARG(QVariant, QVariant(QStringLiteral("8"))), Q_ARG(QVariant, QVariant(QStringLiteral("0"))), Q_ARG(QVariant, QVariant(QStringLiteral("0"))),
              Q_ARG(QVariant, QVariant(QStringLiteral("0"))), Q_ARG(QVariant, QVariant(QStringLiteral("0"))), Q_ARG(QVariant, QVariant(false)),
              Q_ARG(QVariant, QVariant(QString())), Q_ARG(QVariant, QVariant(QString())), Q_ARG(QVariant, QVariant(QString())),
              Q_ARG(QVariant, QVariant(QString())), Q_ARG(QVariant, QVariant(QString())), Q_ARG(QVariant, QVariant(QString()))),
        "the page command");
    checkWrites(catalog, {}, "N3: no repository write for any model");
    check(host.dialog()->property("errorText").toString() == "This model is no longer in the catalog. Close the form and reload.", "N3: the text");
    check(catalog.mode(p) == "free" && catalog.stored(p).inputPriceMicrosPerMillionTokens == 0, "N3: the other model is untouched");
    host.closeForm();
}

// ---- N4: external text is plain text -----------------------------------------------------------------------------------------------------------
void plainText(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge)
{
    stage("N4 plain text");
    const char* name = "<b>Bold</b> & <img src=\"file:///x.png\"> &amp; <i>name</i>";
    PriceCatalog catalog;
    const std::string id = catalog.addModel("plain", name);
    PageHost host(engine, hostWindow, colors, catalog.controller.get(), &bridge, 900, 760);
    host.waitForModels(1);
    catalog.models.updateFailure = ai::common::Error {"model.boom", "<b>refused</b> & <a href=\"https://example.invalid\">link</a> &amp; more"};
    host.openPricing(id);
    host.chooseFree();
    host.save();
    settle(30);
    const std::string error = "The Free declaration was not changed. <b>refused</b> & <a href=\"https://example.invalid\">link</a> &amp; more";
    check(textOf(host.item("pricingErrorText")).toStdString() == error, "N4: the error text is exactly the text, not parsed");
    check(textOf(host.item("pricingModelNameText")).toStdString() == name, "N4: the model name is exactly the text");
    check(host.item("pricingErrorText")->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), "N4: the error is a plain text");
    check(host.item("pricingModelNameText")->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), "N4: the dialog's model name is a plain text");
    check(host.item("priceStoredStateText")->property("textFormat").toInt() == static_cast<int>(Qt::PlainText)
              && host.item("priceModeExplanation")->property("textFormat").toInt() == static_cast<int>(Qt::PlainText),
        "N4: the state and the explanation are plain texts");
    check(host.rowChild(id, "modelNameText")->property("textFormat").toInt() == static_cast<int>(Qt::PlainText)
              && textOf(host.rowChild(id, "modelNameText")).toStdString() == name,
        "N4: the row's model name is a plain text");
    check(host.rowChild(id, "modelPriceText")->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), "N4: the row's price is a plain text");
    // no image or link item exists in the form because of that text
    std::vector<QQuickItem*> images;
    collectIf(host.dialog()->property("contentItem").value<QQuickItem*>(), [](QQuickItem* candidate) {
        return QString::fromLatin1(candidate->metaObject()->className()).startsWith(QStringLiteral("QQuickImage"));
    }, images);
    check(images.empty(), "N4: no image item was created from the text");
    catalog.models.updateFailure.reset();
    host.closeForm();
}

// ---- N5: 900x760 and 800x600 ---------------------------------------------------------------------------------------------------------------------
void geometry(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge, int width, int height)
{
    stage("N5 geometry");
    PriceCatalog catalog;
    const std::string id = catalog.addModel("long-model", "A very long <b>bold</b> & model name that keeps going & going & going so that it can never fit one line");
    // a model with a long-context tier: every one of the ten rate fields exists in the form
    app::UpdateModelRequest request;
    request.id = id;
    request.apiModelId = "long-model";
    request.displayName = catalog.stored(id).displayName;
    request.contextWindowTokens = 32768;
    request.maxOutputTokens = 4096;
    request.inputPriceMicrosPerMillionTokens = 1'000'000;
    request.longContextPricing = app::LongContextPricing {8000, 2'000'000, 3'000'000, 1'000'000, 100'000, 0};
    mustVoid(catalog.service.updateModel(request), "a tier");
    catalog.controller->refresh();
    PageHost host(engine, hostWindow, colors, catalog.controller.get(), &bridge, width, height);
    host.waitForModels(1);
    host.openPricing(id);
    check(flag(host.item("longContextCheck"), "checked"), "N5: the tier is on, so all ten rate fields are in the form");
    host.closeForm();
    catalog.models.updateFailure = ai::common::Error {"model.boom", "A long refusal text that has to wrap inside the form without being cut at the side: nothing of it may leave the window <b>at all</b>."};
    host.openPricing(id);
    host.chooseFree();
    host.save();
    settle(30);
    check(flag(host.dialog(), "opened") && !textOf(host.item("pricingErrorText")).isEmpty(), "N5: an error is on show");

    const QRectF windowRect = host.windowRect();
    auto* background = host.dialog()->property("background").value<QQuickItem*>();
    check(background != nullptr && inside(background, windowRect), "N5: the whole form is inside the window");
    auto* content = host.dialog()->property("contentItem").value<QQuickItem*>();
    check(content != nullptr, "N5: the form has a scroll area");
    const QRectF contentRect = sceneRectOf(content);
    check(inside(content, windowRect), "N5: the scroll area is inside the window");
    std::vector<const char*> reachable = {"priceStoredStateText", "priceModeRatesButton", "priceModeFreeButton", "priceModeExplanation", "pricingErrorText",
        "savePricingButton", "cancelPricingButton", "longContextThresholdField"};
    for (const char* field : kRateFields) reachable.push_back(field);
    for (const char* name : reachable) {
        QObject* object = host.item(name);
        revealInFlickables(qobject_cast<QQuickItem*>(object));
        check(inside(object, windowRect), std::string("N5: ") + name + " is inside the window after an ordinary scroll");
        const QRectF rect = sceneRectOf(object);
        check(rect.left() >= contentRect.left() - 0.5 && rect.right() <= contentRect.right() + 0.5,
            std::string("N5: ") + name + " is not cut at the side of the form");
    }
    for (const char* name : {"priceStoredStateText", "priceModeExplanation", "pricingErrorText"}) {
        revealInFlickables(qobject_cast<QQuickItem*>(host.item(name)));
        checkTextFits(host.item(name), std::string("N5: ") + name);
    }
    // the details row: the Free label fits its column, so nothing is elided or cut
    catalog.models.updateFailure.reset();
    host.closeForm();
    const std::string freeId = catalog.addModel("free-row", "Free row");
    catalog.declareFreeUnderneath(freeId);
    until("the Free row is in the snapshot", [&] { return host.snapshotOf(freeId).value("priceMode").toString() == "free"; });
    check(host.rowPriceText(freeId) == "Free (declared by you)", "N5: the row says Free");
    revealInFlickables(qobject_cast<QQuickItem*>(host.rowChild(freeId, "modelPriceText")));
    checkTextFits(host.rowChild(freeId, "modelPriceText"), "N5: the Free label of the details row");
}

// ---- N6 (L9-1): the create form saves the Max output the user typed, and a model without a price says so ---------------------------------------
std::optional<app::Model> storedByApiId(const PriceCatalog& catalog, const std::string& apiModelId)
{
    const auto all = must(catalog.models.inner.listAll(), "list the stored models");
    for (const app::Model& model : all) {
        if (model.apiModelId == apiModelId) return model;
    }
    return std::nullopt;
}

std::size_t storedCount(const PriceCatalog& catalog)
{
    return must(catalog.models.inner.listAll(), "count the stored models").size();
}

void addModelAndPriceNotSet(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& bridge)
{
    stage("N6 add model, Max output and price-not-set row");
    PriceCatalog catalog;
    PageHost host(engine, hostWindow, colors, catalog.controller.get(), &bridge, 900, 760);
    check(storedCount(catalog) == 0, "N6: the catalog starts empty");

    // the field values the form is created with are what Save sends: nothing typed -> the default the form shows
    host.openCreate(catalog.providerId);
    check(host.formText("modelMaxOutputField") == QStringLiteral("4096"), "N6: the create form offers 4096 (" + host.formText("modelMaxOutputField").toStdString() + ")");
    host.closeCreate();
    check(storedCount(catalog) == 0 && catalog.catalogChanged == 0, "N6: opening and Cancel create nothing");

    // 1) a typed cap, saved through the real Add control
    host.openCreate(catalog.providerId);
    host.typeForm("modelIdField", "cap-a");
    host.typeForm("modelNameField", "Cap A");
    host.typeForm("modelMaxOutputField", "16384");
    host.clearNotification();
    host.saveCreate();
    until("the first model is stored", [&] { return storedByApiId(catalog, "cap-a").has_value(); });
    const app::Model capA = *storedByApiId(catalog, "cap-a");
    check(capA.maxOutputTokens == 16384, "N6: the typed 16384 is stored, not 4096 (" + std::to_string(capA.maxOutputTokens) + ")");
    check(capA.displayName == "Cap A" && capA.providerId == catalog.providerId, "N6: the model is the one that was typed");
    check(capA.inputPriceMicrosPerMillionTokens == 0 && capA.outputPriceMicrosPerMillionTokens == 0
              && capA.priceDeclaration == app::ModelPriceDeclaration::Unspecified,
        "N6: no rate and no Free declaration were written");
    check(host.notification() == "Custom model added", "N6: one success notification (" + host.notification().toStdString() + ")");
    until("the model is in the page snapshot", [&] { return !host.snapshotOf(capA.id).isEmpty(); });
    check(host.snapshotOf(capA.id).value("maxOutputTokens").toULongLong() == 16384, "N6: the snapshot carries the stored cap");

    // 2) another value: it is the typed value again, not a constant
    host.openCreate(catalog.providerId);
    host.typeForm("modelIdField", "cap-b");
    host.typeForm("modelNameField", "Cap B");
    host.typeForm("modelMaxOutputField", "24576");
    host.saveCreate();
    until("the second model is stored", [&] { return storedByApiId(catalog, "cap-b").has_value(); });
    check(storedByApiId(catalog, "cap-b")->maxOutputTokens == 24576, "N6: the second typed cap 24576 is stored");
    check(storedByApiId(catalog, "cap-a")->maxOutputTokens == 16384, "N6: the first model is untouched");

    // 3) the untouched default: what the form showed is what is stored
    host.openCreate(catalog.providerId);
    host.typeForm("modelIdField", "cap-default");
    host.typeForm("modelNameField", "Cap default");
    host.saveCreate();
    until("the default-cap model is stored", [&] { return storedByApiId(catalog, "cap-default").has_value(); });
    check(storedByApiId(catalog, "cap-default")->maxOutputTokens == 4096, "N6: an untouched field stores the 4096 the form showed");

    // 4) an invalid cap creates nothing and says why; the owner then recovers with a valid value
    const std::size_t before = storedCount(catalog);
    const int changedBefore = catalog.catalogChanged;
    for (const char* bad : {"", "0", "-5", "abc"}) {
        host.openCreate(catalog.providerId);
        host.typeForm("modelIdField", "cap-bad");
        host.typeForm("modelNameField", "Cap bad");
        host.typeForm("modelMaxOutputField", bad);
        host.clearNotification();
        host.saveCreate();
        settle(30);
        check(host.notification() == "Enter a valid max output token count.", std::string("N6: the refusal text for '") + bad + "' (" + host.notification().toStdString() + ")");
        check(storedCount(catalog) == before && !storedByApiId(catalog, "cap-bad").has_value(), std::string("N6: '") + bad + "' created nothing");
    }
    check(catalog.catalogChanged == changedBefore, "N6: a refused Add changed nothing in the catalog");
    host.openCreate(catalog.providerId);
    host.typeForm("modelIdField", "cap-bad");
    host.typeForm("modelNameField", "Cap bad");
    host.typeForm("modelMaxOutputField", "8192");
    host.clearNotification();
    host.saveCreate();
    until("the recovery model is stored", [&] { return storedByApiId(catalog, "cap-bad").has_value(); });
    check(storedByApiId(catalog, "cap-bad")->maxOutputTokens == 8192 && host.notification() == "Custom model added", "N6: the next valid Add succeeds");

    // 5) the stable six-parameter command keeps its explicit compatibility default
    check(QMetaObject::invokeMethod(host.page(), "addModel", Q_ARG(QVariant, QVariant(QString::fromStdString(catalog.providerId))),
              Q_ARG(QVariant, QVariant(QStringLiteral("compat"))), Q_ARG(QVariant, QVariant(QStringLiteral("Compat"))),
              Q_ARG(QVariant, QVariant(QStringLiteral("32K"))), Q_ARG(QVariant, QVariant(QStringLiteral("0"))), Q_ARG(QVariant, QVariant(QStringLiteral("0")))),
        "addModel");
    until("the compatibility model is stored", [&] { return storedByApiId(catalog, "compat").has_value(); });
    check(storedByApiId(catalog, "compat")->maxOutputTokens == 4096, "N6: the six-parameter command still creates with 4096");

    // 6) Edit is not regressed: the cap, the name and the price declaration
    host.waitForModels(storedCount(catalog));
    check(QMetaObject::invokeMethod(host.modelDialog(), "openForEdit", Q_ARG(QVariant, QVariant(host.snapshotOf(capA.id)))), "openForEdit");
    until("the edit form is open", [&] { return flag(host.modelDialog(), "opened"); });
    settle(20);
    check(host.formText("modelMaxOutputField") == QStringLiteral("16384"), "N6: the edit form shows the stored cap");
    host.typeForm("modelMaxOutputField", "20000");
    host.saveCreate();
    until("the edit is stored", [&] { return storedByApiId(catalog, "cap-a")->maxOutputTokens == 20000; });
    check(storedByApiId(catalog, "cap-a")->displayName == "Cap A" && storedByApiId(catalog, "cap-a")->priceDeclaration == app::ModelPriceDeclaration::Unspecified,
        "N6: Edit kept the name and the price declaration");

    // 7) the details row: a model without a price says so, in the text and in the accessible name
    const std::string unsetId = capA.id;
    host.waitForModels(storedCount(catalog));
    settle(20);
    check(catalog.mode(unsetId) == "unknown", "N6: the Backend mode of the created model is unknown");
    check(host.rowPriceText(unsetId) == "Price not set", "N6: the row says 'Price not set', not zeros (" + host.rowPriceText(unsetId).toStdString() + ")");
    {
        QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(host.rowChild(unsetId, "modelPriceText"));
        check(accessible != nullptr, "N6: the price text has an accessible interface");
        check(accessible->text(QAccessible::Name) == QStringLiteral("Price not set"),
            "N6: the accessible name is the same (" + accessible->text(QAccessible::Name).toStdString() + ")");
    }

    // rates entered: the numbers stay (a flat rate, a cache-only rate, a long-context-only rate)
    const std::string rated = catalog.addModel("rated", "Rated", 1'000'000, 2'000'000);
    check(catalog.mode(rated) == "rates_entered", "N6: a flat-rate model is rates_entered");
    until("the rated row exists", [&] { return !host.snapshotOf(rated).isEmpty(); });
    settle(20);
    check(host.rowPriceText(rated) == "$1.00 / $2.00", "N6: the rated row keeps the numbers (" + host.rowPriceText(rated).toStdString() + ")");

    app::CreateModelRequest cacheOnly;
    cacheOnly.providerId = catalog.providerId;
    cacheOnly.apiModelId = "cache-only";
    cacheOnly.displayName = "Cache only";
    cacheOnly.contextWindowTokens = 32768;
    cacheOnly.maxOutputTokens = 4096;
    cacheOnly.cacheReadPriceMicrosPerMillionTokens = 500'000;
    const std::string cacheId = must(catalog.service.createModel(cacheOnly), "cache-only model");
    app::CreateModelRequest tierOnly = cacheOnly;
    tierOnly.apiModelId = "tier-only";
    tierOnly.displayName = "Tier only";
    tierOnly.cacheReadPriceMicrosPerMillionTokens = 0;
    tierOnly.longContextPricing.thresholdInputTokens = 16'384;
    tierOnly.longContextPricing.inputPriceMicrosPerMillionTokens = 3'000'000;
    const std::string tierId = must(catalog.service.createModel(tierOnly), "tier-only model");
    catalog.controller->refresh();
    for (const std::string& id : {cacheId, tierId}) {
        until("the row exists", [&] { return !host.snapshotOf(id).isEmpty(); });
        settle(20);
        check(catalog.mode(id) == "rates_entered", "N6: a model with only a cache or long-context rate is rates_entered");
        check(host.rowPriceText(id) != "Price not set" && host.rowPriceText(id).contains(" / "), "N6: its row keeps the numeric text (" + host.rowPriceText(id).toStdString() + ")");
    }

    // Free keeps its label
    const std::string freeId = catalog.addModel("free-one", "Free one");
    catalog.declareFreeUnderneath(freeId);
    until("the free row says Free", [&] { return host.snapshotOf(freeId).value("priceMode").toString() == "free"; });
    settle(20);
    check(host.rowPriceText(freeId) == "Free (declared by you)", "N6: the Free row keeps its label");
    // 'Price state unavailable' is asserted in N2 (m4, a failed re-read) and is not changed by this step
}

} // namespace

void runModelPriceDeclarationQmlTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors)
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

        normalPath(engine, hostWindow, colors, bridge);
        commandTraces(engine, hostWindow, colors, bridge);
        pinnedModel(engine, hostWindow, colors, bridge);
        plainText(engine, hostWindow, colors, bridge);
        geometry(engine, hostWindow, colors, bridge, 900, 760);
        geometry(engine, hostWindow, colors, bridge, 800, 600);
        addModelAndPriceNotSet(engine, hostWindow, colors, bridge);
    }
    // the bridge and the runtime are destroyed: the cleanup result is stated now, and a fault is a failure
    const bool clean = database.directory.finish();
    for (std::size_t index = faultsBefore; index < sink.count(); ++index) {
        std::fprintf(stderr, "%s fixture fault: %s\n", kTag, sink.messages()[index].c_str());
    }
    check(clean && sink.count() == faultsBefore, "the owned temporary directory was cleaned");
    std::fprintf(stderr, "%s normal path, traces, pinned model, plain text, geometry, and add-model / price-not-set scenarios passed\n", kTag);
}
