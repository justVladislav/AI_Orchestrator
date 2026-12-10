#include "LocalRequestLimitQmlTests.hpp"

#include "../test_support/OwnedTempDirectory.hpp"
#include "../test_support/QtTestSupport.hpp"

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/application/providers/LocalRequestLimit.hpp>
#include <ai/application/providers/LocalRequestLimitService.hpp>
#include <ai/http/RequestSlotRegistry.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/LocalRequestLimitController.hpp>
#include <ai/ui/ProviderCatalogController.hpp>

#include <QCoreApplication>
#include <QMetaObject>
#include <QObject>
#include <QMouseEvent>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickWindow>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

// P2-2 (design section 169.5), the real controls:
//   L1  the REAL ProvidersPage with the REAL ProviderCatalogController (in-memory) and the REAL LocalRequestLimitController over the REAL P2-1 service,
//       the REAL request registry and a counting store: the panel of a saved local provider, same-port aliases, another port / cloud / not valid address,
//       a draft that never writes and is thrown away on every change of provider or key, explicit Save / Remove / Reload
//   L2  failures under the real controller: a failed save, an unreadable store, a stored row that is not valid: the shown state is the real one, a command
//       is never repeated by the page, only the explicit Reload repairs (exactly one)
//   L3  a metadata edit keeps the draft; an address that moves to another port resets it without carrying the old number and keeps the old port's limit;
//       a saved address that moved UNDERNEATH the open page makes Save a stale-key refusal with zero writes
//   L4  a facade without the controller: the panel is hidden and nothing warns
//   L5  the production BackendBridge on a private SQLite database: one Save from the real page reaches the service, the store and the live queue, and
//       survives a recreation of the bridge
//   L6  geometry on the whole page (900x760 and 800x600) and on the standalone panel (420 and 300): every text and control inside the window and every
//       clipping viewport after an ordinary scroll, plain wrapped text, nothing truncated
// Only private data: in-memory repositories or a BackendBridge on its own temporary database. No app, no network, no owner profile.

namespace {

using namespace std::chrono_literals;
namespace app = ai::application;
namespace fs = std::filesystem;

constexpr const char* kTag = "[local-request-limits-qml]";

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
    return rect.left() >= outer.left() - 0.5 && rect.right() <= outer.right() + 0.5 && rect.top() >= outer.top() - 0.5 && rect.bottom() <= outer.bottom() + 0.5;
}

// the object lies inside the scene rectangle of EVERY ancestor that clips; a zero or negative viewport is a failure
bool insideEveryClip(QQuickItem* item)
{
    const QRectF target = sceneRectOf(item);
    for (QQuickItem* parent = item->parentItem(); parent != nullptr; parent = parent->parentItem()) {
        if (!parent->clip()) continue;
        const QRectF clip = sceneRectOf(parent);
        if (!(clip.width() > 0) || !(clip.height() > 0)) return false;
        if (!(target.left() >= clip.left() - 0.5 && target.right() <= clip.right() + 0.5 && target.top() >= clip.top() - 0.5 && target.bottom() <= clip.bottom() + 0.5)) return false;
    }
    return true;
}

void checkTextFits(QObject* text, const std::string& what)
{
    const double width = text->property("width").toDouble();
    const double height = text->property("height").toDouble();
    const bool fits = !text->property("truncated").toBool() && text->property("contentWidth").toDouble() <= width + 0.5 && text->property("contentHeight").toDouble() <= height + 0.5;
    if (!fits) {
        std::fprintf(stderr, "%s [layout] %s does not fit: width=%.1f contentWidth=%.1f height=%.1f contentHeight=%.1f text='%s'\n", kTag, what.c_str(), width,
            text->property("contentWidth").toDouble(), height, text->property("contentHeight").toDouble(), text->property("text").toString().toUtf8().constData());
    }
    check(fits, what + " fits its own box");
    check(text->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), what + " is plain text");
    check(text->property("wrapMode").toInt() != 0, what + " wraps (not NoWrap)");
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

QObject* mustChild(QObject* root, const char* name)
{
    QObject* found = root->findChild<QObject*>(QString::fromLatin1(name));
    check(found != nullptr, std::string("the object is missing: ") + name);
    return found;
}
bool flag(QObject* object, const char* name) { return object->property(name).toBool(); }
QString textOf(QObject* object) { return object->property("text").toString(); }

// the fixed sentences of the controller (literal here: nothing is built from the helper under test)
const QString kNoLimit = QStringLiteral("No additional limit.");
const QString kExplanation = QStringLiteral("Shared by models and provider entries using this local port in this app. Other ports and apps have separate limits.");
const QString kSaveFailed = QStringLiteral("The limit could not be saved. The previous limit stays in force.");
const QString kStale = QStringLiteral("The server address changed. Reload these settings before saving.");
const QString kReloadFailed = QStringLiteral("The saved limits could not be read. New local requests are held; reload saved limits to try again.");
const QString kStoredInvalid = QStringLiteral("A saved limit is not valid. Reload saved limits.");
const QString kPolicyUnavailable = QStringLiteral("The saved limits are not applied. New local requests are held. Reload saved limits.");
QString limitedText(int value) { return value == 1 ? QStringLiteral("Limit: 1 simultaneous request.") : QStringLiteral("Limit: %1 simultaneous requests.").arg(value); }

// ---- the counting store under the REAL service, the REAL registry and the REAL controller --------------------------------------------------------
class CountingStore final : public app::ILocalRequestLimitRepository {
public:
    std::map<std::string, std::uint32_t> store;
    std::atomic<bool> failList {false};
    std::atomic<bool> failListAsInvalid {false};
    std::atomic<bool> failUpsert {false};
    std::atomic<bool> failRemove {false};
    std::atomic<int> upsertCalls {0};
    std::atomic<int> removeCalls {0};

    [[nodiscard]] ai::common::Result<std::vector<app::LocalRequestLimitRecord>> listAll() const override
    {
        std::lock_guard lock(mutex_);
        if (failList.load()) return ai::common::Result<std::vector<app::LocalRequestLimitRecord>>::failure({"db.down", "SECRET-DETAIL"});
        if (failListAsInvalid.load()) return ai::common::Result<std::vector<app::LocalRequestLimitRecord>>::failure({app::kLocalLimitStoredInvalidCode, "SECRET-DETAIL"});
        std::vector<app::LocalRequestLimitRecord> rows;
        for (const auto& [key, value] : store) {
            app::LocalRequestLimitRecord row;
            row.resourceKey = key;
            row.maxConcurrent = value;
            row.updatedAt = std::chrono::system_clock::time_point(std::chrono::milliseconds(1000));
            rows.push_back(row);
        }
        return ai::common::Result<std::vector<app::LocalRequestLimitRecord>>::ok(std::move(rows));
    }
    ai::common::Result<void> upsert(const app::LocalRequestLimitRecord& item) override
    {
        std::lock_guard lock(mutex_);
        ++upsertCalls;
        if (failUpsert.load()) return ai::common::Result<void>::failure({"db.down", "SECRET-DETAIL"});
        store[item.resourceKey] = item.maxConcurrent;
        return ai::common::Result<void>::ok();
    }
    ai::common::Result<bool> remove(const std::string& key) override
    {
        std::lock_guard lock(mutex_);
        ++removeCalls;
        if (failRemove.load()) return ai::common::Result<bool>::failure({"db.down", "SECRET-DETAIL"});
        return ai::common::Result<bool>::ok(store.erase(key) > 0);
    }

private:
    mutable std::mutex mutex_;
};

struct Queue {
    ai::http::RequestSlotRegistry registry;
    std::atomic<int> published {0};
    std::atomic<int> invalidated {0};
    app::LocalRequestLimitService::PublishPolicy publish()
    {
        return [this](const app::LocalRequestLimitService::Limits& limits) {
            ++published;
            registry.publishPolicy(limits);
        };
    }
    app::LocalRequestLimitService::InvalidatePolicy invalidate()
    {
        return [this] {
            ++invalidated;
            registry.markPolicyUnavailable();
        };
    }
};

// The REAL in-memory provider repository plus the one thing a test needs and the catalog service does not offer (it has no delete command): a provider
// that is gone from every read. The page, the catalog controller and the limit controller all read the repository through the real service.
class HidingProviders final : public app::IProviderRepository {
public:
    app::InMemoryProviderRepository inner;
    std::set<std::string> hidden;

    ai::common::Result<app::Provider> insert(app::Provider provider) override { return inner.insert(std::move(provider)); }
    ai::common::Result<app::Provider> update(app::Provider provider) override { return inner.update(std::move(provider)); }
    [[nodiscard]] ai::common::Result<std::optional<app::Provider>> findById(const app::ProviderId& id) const override
    {
        if (hidden.count(id) != 0) return ai::common::Result<std::optional<app::Provider>>::ok(std::optional<app::Provider> {});
        return inner.findById(id);
    }
    [[nodiscard]] ai::common::Result<std::vector<app::Provider>> listAll() const override
    {
        auto all = inner.listAll();
        if (!all.success()) return all;
        std::vector<app::Provider> visible;
        for (const app::Provider& provider : all.value()) {
            if (hidden.count(provider.id) == 0) visible.push_back(provider);
        }
        return ai::common::Result<std::vector<app::Provider>>::ok(std::move(visible));
    }
};

// Records the value of the page's selectedProviderId at EVERY change of it (the page's own notify signal), so that a test can state that a catalog
// reset never showed another provider, not only that the final one is right.
class IdProbe final : public QObject {
    Q_OBJECT
public:
    QObject* page {nullptr};
    std::vector<QString> seen;
public slots:
    void changed() { seen.push_back(page->property("selectedProviderId").toString()); }
};

// the page's catalog (the REAL service over in-memory repositories, the REAL catalog controller) and the limit side over the SAME catalog service
struct World {
    HidingProviders providers;
    app::InMemoryModelRepository models {providers};
    app::ProviderCatalogService catalog {providers, models};
    std::unique_ptr<ProviderCatalogController> catalogController;
    CountingStore store;
    Queue queue;
    app::LocalRequestLimitService service {store, queue.publish(), queue.invalidate()};
    std::unique_ptr<LocalRequestLimitController> limits;
    std::string a, b, c, cloud, invalid;   // a: local 18080 "Same"; b: alias localhost:18080 "Alias"; c: local 18081 "Same"; cloud; a non-loopback address

    World()
    {
        a = must(catalog.createProvider({"Same", "local", "http://127.0.0.1:18080/v1", true, std::nullopt}), "provider a");
        b = must(catalog.createProvider({"Alias", "openai_compatible", "http://localhost:18080", true, std::nullopt}), "provider b");
        c = must(catalog.createProvider({"Same", "local", "http://127.0.0.1:18081/v1", true, std::nullopt}), "provider c");
        cloud = must(catalog.createProvider({"Cloud", "openai", "https://api.openai.com", true, std::nullopt}), "cloud");
        app::Provider raw;
        raw.id = "raw-invalid";
        raw.name = "Remote";
        raw.kind = "local";
        raw.baseUrl = "http://example.com:11434";
        raw.enabled = true;
        raw.createdAt = std::chrono::system_clock::time_point(std::chrono::milliseconds(1000));
        raw.updatedAt = raw.createdAt;
        must(providers.insert(raw), "a raw provider the service would refuse");
        invalid = raw.id;
        catalogController = std::make_unique<ProviderCatalogController>(catalog);
        limits = std::make_unique<LocalRequestLimitController>(service, catalog, [this](const std::string& key) { return queue.registry.snapshot(key); });
        QObject::connect(catalogController.get(), &ProviderCatalogController::catalogChanged, limits.get(), &LocalRequestLimitController::notifyCatalogChanged);
        mustVoid(service.reload(), "the startup reload");
    }
    void moveUnderneath(const std::string& id, const char* url)
    {
        const auto stored = must(catalog.findProvider(id), "find");
        check(stored.has_value(), "the provider exists");
        app::UpdateProviderRequest request;
        request.id = id;
        request.name = stored->name;
        request.kind = stored->kind;
        request.baseUrl = url;
        request.credentialReference = stored->credentialReference;
        mustVoid(catalog.updateProvider(request), "move underneath (the page is not told)");
    }
};

struct TempDatabase {
    ai::ui::test_support::OwnedTempDirectory directory {"aio-limit-qml-"};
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
    property var limitsRef
    property var bridgeRef
    width: 900
    height: 760

    // TEST-ONLY FACADE of the bridge's property names: the catalog and the limit controller are the REAL objects under test, the rest are the real objects
    // of a real bridge on its own database. It is not the BackendBridge and it never starts anything.
    QtObject {
        id: facade
        property var providerCatalog: root.catalogRef
        property var providerConnection: root.bridgeRef.providerConnection
        property var providerModels: root.bridgeRef.providerModels
        property var providerAddress: root.bridgeRef.providerAddress
        property var credentials: root.bridgeRef.credentials
        property var executionProfiles: root.bridgeRef.executionProfiles
        property var localRequestLimits: root.limitsRef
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
    PageHost(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, QObject* catalog, QObject* limits, QObject* bridge, int width, int height)
    {
        QQmlComponent component(&engine);
        component.setData(kPageHarness, QUrl(QStringLiteral("qrc:/local-request-limits/PageHarness.qml")));
        if (component.isError()) {
            for (const auto& error : component.errors()) std::fprintf(stderr, "%s %s\n", kTag, error.toString().toUtf8().constData());
        }
        check(component.isReady(), "the page harness compiles");
        QVariantMap initial;
        initial.insert(QStringLiteral("hostRef"), QVariant::fromValue(hostWindow));
        initial.insert(QStringLiteral("colorsRef"), colors);
        initial.insert(QStringLiteral("catalogRef"), QVariant::fromValue(catalog));
        initial.insert(QStringLiteral("limitsRef"), QVariant::fromValue(limits));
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
    QObject* panel() { return mustChild(root_, "localRequestLimitPanelHost"); }
    QObject* item(const char* name) { return mustChild(panel(), name); }
    QQuickWindow& window() { return window_; }
    QRectF windowRect() { return QRectF(0, 0, window_.width(), window_.height()); }

    QVariantList providers() { return page()->property("providersSnapshot").toList(); }
    // selects the provider with that id as an ordinary click on the list would (the page's own selection index), then waits for the panel to follow
    void select(const std::string& id, bool expectPanelData = true)
    {
        until("the provider is in the page snapshot", [&] {
            for (const QVariant& entry : providers()) {
                if (entry.toMap().value("providerId").toString().toStdString() == id) return true;
            }
            return false;
        });
        int index = -1;
        const QVariantList list = providers();
        for (int position = 0; position < list.size(); ++position) {
            if (list[position].toMap().value("providerId").toString().toStdString() == id) index = position;
        }
        check(index >= 0 && page()->setProperty("selectedProviderIndex", index), "select the provider " + id);
        until("the page follows the selection", [&] { return page()->property("selectedProviderId").toString().toStdString() == id; });
        // the Backend's view always names the provider it was asked about; a facade without the controller has no view at all
        if (expectPanelData) until("the limit panel follows the selection", [&] { return panel()->property("providerId").toString().toStdString() == id; });
        settle(20);
    }
    QString panelProviderId() { return panel()->property("providerId").toString(); }

    // taps the centre of the item with a real mouse press/release after an ordinary scroll brought it into view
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
    void chooseLimited() { tap(item("localLimitModeLimited")); }
    void chooseNone() { tap(item("localLimitModeNone")); }
    // one step up of the number, with a real tap on the up indicator of the spin box (as the owner does)
    void more()
    {
        QObject* up = item("localLimitSpin")->property("up").value<QObject*>();
        check(up != nullptr, "the spin box has an up button");
        QObject* indicator = up->property("indicator").value<QObject*>();
        check(indicator != nullptr, "the up button has an indicator");
        const int before = spinValue();
        tap(indicator);
        check(spinValue() == before + 1, "the number went up by one (" + std::to_string(before) + " -> " + std::to_string(spinValue()) + ")");
    }
    void save() { tap(item("localLimitSave")); }
    void reload() { tap(item("localLimitReload")); }

    QString stateText() { return textOf(item("localLimitStateText")); }
    QString errorText() { return flag(item("localLimitError"), "visible") ? textOf(item("localLimitError")) : QString(); }
    int spinValue() { return item("localLimitSpin")->property("value").toInt(); }
    bool limitedChecked() { return flag(item("localLimitModeLimited"), "checked"); }
    bool noneChecked() { return flag(item("localLimitModeNone"), "checked"); }
    bool saveEnabled() { return flag(item("localLimitSave"), "enabled"); }
    bool panelVisible() { return flag(panel(), "visible"); }
    QString notification() { return page()->property("notificationText").toString(); }
    void clearNotification() { check(page()->setProperty("notificationText", QString()), "clear the notification"); }

private:
    QQuickWindow window_;
    std::unique_ptr<QObject> owner_;
    QQuickItem* root_ {nullptr};
};

// ---- L1 -------------------------------------------------------------------------------------------------------------------------------------
void selectionDraftAndExplicitCommands(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& shell)
{
    stage("L1 selection, draft, explicit commands");
    World world;
    PageHost host(engine, hostWindow, colors, world.catalogController.get(), world.limits.get(), &shell, 900, 760);

    // a saved local provider: its own panel, the Backend's sentence, the port, the shared-port explanation; nothing written by looking
    host.select(world.a);
    check(host.panelVisible() && host.stateText() == kNoLimit, "L1: provider A shows 'No additional limit.'");
    check(textOf(host.item("localLimitPortText")) == QStringLiteral("Local port: 18080") && textOf(host.item("localLimitExplanation")) == kExplanation, "L1: the port and the explanation");
    check(host.noneChecked() && !host.limitedChecked() && !host.saveEnabled() && flag(host.item("localLimitReload"), "enabled") && !flag(host.item("localLimitSpin"), "enabled"),
        "L1: no draft, nothing to save, Reload is available, the number is locked");
    const std::string forbidden = "SECRET-DETAIL";
    check(!host.stateText().contains(QString::fromStdString(forbidden)) && !host.stateText().contains(QStringLiteral("loopback:")), "L1: no key in the text");

    // cloud: no panel at all; a non-loopback address: the panel says so and offers nothing but Reload
    host.select(world.cloud);
    check(!host.panelVisible(), "L1: a cloud provider has no limit panel");
    host.select(world.invalid);
    check(host.panelVisible() && host.stateText().contains(QStringLiteral("saved server address is not valid")) && !host.saveEnabled() && !flag(host.item("localLimitModeLimited"), "enabled")
              && !flag(host.item("localLimitModeNone"), "enabled") && flag(host.item("localLimitReload"), "enabled"),
        "L1: a saved address that is not valid gives no key and no edit");
    check(world.store.upsertCalls == 0 && world.store.removeCalls == 0, "L1: looking at providers wrote nothing");

    // the draft: choosing, counting up and showing 1 never save; another provider throws it away; the old number is never carried
    host.select(world.a);
    host.chooseLimited();
    host.more();
    host.more();
    check(host.limitedChecked() && host.spinValue() == 3 && host.saveEnabled(), "L1: a draft of 3 makes Save available");
    check(world.store.upsertCalls == 0 && world.queue.published == 1, "L1: the draft wrote and published nothing");
    host.select(world.c);
    check(host.stateText() == kNoLimit && host.noneChecked() && host.spinValue() == 1 && !host.saveEnabled(), "L1: another port starts from ITS saved state, not from the old draft");
    host.select(world.a);
    check(host.noneChecked() && !host.limitedChecked() && host.spinValue() == 1 && !host.saveEnabled(), "L1: coming back, the old draft is gone");
    check(world.store.upsertCalls == 0, "L1: switching providers wrote nothing");

    // explicit Save: ONE write, the real state is read back, the alias shows the same limit
    host.chooseLimited();
    host.more();
    host.more();
    host.clearNotification();
    host.save();
    check(world.store.upsertCalls == 1 && world.store.store.size() == 1 && world.store.store.at("loopback:18080") == 3 && world.queue.published == 2, "L1: one Save is one write and one publication");
    check(world.queue.registry.snapshot("loopback:18080").limit == 3u, "L1: the live queue holds it");
    check(host.stateText() == limitedText(3) && host.limitedChecked() && host.spinValue() == 3 && !host.saveEnabled() && host.errorText().isEmpty(), "L1: the saved state is shown, nothing left to save");
    check(host.notification() == QStringLiteral("Local request limit saved"), "L1: the notification of the success");
    host.select(world.b);
    check(host.stateText() == limitedText(3) && host.limitedChecked() && host.spinValue() == 3, "L1: an alias on the same port shows the same limit");
    host.select(world.c);
    check(host.stateText() == kNoLimit, "L1: another port is not limited");

    // 1 simultaneous request is a limit like any other, and "No additional limit" + Save is Remove (its own command)
    host.select(world.a);
    host.chooseNone();
    check(host.saveEnabled() && world.store.removeCalls == 0, "L1: choosing 'No additional limit' alone removes nothing");
    host.clearNotification();
    host.save();
    check(world.store.removeCalls == 1 && world.store.upsertCalls == 1 && world.store.store.empty(), "L1: Remove is one remove and no write of a 0");
    check(host.stateText() == kNoLimit && host.noneChecked() && !host.saveEnabled() && host.notification() == QStringLiteral("Local request limit removed"), "L1: removed");
    host.chooseLimited();
    host.save();
    check(world.store.upsertCalls == 2 && world.store.store.at("loopback:18080") == 1 && host.stateText() == limitedText(1), "L1: an explicit 1 is saved only by Save");
}

// ---- L2 -------------------------------------------------------------------------------------------------------------------------------------
void failuresUnderTheRealController(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& shell)
{
    stage("L2 failures");
    World world;
    PageHost host(engine, hostWindow, colors, world.catalogController.get(), world.limits.get(), &shell, 900, 760);
    host.select(world.a);

    // a failed save: the sentence is shown, the previous state stays, the command is not repeated by the page
    host.chooseLimited();
    world.store.failUpsert = true;
    host.clearNotification();
    host.save();
    settle(60);
    check(world.store.upsertCalls == 1, "L2: the page sent the command once and did not repeat it (" + std::to_string(world.store.upsertCalls.load()) + ")");
    check(host.notification() == kSaveFailed && host.errorText() == kSaveFailed, "L2: the failure is shown, fixed text only");
    check(host.stateText() == kNoLimit && world.queue.published == 1 && world.queue.invalidated == 0, "L2: the real state is still 'No additional limit' and the queue was not closed");
    check(host.limitedChecked() && host.saveEnabled(), "L2: the draft stays so that the owner can try again explicitly");
    world.store.failUpsert = false;
    host.save();
    check(world.store.upsertCalls == 2 && host.errorText().isEmpty() && host.stateText() == limitedText(1), "L2: the next explicit Save works and clears the error");

    // an unreadable store: unavailable, never 'No additional limit'; Reload is the only repair and it is exactly one reload
    world.store.failList = true;
    host.reload();
    check(host.errorText() == kReloadFailed && host.notification() == kReloadFailed, "L2: a failed Reload says so");
    check(world.queue.invalidated == 1 && !host.saveEnabled() && flag(host.item("localLimitReload"), "enabled"), "L2: the queue is closed, Save is off, Reload stays");
    check(host.stateText() != kNoLimit && !host.stateText().contains(QStringLiteral("No additional limit")), "L2: unavailable is not 'No additional limit'");
    // the store is healthy again, but nothing repairs the queue by itself: looking (selecting, reading again) does not reload
    world.store.failList = false;
    host.select(world.c);
    host.select(world.a);
    const int publications = world.queue.published;
    check(host.stateText() == kPolicyUnavailable && !host.saveEnabled() && world.queue.published == publications, "L2: looking again does not repair anything");
    host.reload();
    check(world.queue.published == publications + 1 && host.stateText() == limitedText(1) && host.errorText().isEmpty() && host.saveEnabled() == false, "L2: exactly one reload repaired it");

    // a stored row that is not valid is named as such, not as an unreachable server
    world.store.failListAsInvalid = true;
    world.limits->refreshViews();
    settle(30);
    check(host.stateText() == kStoredInvalid && !host.saveEnabled() && !host.stateText().contains(QStringLiteral("server")), "L2: a saved limit that is not valid");
    world.store.failListAsInvalid = false;
    world.limits->refreshViews();
    settle(30);
    check(host.stateText() == limitedText(1), "L2: read afresh, it is fine again (the service never lost sync)");
    check(world.store.removeCalls == 0, "L2: nothing was removed by any of this");
}

// ---- L3 -------------------------------------------------------------------------------------------------------------------------------------
void metadataMovesAndStaleKeys(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& shell)
{
    stage("L3 metadata, moves, stale keys over the real catalog reset");
    World world;
    mustVoid(world.service.setLimit("loopback:18080", 4), "a saved limit of 4");
    PageHost host(engine, hostWindow, colors, world.catalogController.get(), world.limits.get(), &shell, 900, 760);
    // the owner's own choice: provider A, which is NOT the first of the list (the raw provider of the fixture has the oldest creation time)
    host.select(world.a);
    check(host.page()->property("selectedProviderIndex").toInt() > 0, "L3: the chosen provider is not the first one of the list");
    check(host.stateText() == limitedText(4) && host.spinValue() == 4, "L3: the saved limit");
    const int writes = world.store.upsertCalls;
    IdProbe probe;
    probe.page = host.page();
    check(QObject::connect(host.page(), SIGNAL(selectedProviderIdChanged()), &probe, SLOT(changed())), "L3: the probe is connected");

    // an ordinary Edit of the metadata through the real catalog controller: the catalog is re-read, the list is re-created, and the page still shows
    // the SAME provider - at no moment another one. No pin, no reselection. The unsaved draft of the same key and the same saved limit stays.
    host.more();
    check(host.spinValue() == 5 && host.saveEnabled(), "L3: a draft of 5");
    check(world.catalogController->updateProvider(QString::fromStdString(world.a), QStringLiteral("Zzz renamed"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:18080/v1")),
        "L3: a metadata edit through the real catalog controller");
    until("the page shows the renamed provider", [&] { return textOf(mustChild(host.panel(), "localLimitTitle")).length() > 0 && host.page()->property("selectedProvider").toMap().value("name").toString() == QStringLiteral("Zzz renamed"); });
    settle(30);
    check(probe.seen.empty(), "L3: the rename never changed the shown provider, not even for a moment (" + std::to_string(probe.seen.size()) + " change(s))");
    check(host.page()->property("selectedProviderId").toString().toStdString() == world.a && host.panelProviderId().toStdString() == world.a, "L3: still provider A");
    check(host.spinValue() == 5 && host.limitedChecked() && host.saveEnabled() && host.stateText() == limitedText(4), "L3: the draft of the same key and limit is still there");
    check(world.store.upsertCalls == writes && world.store.removeCalls == 0 && world.store.store.size() == 1 && world.store.store.at("loopback:18080") == 4,
        "L3: a rename wrote nothing and left the limit as it was");

    // the saved address moves to another port: the SAME provider, a new key, the draft is thrown away, the old port keeps its limit
    check(world.catalogController->updateProvider(QString::fromStdString(world.a), QStringLiteral("Zzz renamed"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:18090/v1")),
        "L3: the address moves to another port");
    until("the panel follows the moved address", [&] { return textOf(host.item("localLimitPortText")) == QStringLiteral("Local port: 18090"); });
    settle(20);
    check(probe.seen.empty() && host.page()->property("selectedProviderId").toString().toStdString() == world.a, "L3: the same provider all the way (" + std::to_string(probe.seen.size()) + " change(s))");
    check(host.stateText() == kNoLimit && host.noneChecked() && host.spinValue() == 1 && !host.saveEnabled(), "L3: the new port starts from its own saved state, the old number is not carried");
    check(world.store.upsertCalls == writes && world.store.store.size() == 1 && world.store.store.at("loopback:18080") == 4, "L3: the old port kept its limit, nothing was written");
    host.select(world.b);
    check(host.stateText() == limitedText(4), "L3: an alias still on the old port shows it");
    host.select(world.a);

    // a saved address that moved UNDERNEATH the open page (the page was not told): Save is a stale-key refusal with zero writes
    host.chooseLimited();
    host.more();
    world.moveUnderneath(world.a, "http://127.0.0.1:18091/v1");
    host.clearNotification();
    host.save();
    settle(30);
    check(world.store.upsertCalls == writes && world.store.removeCalls == 0 && world.queue.invalidated == 0, "L3: the stale Save made zero mutations");
    check(host.notification() == kStale && host.errorText() == kStale, "L3: the stale key is named");
    check(textOf(host.item("localLimitPortText")) == QStringLiteral("Local port: 18091") && world.store.store.size() == 1, "L3: after the command the panel shows the real saved address; no port got a new limit");
}

// ---- L3b: a provider that is really gone, an empty list, and the page's own Add ---------------------------------------------------------------
void removalEmptyListAndAdd(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& shell)
{
    stage("L3b removal, empty list, add");
    World world;
    PageHost host(engine, hostWindow, colors, world.catalogController.get(), world.limits.get(), &shell, 900, 760);
    host.select(world.a);
    const auto shownId = [&] { return host.page()->property("selectedProviderId").toString().toStdString(); };
    const auto listed = [&](const std::string& id) {
        for (const QVariant& entry : host.providers()) {
            if (entry.toMap().value("providerId").toString().toStdString() == id) return true;
        }
        return false;
    };

    // the SELECTED provider disappears for real: the page falls back to one that exists (no ghost selection) and the panel follows it
    world.providers.hidden.insert(world.a);
    world.catalogController->refresh();
    until("the page leaves the vanished provider", [&] { return shownId() != world.a && !shownId().empty() && listed(shownId()); });
    settle(20);
    check(host.page()->property("selectedProvider").toMap().value("providerId").toString().toStdString() == shownId() && host.page()->property("selectedProviderIndex").toInt() >= 0,
        "L3b: the shown provider is a real item of the list");
    until("the limit panel follows the fallback", [&] { return host.panelProviderId().toStdString() == shownId(); });

    // every provider disappears: nothing is selected and the limit panel is empty and hidden
    for (const std::string& id : {world.a, world.b, world.c, world.cloud, world.invalid}) world.providers.hidden.insert(id);
    world.catalogController->refresh();
    until("the page has no selection", [&] { return shownId().empty() && host.page()->property("selectedProviderIndex").toInt() == -1; });
    settle(20);
    check(host.providers().isEmpty() && host.page()->property("selectedProvider").isNull() && host.panelProviderId().isEmpty() && !host.panelVisible(),
        "L3b: an empty list: no selection, no ghost, the panel is hidden");

    // the providers are back; the page's own Add handler (no test-side pin) selects the NEW provider
    world.providers.hidden.clear();
    world.catalogController->refresh();
    until("the list is back", [&] { return host.providers().size() == 5 && !shownId().empty(); });
    settle(20);
    check(QMetaObject::invokeMethod(host.page(), "saveProvider", Q_ARG(QVariant, QVariant(false)), Q_ARG(QVariant, QVariant(QString())), Q_ARG(QVariant, QVariant(QStringLiteral("Added"))),
              Q_ARG(QVariant, QVariant(QStringLiteral("Local runtime"))), Q_ARG(QVariant, QVariant(QStringLiteral("http://127.0.0.1:18095/v1"))), Q_ARG(QVariant, QVariant(QString()))),
        "L3b: the page's own Add handler runs");
    std::string addedId;
    for (const app::Provider& provider : must(world.catalog.listProviders(), "list providers")) {
        if (provider.name == "Added") addedId = provider.id;
    }
    check(!addedId.empty(), "L3b: the new provider is in the catalog");
    until("the page shows the new provider", [&] { return shownId() == addedId && host.panelProviderId().toStdString() == addedId; });
    settle(20);
    check(host.page()->property("pendingProviderSelectionId").toString().isEmpty(), "L3b: the Add selection was consumed");
    check(textOf(host.item("localLimitPortText")) == QStringLiteral("Local port: 18095") && host.stateText() == kNoLimit && world.store.upsertCalls == 0,
        "L3b: the new provider shows its own port and no limit, and nothing was written");
}

// ---- L4 -------------------------------------------------------------------------------------------------------------------------------------
void withoutTheController(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& shell)
{
    stage("L4 no controller");
    World world;
    PageHost host(engine, hostWindow, colors, world.catalogController.get(), nullptr, &shell, 900, 760);
    host.select(world.a, false);
    check(!host.panelVisible(), "L4: a facade without the controller hides the panel");
    host.select(world.c, false);
    check(!host.panelVisible() && host.page()->property("notificationText").toString().isEmpty(), "L4: nothing is shown and nothing is said");
    check(world.store.upsertCalls == 0 && world.store.removeCalls == 0, "L4: nothing was written");
}

// ---- L5 -------------------------------------------------------------------------------------------------------------------------------------
void productionBridgeSaveFromTheRealPage(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, TempDatabase& database)
{
    stage("L5 production bridge");
    const QString path = database.pathQt("production.sqlite");
    QString providerId;
    {
        BackendBridge bridge(path);
        check(bridge.storageAvailable(), "L5: the bridge has its own storage");
        providerId = bridge.providerCatalogController().createProvider(QStringLiteral("Production"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:18080/v1"));
        check(!providerId.isEmpty(), "L5: a saved provider");
        PageHost host(engine, hostWindow, colors, bridge.providerCatalog(), bridge.localRequestLimits(), &bridge, 900, 760);
        host.select(providerId.toStdString());
        check(host.stateText() == kNoLimit && !host.saveEnabled(), "L5: nothing is limited by default");
        host.chooseLimited();
        host.more();
        host.save();
        const QVariantMap view = bridge.localRequestLimitController().viewForProvider(providerId);
        check(view.value("state").toString() == "limited" && view.value("limit").toInt() == 2 && view.value("policyReady").toBool(),
            "L5: one Save from the real page reached the service, the store and the live queue (the view compares them)");
        check(host.stateText() == limitedText(2) && host.errorText().isEmpty(), "L5: the page shows it");
    }
    {
        BackendBridge again(path);
        const QVariantMap view = again.localRequestLimitController().viewForProvider(providerId);
        check(view.value("state").toString() == "limited" && view.value("limit").toInt() == 2 && view.value("policyReady").toBool(), "L5: the limit survives a recreation of the bridge");
    }
}

// ---- L6 -------------------------------------------------------------------------------------------------------------------------------------
void checkPanelGeometry(QObject* panel, const QRectF& windowRect, const std::string& what, bool reveal)
{
    for (const char* name : {"localLimitTitle", "localLimitStateText", "localLimitPortText", "localLimitExplanation", "localLimitError", "localLimitNote"}) {
        QObject* text = mustChild(panel, name);
        if (!flag(text, "visible")) continue;
        auto* item = qobject_cast<QQuickItem*>(text);
        if (reveal) revealInFlickables(item);
        checkTextFits(text, what + " " + name);
        check(inside(text, sceneRectOf(panel)), what + " " + name + " is inside the panel");
        check(inside(text, windowRect), what + " " + name + " is inside the window");
        check(insideEveryClip(item), what + " " + name + " is inside every clipping viewport");
    }
    for (const char* name : {"localLimitModeNone", "localLimitModeLimited", "localLimitSpin", "localLimitSave", "localLimitReload"}) {
        QObject* control = mustChild(panel, name);
        auto* item = qobject_cast<QQuickItem*>(control);
        if (reveal) revealInFlickables(item);
        check(item->width() > 0 && item->height() > 0, what + " " + name + " has a real size");
        check(inside(control, sceneRectOf(panel)), what + " " + name + " is inside the panel");
        check(inside(control, windowRect), what + " " + name + " is inside the window");
        check(insideEveryClip(item), what + " " + name + " is inside every clipping viewport");
        // a choice label is not wrapped by the style: it must at least fit its own width
        if (std::string(name).rfind("localLimitMode", 0) == 0) check(control->property("implicitWidth").toDouble() <= control->property("width").toDouble() + 0.5, what + " " + name + " label fits its width");
    }
}

void pageGeometry(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, BackendBridge& shell, int width, int height)
{
    stage(("L6 page geometry " + std::to_string(width) + "x" + std::to_string(height)).c_str());
    World world;
    mustVoid(world.service.setLimit("loopback:18080", 3), "a saved limit");
    PageHost host(engine, hostWindow, colors, world.catalogController.get(), world.limits.get(), &shell, width, height);
    host.select(world.a);
    // an error is on show too (the longest sentence of the table): a failed save
    host.more();
    world.store.failUpsert = true;
    host.save();
    world.store.failUpsert = false;
    check(!host.errorText().isEmpty(), "L6: an error is on show");
    until("the window agrees with the page", [&] { return host.window().width() > 0 && host.window().height() > 0; });
    checkPanelGeometry(host.panel(), host.windowRect(), "page " + std::to_string(width) + "x" + std::to_string(height), true);
}

const char* kPanelHarness = R"QML(
import QtQuick
import UI_AI_Orchestrator

Item {
    id: root
    property var hostRef
    property var colorsRef
    property var viewRef
    property string errorRef: ""
    property real panelWidth: 420
    anchors.fill: parent

    LocalRequestLimitPanel {
        objectName: "panel"
        x: 10
        y: 10
        width: root.panelWidth
        hostWindow: root.hostRef
        colors: root.colorsRef
        limitView: root.viewRef
        errorText: root.errorRef
    }
}
)QML";

void standalonePanelGeometry(QQmlEngine& engine, QObject* hostWindow, const QVariant& colors, World& world)
{
    stage("L6 standalone panel");
    QQmlComponent component(&engine);
    component.setData(kPanelHarness, QUrl(QStringLiteral("qrc:/local-request-limits/PanelHarness.qml")));
    if (component.isError()) {
        for (const auto& error : component.errors()) std::fprintf(stderr, "%s %s\n", kTag, error.toString().toUtf8().constData());
    }
    check(component.isReady(), "L6: the panel harness compiles");
    mustVoid(world.service.setLimit("loopback:18080", 12), "a saved limit for the standalone panel");
    QQuickWindow window;
    window.resize(460, 900);
    QVariantMap initial;
    initial.insert(QStringLiteral("hostRef"), QVariant::fromValue(hostWindow));
    initial.insert(QStringLiteral("colorsRef"), colors);
    initial.insert(QStringLiteral("viewRef"), world.limits->viewForProvider(QString::fromStdString(world.a)));
    initial.insert(QStringLiteral("errorRef"), kReloadFailed);   // the longest fixed sentence of the table
    std::unique_ptr<QObject> owner(component.createWithInitialProperties(initial));
    auto* root = qobject_cast<QQuickItem*>(owner.get());
    check(root != nullptr, "L6: the panel harness is an item");
    root->setParentItem(window.contentItem());
    window.show();
    until("the panel window is exposed", [&] { return window.isExposed(); });
    until("the panel root follows the window client", [&] { return window.width() > 0 && window.height() > 0 && root->width() > 0 && root->height() > 0
        && std::abs(window.contentItem()->width() - window.width()) <= 0.5 && std::abs(root->width() - window.width()) <= 0.5; });
    settle();
    QObject* panel = mustChild(root, "panel");
    check(flag(panel, "visible"), "L6: the standalone panel is visible for an applicable view");
    for (const double width : {420.0, 300.0}) {
        root->setProperty("panelWidth", width);
        settle(20);
        const QRectF client(0, 0, window.width(), window.height());
        checkPanelGeometry(panel, client, "panel " + std::to_string(static_cast<int>(width)), false);
    }
    // a standalone panel that is given nothing is hidden and says nothing
    root->setProperty("viewRef", QVariant());
    settle(10);
    check(!flag(panel, "visible"), "L6: nothing given, nothing shown");
}

} // namespace

void runLocalRequestLimitQmlTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors)
{
    auto& sink = ai::ui::test_support::FaultSink::shared();
    const std::size_t faultsBefore = sink.count();
    TempDatabase database;
    {
        stage("shell bridge");
        BackendBridge shell(database.pathQt("shell.sqlite"));
        check(shell.storageAvailable(), "the shell bridge has its own storage");
        selectionDraftAndExplicitCommands(engine, hostWindow, colors, shell);
        failuresUnderTheRealController(engine, hostWindow, colors, shell);
        metadataMovesAndStaleKeys(engine, hostWindow, colors, shell);
        removalEmptyListAndAdd(engine, hostWindow, colors, shell);
        withoutTheController(engine, hostWindow, colors, shell);
        pageGeometry(engine, hostWindow, colors, shell, 900, 760);
        pageGeometry(engine, hostWindow, colors, shell, 800, 600);
        {
            World world;
            standalonePanelGeometry(engine, hostWindow, colors, world);
        }
        productionBridgeSaveFromTheRealPage(engine, hostWindow, colors, database);
    }
    // the bridges and their runtimes are destroyed: the cleanup result is stated now, and a fault is a failure
    const bool clean = database.directory.finish();
    for (std::size_t index = faultsBefore; index < sink.count(); ++index) std::fprintf(stderr, "%s fixture fault: %s\n", kTag, sink.messages()[index].c_str());
    check(clean && sink.count() == faultsBefore, "the owned temporary directory was cleaned");
    std::fprintf(stderr, "%s page, panel and production-bridge scenarios passed\n", kTag);
}

#include "LocalRequestLimitQmlTests.moc"
