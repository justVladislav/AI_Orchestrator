// L1-6e (design sections 76.5-76.8 and 89): U3-U12 of the REAL ProvidersPage with the connection panel and the model browser.
//
// Real objects: the real ProvidersPage / ProviderDetailsPanel / ProviderConnectionPanel / ProviderModelsBrowser / ProviderFormDialog /
// CredentialDialog of the QML module, the real ProviderConnectionController (its coordinator and its worker), the real ProviderModelBrowser,
// the real ProviderAddressAdvisor, the real ProviderCatalogController over the real ProviderCatalogService. The ONLY fakes: the discovery port
// (the accepted controllable core fake: no HTTP, no runtime, no socket) and two repository decorators of THIS file (a provider repository
// that can hide a record / fail reads / run a hook inside one read, a model repository that can fail or throw a read). The page gets its
// `backend` from a test-only FACADE written in the harness QML: the same property names as the bridge (providerCatalog, providerConnection,
// providerModels, providerAddress), minimal stand-ins for executionProfiles and credentials (no OS store, no secret read or sent). It is a
// facade, not a check of BackendBridge or of the runtime; the monolith QmlFrontend test loads the real Main/BackendBridge.
//
// Not natural states, said exactly:
//   - the "disappearance" of a provider (U6) is a repository decorator that stops returning a record, followed by the real controller refresh();
//     the product has no delete command and this adds none;
//   - the key epoch (U7/U8) is the real service's setCredentialReference (it opens the gate) followed by onConfigurationSignal() - the slot the
//     bridge connects to credentialChanged; no OS credential store and no CredentialController is involved;
//   - request_id_exhausted uses TestOptions.firstRequestId at the maximum, config_changed a hook inside one repository read.
//
// Checks do not abort; a fixture fault (missing control, timeout outside a check, a latch that ran out, an exception) is recorded separately
// and fails the run; the counters are exported to the main of the UI test executable.
#include "ConnectionCheckTestSupport.hpp"

#include <ai/application/providers/ProviderConfigGate.hpp>
#include <ai/ui/ProviderAddressAdvisor.hpp>
#include <ai/ui/ProviderCatalogController.hpp>
#include <ai/ui/ProviderConnectionController.hpp>
#include <ai/ui/ProviderModelBrowser.hpp>

#include "../test_support/PopupTestSupport.hpp"

#include <QCoreApplication>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
namespace app = ai::application;
namespace cc = ai::testing::cc;
using PCC = ::ProviderConnectionController;
using ai::ui::test_support::waitForCondition;
using ai::ui::test_support::waitForPopupOpened;

int g_checks = 0;
int g_failures = 0;
int g_faults = 0;

void check(bool ok, const std::string& what, int line)
{
    ++g_checks;
    if (ok) return;
    ++g_failures;
    std::fprintf(stderr, "[provider-connection-page] FAILED (line %d): %s\n", line, what.c_str());
    std::fflush(stderr);
}
#define PCHECK(condition, what) check(static_cast<bool>(condition), (what), __LINE__)

void pageFault(const std::string& what)
{
    ++g_faults;
    std::fprintf(stderr, "[provider-connection-page] FIXTURE FAULT: %s\n", what.c_str());
    std::fflush(stderr);
}

struct PageAbort : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] void fatal(const std::string& what)
{
    pageFault(what);
    throw PageAbort(what);
}

QString q(const std::string& value) { return QString::fromStdString(value); }
QString L(const char* value) { return QString::fromUtf8(value); }
const QString kEllipsis = QString(QChar(0x2026));
const QString kFffd = QString(QChar(0xFFFD));

constexpr const char* kBase = "http://127.0.0.1:9/v1";

// ---- literal texts (fixed sentences of the closed contracts; none is built by the code under test) --------------------------------

const QString kNotChecked = QStringLiteral("Not checked yet.");
const QString kChecking = QStringLiteral("Checking") + kEllipsis;
const QString kCancelling = QStringLiteral("Cancelling") + kEllipsis + QStringLiteral(" waiting for the check to finish.");
const QString kCancelled = QStringLiteral("Check cancelled.");
const QString kStale = QStringLiteral("Settings changed during the check; the result was discarded.");
const QString kBusyText = QStringLiteral("Provider settings were being changed during the check; the result was discarded.");
const QString kReportHeadline = QStringLiteral("The server returned a list of models.");
const QString kLimitNote = QStringLiteral("A model list does not show that chat, tools, Manifest Runs, context size, price or a loaded model are supported.");
const QString kBrowserNote = QStringLiteral("A discovered model name does not show that chat, tools, Manifest Runs, context size, price or a loaded model are supported.");
const QString kDrainNote = QStringLiteral("The previous check is still finishing; a new one will start after it.");

// ---- repositories ----------------------------------------------------------------------------------------------------------------

class ScriptedProviderRepository final : public app::IProviderRepository {
public:
    std::atomic<bool> failReads {false};
    mutable std::atomic<bool> armed {false};   // read in a const find
    mutable std::function<void()> duringFind;   // runs ONCE (when armed) inside a read of one record

    void hide(const app::ProviderId& id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        hidden_.insert(id);
    }

    ai::common::Result<app::Provider> insert(app::Provider provider) override { return inner_.insert(std::move(provider)); }
    ai::common::Result<app::Provider> update(app::Provider provider) override { return inner_.update(std::move(provider)); }

    [[nodiscard]] ai::common::Result<std::optional<app::Provider>> findById(const app::ProviderId& id) const override
    {
        if (failReads.load()) {
            return ai::common::Result<std::optional<app::Provider>>::failure({"persistence.read_failed", "STORAGE-DIAGNOSTIC-TEXT"});
        }
        if (armed.exchange(false) && duringFind) duringFind();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (hidden_.count(id) != 0) return ai::common::Result<std::optional<app::Provider>>::ok(std::optional<app::Provider> {});
        }
        return inner_.findById(id);
    }

    [[nodiscard]] ai::common::Result<std::vector<app::Provider>> listAll() const override
    {
        auto all = inner_.listAll();
        if (!all.success()) return all;
        std::vector<app::Provider> kept;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const app::Provider& provider : all.value()) {
                if (hidden_.count(provider.id) == 0) kept.push_back(provider);
            }
        }
        return ai::common::Result<std::vector<app::Provider>>::ok(std::move(kept));
    }

private:
    app::InMemoryProviderRepository inner_;
    mutable std::mutex mutex_;
    std::set<app::ProviderId> hidden_;
};

class ScriptedModelRepository final : public app::IModelRepository {
public:
    enum class ReadMode { Pass, Fail, ThrowRuntime };
    static constexpr const char* kFailSentinel = "PAGE-CATALOG-FAIL-SENTINEL-71";
    static constexpr const char* kThrowSentinel = "PAGE-CATALOG-THROW-SENTINEL-72";

    mutable std::atomic<int> mode {static_cast<int>(ReadMode::Pass)};
    void setMode(ReadMode value) const { mode.store(static_cast<int>(value)); }

    ai::common::Result<app::Model> insert(app::Model model) override { return inner_.insert(std::move(model)); }
    ai::common::Result<app::Model> update(app::Model model) override { return inner_.update(std::move(model)); }
    [[nodiscard]] ai::common::Result<std::optional<app::Model>> findById(const app::ModelId& id) const override { return inner_.findById(id); }
    ai::common::Result<void> setDefaultModel(const app::ProviderId& providerId, const app::ModelId& modelId) override
    {
        return inner_.setDefaultModel(providerId, modelId);
    }
    ai::common::Result<void> remove(const app::ModelId& id) override { return inner_.remove(id); }
    [[nodiscard]] ai::common::Result<std::vector<app::Model>> listAll(const std::optional<app::ProviderId>& providerId) const override
    {
        switch (static_cast<ReadMode>(mode.load())) {
        case ReadMode::Fail:
            return ai::common::Result<std::vector<app::Model>>::failure({"persistence.read_failed", kFailSentinel});
        case ReadMode::ThrowRuntime:
            throw std::runtime_error(kThrowSentinel);
        case ReadMode::Pass:
            break;
        }
        return inner_.listAll(providerId);
    }

private:
    app::InMemoryModelRepository inner_;
};

// ---- the rig: everything below the QML --------------------------------------------------------------------------------------------
// Members are destroyed in reverse order: the browser and the connection controller (its worker is stopped and joined) go first, then the
// port, the latches (released first by audit()), the controller of the catalog, the service and the repositories.

struct Rig {
    ScriptedProviderRepository providers;
    ScriptedModelRepository models;
    app::ProviderCatalogService service {providers, models};
    cc::FaultLog faults;
    std::deque<cc::Latch> gates;
    cc::ControllablePort port;
    ProviderCatalogController catalog {service};
    ProviderAddressAdvisor advisor;
    std::unique_ptr<PCC> connection;
    std::unique_ptr<ProviderModelBrowser> browser;
    bool audited = false;

    explicit Rig(std::uint64_t firstRequestId = 1)
    {
        PCC::TestOptions options;
        options.coordinator.firstRequestId = firstRequestId;
        connection = std::make_unique<PCC>(port, service, std::move(options), nullptr);
        browser = std::make_unique<ProviderModelBrowser>(*connection, service, nullptr);
        // the same wiring as the bridge (order is not a precondition of correctness)
        QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, connection.get(), &PCC::onConfigurationSignal);
        QObject::connect(&catalog, &ProviderCatalogController::operationFailed, connection.get(), &PCC::onConfigurationSignal);
        QObject::connect(connection.get(), &PCC::viewChanged, browser.get(), &ProviderModelBrowser::onViewChanged);
        QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, browser.get(), &ProviderModelBrowser::onCatalogChanged);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    ~Rig() { audit("page rig teardown"); }

    // Released latches first (a worker still inside the port is freed BEFORE it is joined), then the objects, then the faults.
    void audit(const std::string& what)
    {
        if (audited) return;
        audited = true;
        for (cc::Latch& gate : gates) gate.set();
        browser.reset();
        connection.reset();
        for (const std::string& fault : faults.take()) pageFault(what + ": " + fault);
    }

    cc::Latch& newGate()
    {
        gates.emplace_back();
        return gates.back();
    }

    app::ProviderId addProvider(const std::string& name, const std::string& kind = "local", const std::string& url = kBase)
    {
        auto created = service.createProvider(app::CreateProviderRequest {name, kind, url, true, std::nullopt});
        if (!created.success()) fatal("fixture: createProvider failed for " + name);
        catalog.refresh();
        return created.value();
    }

    app::ModelId addModel(const app::ProviderId& provider, const std::string& apiId, bool enabled = true)
    {
        auto created = service.createModel(app::CreateModelRequest {provider, apiId, "M", 1000, 100, 0, 0});
        if (!created.success()) fatal("fixture: createModel failed for the api id of length " + std::to_string(apiId.size()));
        if (!enabled && !service.setModelEnabled(created.value(), false).success()) fatal("fixture: setModelEnabled failed");
        catalog.refresh();
        return created.value();
    }

    QString viewState(const std::string& id) const { return connection->viewFor(q(id)).value(QStringLiteral("state")).toString(); }
};

using Tweak = std::function<void(app::ModelDiscoveryReport&)>;

/// The port answers every request with a report of `ids` (then `tweak`).
void useReport(Rig& rig, std::vector<std::string> ids, Tweak tweak = {})
{
    rig.port.setBehavior([ids = std::move(ids), tweak = std::move(tweak)](int, const app::ModelDiscoveryRequest& request) {
        app::ModelDiscoveryReport report = cc::makeReport(request.config, ids);
        if (tweak) tweak(report);
        return ai::common::Result<app::ModelDiscoveryReport>::ok(std::move(report));
    });
}

/// The port blocks the calls listed in `holds` on their latch (the wait IGNORES the stop request: a cancelled worker really drains until
/// the latch is released) and answers every call with a report of `ids`.
void useHolds(Rig& rig, std::map<int, cc::Latch*> holds, std::vector<std::string> ids = {"alpha", "beta"})
{
    rig.port.setBehavior([&rig, holds = std::move(holds), ids = std::move(ids)](int call, const app::ModelDiscoveryRequest& request) {
        const auto it = holds.find(call);
        if (it != holds.end()) rig.faults.waited(it->second->wait(), "the latch of call " + std::to_string(call) + " ran out");
        return cc::okResult(request, ids);
    });
}

void useError(Rig& rig, const std::string& code)
{
    rig.port.setBehavior([code](int, const app::ModelDiscoveryRequest&) {
        return cc::errorResult(code, "PORT-DIAGNOSTIC-TEXT-THAT-MUST-NOT-APPEAR");
    });
}

// ---- the QML harness ---------------------------------------------------------------------------------------------------------------

const char* kHarness = R"QML(
import QtQuick
import QtQuick.Controls
import UI_AI_Orchestrator

Item {
    id: root
    required property var catalog
    required property var connection
    required property var models
    required property var address
    property bool pageActive: true
    property alias credentialStub: credentialsStub
    width: 900
    height: 760

    AppTheme { id: theme; mode: "dark"; scaleFactor: 1.0 }

    // TEST-ONLY FACADE of the bridge's property names. It is not the BackendBridge.
    QtObject {
        id: facade
        property var providerCatalog: root.catalog
        property var providerConnection: root.connection
        property var providerModels: root.models
        property var providerAddress: root.address
        property var credentials: QtObject {
            id: credentialsStub
            property string lastError: ""
            property int setCalls: 0
            property int removeCalls: 0
            function setCredential(providerId, secret) { setCalls += 1; return true }
            function removeCredential(providerId) { removeCalls += 1; return true }
        }
        property var executionProfiles: QtObject {
            property var profiles: ListModel { }
            property string lastError: ""
            function createProfile() { return "" }
            function updateProfile() { return false }
            function setDefaultProfile() { return false }
        }
    }

    Loader {
        id: pageLoader
        anchors.fill: parent
        active: root.pageActive
        sourceComponent: Component {
            ProvidersPage {
                objectName: "providersPage"
                hostWindow: theme
                colors: theme
                backend: facade
            }
        }
    }
}
)QML";

// Every item of the VISUAL tree below `root` (the delegates of a ListView are visual children of its content item, not QObject children of the page).
void collectItems(QQuickItem* root, std::vector<QQuickItem*>& out)
{
    out.push_back(root);
    for (QQuickItem* child : root->childItems()) collectItems(child, out);
}

class PageHost {
public:
    PageHost(Rig& rig, QQmlEngine& engine, int width = 900, int height = 760)
        : rig_(rig)
    {
        QQmlComponent component(&engine);
        component.setData(kHarness, QUrl(QStringLiteral("qrc:/provider-connection-page/PageHarness.qml")));
        if (component.isError()) {
            for (const auto& error : component.errors()) std::fprintf(stderr, "[provider-connection-page] %s\n", error.toString().toUtf8().constData());
        }
        if (!component.isReady()) fatal("the page harness does not compile");
        QVariantMap initial;
        initial.insert(QStringLiteral("catalog"), QVariant::fromValue(static_cast<QObject*>(&rig.catalog)));
        initial.insert(QStringLiteral("connection"), QVariant::fromValue(static_cast<QObject*>(rig.connection.get())));
        initial.insert(QStringLiteral("models"), QVariant::fromValue(static_cast<QObject*>(rig.browser.get())));
        initial.insert(QStringLiteral("address"), QVariant::fromValue(static_cast<QObject*>(&rig.advisor)));
        owner_.reset(component.createWithInitialProperties(initial));
        root_ = qobject_cast<QQuickItem*>(owner_.get());
        if (root_ == nullptr) fatal("the page harness is not an item");
        window_.setFlags(Qt::Window | Qt::FramelessWindowHint);
        window_.resize(width, height);
        root_->setWidth(width);
        root_->setHeight(height);
        root_->setParentItem(window_.contentItem());
        window_.show();
        if (!waitForCondition("page window exposed", [&] { return window_.isExposed(); }, 5s)) fatal("the page window is not exposed");
        if (!waitForCondition("page client size", [&] { return window_.size() == QSize(width, height); }, 5s)) fatal("the client size was changed by the window manager");
        if (!waitForCondition("the real ProvidersPage exists", [&] { return root_->findChild<QObject*>(QStringLiteral("providersPage")) != nullptr; }, 5s))
            fatal("the real ProvidersPage was not created");
    }

    ~PageHost()
    {
        owner_.reset();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    PageHost(const PageHost&) = delete;
    PageHost& operator=(const PageHost&) = delete;

    void pump() { ai::ui::test_support::pumpOneEventCycle(); }

    // Processes events for `span` (bounded, unconditional): used where NOTHING is expected to happen.
    void settleFor(std::chrono::milliseconds span)
    {
        const auto end = std::chrono::steady_clock::now() + span;
        while (std::chrono::steady_clock::now() < end) pump();
    }

    template <typename Predicate>
    bool until(const std::string& label, Predicate predicate)
    {
        const bool ok = waitForCondition(label.c_str(), predicate, 5s);
        PCHECK(ok, "timeout: " + label);
        return ok;
    }

    QObject* obj(const char* name)
    {
        QObject* found = root_->findChild<QObject*>(QString::fromLatin1(name));
        if (found == nullptr) fatal(std::string("the object is missing: ") + name);
        return found;
    }
    bool has(const char* name) { return root_->findChild<QObject*>(QString::fromLatin1(name)) != nullptr; }
    QObject* page() { return obj("providersPage"); }
    QString text(const char* name) { return obj(name)->property("text").toString(); }
    bool visible(const char* name) { return obj(name)->property("visible").toBool(); }
    bool enabled(const char* name) { return obj(name)->property("enabled").toBool(); }

    // ---- real input ----

    // Brings the centre of `item` into the visible area of every Flickable above it (innermost first).
    void reveal(QQuickItem* item)
    {
        for (QQuickItem* parent = item->parentItem(); parent != nullptr; parent = parent->parentItem()) {
            if (parent->metaObject()->indexOfProperty("contentY") < 0 || parent->metaObject()->indexOfProperty("contentHeight") < 0) continue;
            auto* content = parent->property("contentItem").value<QQuickItem*>();
            if (content == nullptr) continue;
            const QPointF inContent = item->mapToItem(content, QPointF(item->width() / 2, item->height() / 2));
            const double viewport = parent->height();
            const double total = parent->property("contentHeight").toDouble();
            const double wanted = std::clamp(inContent.y() - viewport / 2, 0.0, std::max(0.0, total - viewport));
            parent->setProperty("contentY", wanted);
        }
        pump();
    }

    void click(QObject* object)
    {
        auto* item = qobject_cast<QQuickItem*>(object);
        if (item == nullptr) fatal("the click target is not an item");
        settleFor(40ms);   // a layout that changed a moment ago is polished in the next frames, not at once
        reveal(item);
        settleFor(20ms);
        const QPointF point = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
        if (!QRectF(0, 0, window_.width(), window_.height()).contains(point)) fatal("the click target is outside the window: " + object->objectName().toStdString());
        QMouseEvent press(QEvent::MouseButtonPress, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &release);
        pump();
    }
    void click(const char* name) { click(obj(name)); }

    // A real click on the row of the provider list with this display name.
    bool clickProvider(const QString& name)
    {
        QQuickItem* row = nullptr;
        const bool found = waitForCondition("the provider row exists", [&] {
            row = nullptr;
            std::vector<QQuickItem*> items;
            collectItems(qobject_cast<QQuickItem*>(page()), items);
            for (QQuickItem* item : items) {
                const QVariant n = item->property("name");
                if (n.isValid() && item->property("lastCheck").isValid() && n.toString() == name) row = item;
            }
            return row != nullptr;
        }, 5s);
        if (!found) {
            std::string names;
            std::vector<QQuickItem*> items;
            collectItems(qobject_cast<QQuickItem*>(page()), items);
            for (QQuickItem* item : items) {
                const QVariant n = item->property("name");
                if (n.isValid() && item->property("lastCheck").isValid()) names += "[" + n.toString().toStdString() + "] ";
            }
            fatal("the provider row is missing: " + name.toStdString() + "; rows present: " + names + "; snapshot size "
                + std::to_string(page()->property("providersSnapshot").toList().size()));
        }
        click(row);
        return true;
    }

    // Waits (bounded) until the popup list has exactly `count` instantiated rows.
    bool waitRows(std::size_t count) { return until("the popup list has " + std::to_string(count) + " rows", [&] { return rows().size() == count; }); }

    // A real click on a ProviderActionButton by its text (buttons without an objectName).
    bool clickButtonWithText(const QString& textValue, const QString& iconText = QString())
    {
        for (QQuickItem* item : page()->findChildren<QQuickItem*>()) {
            const QVariant t = item->property("text");
            if (t.isValid() && t.toString() == textValue && item->property("primary").isValid()
                && (iconText.isEmpty() || item->property("iconText").toString() == iconText)) {
                click(item);
                return true;
            }
        }
        fatal("the button is missing: " + textValue.toStdString());
    }

    // ---- reads ----

    QString selectedId() { return page()->property("selectedProviderId").toString(); }
    QVariantMap panelView() { return obj("providerConnectionPanelHost")->property("view").toMap(); }
    QVariantMap popupResult() { return obj("providerModelsBrowser")->property("listResult").toMap(); }
    bool popupVisible() { return obj("providerModelsBrowser")->property("visible").toBool(); }

    struct Panel {
        QString state, main, checkText, cancelText, note, cp, refusal, extra;
        bool busy {false}, cancelVisible {false}, cancelEnabled {false}, checkEnabled {false}, modelsEnabled {false}, setKeyVisible {false}, refusalVisible {false};
        bool hidden {false};
    };

    Panel readPanel()
    {
        Panel p;
        QObject* panel = obj("providerConnectionPanelHost");
        p.hidden = !panel->property("visible").toBool();
        p.state = panel->property("viewState").toString();
        p.busy = panel->property("busy").toBool();
        p.cp = panel->property("checkingProviderId").toString();
        p.main = text("providerConnectionStateText");
        p.checkText = text("providerConnectionCheckButton");
        p.checkEnabled = enabled("providerConnectionCheckButton");
        p.cancelVisible = visible("providerConnectionCancelButton");
        p.cancelEnabled = enabled("providerConnectionCancelButton");
        p.cancelText = obj("providerConnectionCancelButton")->property("caption").toString();   // the button's text is empty by design (no mnemonic)
        p.modelsEnabled = enabled("providerConnectionModelsButton");
        p.setKeyVisible = visible("providerConnectionSetKeyButton");
        p.note = visible("providerConnectionCheckNote") ? text("providerConnectionCheckNote") : QString();
        p.refusalVisible = visible("providerConnectionRefusal");
        p.refusal = p.refusalVisible ? text("providerConnectionRefusal") : QString();
        p.extra = visible("providerConnectionErrorExtra") ? text("providerConnectionErrorExtra") : QString();
        return p;
    }

    struct Row {
        QString name, owner, membership;
        bool ownerVisible {false};
        double y {0};
    };

    // The instantiated rows of the popup list, top to bottom.
    std::vector<Row> rows()
    {
        std::vector<Row> out;
        auto* content = obj("providerModelsList")->property("contentItem").value<QQuickItem*>();
        if (content == nullptr) fatal("the model list has no content item");
        for (QQuickItem* item : content->childItems()) {
            if (item->objectName() != QStringLiteral("providerModelRow")) continue;
            Row row;
            row.y = item->y();
            row.name = item->findChild<QObject*>(QStringLiteral("providerModelRowName"))->property("text").toString();
            QObject* owner = item->findChild<QObject*>(QStringLiteral("providerModelRowOwner"));
            row.owner = owner->property("text").toString();
            row.ownerVisible = owner->property("visible").toBool();
            row.membership = item->findChild<QObject*>(QStringLiteral("providerModelRowMembership"))->property("text").toString();
            out.push_back(row);
        }
        std::sort(out.begin(), out.end(), [](const Row& a, const Row& b) { return a.y < b.y; });
        return out;
    }

    void openModels()
    {
        click("providerConnectionModelsButton");
        until("the model list popup opened", [&] { return obj("providerModelsBrowser")->property("opened").toBool(); });
        // Popup.opened precedes ListView's layout/delegate polish on some runs.
        // Wait for real geometry and delegates; keep the warning gate unchanged.
        until("the opened model list has geometry and delegates", [&] {
            const auto expected = popupResult().value(QStringLiteral("rows")).toList().size();
            QObject* list = obj("providerModelsList");
            if (list->property("count").toInt() != expected) return false;
            const auto instantiated = rows().size();
            return expected == 0 || (list->property("height").toDouble() > 0
                && list->property("width").toDouble() > 0
                && instantiated >= static_cast<std::size_t>(expected <= 16 ? expected : 1));
        });
    }
    void closeModels()
    {
        click("providerModelsCloseButton");
        until("the model list popup closed", [&] { return !popupVisible(); });
    }

    void resize(int width, int height)
    {
        window_.resize(width, height);
        root_->setWidth(width);
        root_->setHeight(height);
        pump();
    }

    void setPageActive(bool active)
    {
        root_->setProperty("pageActive", active);
        pump();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        pump();
    }

    QRectF windowRect() const { return QRectF(0, 0, window_.width(), window_.height()); }
    QRectF sceneRect(QObject* object)
    {
        auto* item = qobject_cast<QQuickItem*>(object);
        if (item == nullptr) fatal("not an item");
        return QRectF(item->mapToScene(QPointF(0, 0)), QSizeF(item->width(), item->height()));
    }
    QObject* credentialStub() { return root_->property("credentialStub").value<QObject*>(); }

    // After the ordinary reveal (scroll) the WHOLE control lies inside the window and inside the viewport of every Flickable above it.
    bool reachable(QObject* object)
    {
        auto* item = qobject_cast<QQuickItem*>(object);
        if (item == nullptr) fatal("the probe target is not an item");
        reveal(item);
        settleFor(40ms);
        reveal(item);
        const QRectF rect(item->mapToScene(QPointF(0, 0)), QSizeF(item->width(), item->height()));
        if (!QRectF(0, 0, window_.width(), window_.height()).contains(rect)) return false;
        for (QQuickItem* parent = item->parentItem(); parent != nullptr; parent = parent->parentItem()) {
            if (parent->metaObject()->indexOfProperty("contentY") < 0 || parent->metaObject()->indexOfProperty("contentHeight") < 0) continue;
            const QRectF viewport(parent->mapToScene(QPointF(0, 0)), QSizeF(parent->width(), parent->height()));
            if (!viewport.contains(rect)) return false;
        }
        return true;
    }

private:
    Rig& rig_;
    QQuickWindow window_;
    std::unique_ptr<QObject> owner_;
    QQuickItem* root_ {nullptr};
};

// Counts the signals of the real connection controller (owner thread) and the busy value read at every stateChanged.
struct Counts {
    int view = 0, state = 0, provider = 0, finished = 0, refused = 0;
    std::vector<bool> busyAtState;
    QObject holder;
    explicit Counts(PCC& controller)
    {
        QObject::connect(&controller, &PCC::viewChanged, &holder, [this](const QString&) { ++view; });
        QObject::connect(&controller, &PCC::stateChanged, &holder, [this, &controller] {
            ++state;
            busyAtState.push_back(controller.busy());
        });
        QObject::connect(&controller, &PCC::providerChanged, &holder, [this] { ++provider; });
        QObject::connect(&controller, &PCC::checkFinished, &holder, [this](quint64, const QString&, const QString&) { ++finished; });
        QObject::connect(&controller, &PCC::checkRefused, &holder, [this](const QString&, const QString&) { ++refused; });
    }
    int total() const { return view + state + provider + finished + refused; }
};

// U8 invariant: after every step the panel's copy equals what the controller says now, and an open popup equals browse().
void checkInvariant(PageHost& host, Rig& rig, const std::string& label)
{
    const QString id = host.selectedId();
    const QVariantMap panel = host.panelView();
    if (id.isEmpty()) {
        PCHECK(panel.isEmpty(), label + ": no selection -> the panel holds no view");
        return;
    }
    const QVariantMap direct = rig.connection->viewFor(id);
    for (const char* key : {"state", "requestId", "errorCode", "errorText", "reachability", "verdict", "httpStatus", "safeMessage", "listPublished",
             "completenessKind", "completenessReason", "modelCount", "checkedUrl", "redirectOrigin", "elapsedMs", "requestsSubmitted"}) {
        PCHECK(panel.value(QString::fromLatin1(key)).toString() == direct.value(QString::fromLatin1(key)).toString(),
            label + ": panel.view." + key + " equals connection.viewFor");
    }
    PCHECK(panel.value(QStringLiteral("refusal")).toMap().value(QStringLiteral("code")).toString()
               == direct.value(QStringLiteral("refusal")).toMap().value(QStringLiteral("code")).toString(),
        label + ": the refusal of the panel equals the controller's");
    PCHECK(panel.value(QStringLiteral("models")).toList().size() == direct.value(QStringLiteral("models")).toList().size(),
        label + ": the model rows of the panel equal the controller's");
    PCHECK(host.obj("providerConnectionPanelHost")->property("busy").toBool() == rig.connection->busy()
               && host.obj("providerConnectionPanelHost")->property("checkingProviderId").toString() == rig.connection->checkingProviderId(),
        label + ": busy / checkingProviderId of the panel equal the controller's");
    if (host.popupVisible()) {
        const QVariantMap popup = host.popupResult();
        const QVariantMap browse = rig.browser->browse(host.obj("providerModelsBrowser")->property("providerId").toString());
        for (const char* key : {"available", "state", "requestId", "unavailableReason", "completenessKind", "completenessReason", "modelCount", "catalogRead"}) {
            PCHECK(popup.value(QString::fromLatin1(key)).toString() == browse.value(QString::fromLatin1(key)).toString(),
                label + ": popup.listResult." + key + " equals browser.browse");
        }
        const QVariantList a = popup.value(QStringLiteral("rows")).toList();
        const QVariantList b = browse.value(QStringLiteral("rows")).toList();
        bool same = a.size() == b.size();
        for (int i = 0; same && i < a.size(); ++i) {
            same = a[i].toMap().value(QStringLiteral("display")) == b[i].toMap().value(QStringLiteral("display"))
                && a[i].toMap().value(QStringLiteral("membership")) == b[i].toMap().value(QStringLiteral("membership"))
                && a[i].toMap().value(QStringLiteral("catalogEnabled")) == b[i].toMap().value(QStringLiteral("catalogEnabled"));
        }
        PCHECK(same, label + ": the rows of the popup equal browser.browse");
    }
}

// The formulas of design 76.5 at one point of a scenario.
struct Want {
    QString state;
    bool busy;
    QString cp;
    bool cancelVisible;
    QString cancelText;
    bool checkEnabled;
    QString checkText;
    QString note;
    QString main;
};

void expectPanel(PageHost& host, const Want& want, const std::string& label)
{
    const PageHost::Panel p = host.readPanel();
    PCHECK(p.state == want.state, label + ": state is " + want.state.toStdString() + ", got " + p.state.toStdString());
    PCHECK(p.busy == want.busy, label + ": busy is " + (want.busy ? "true" : "false"));
    PCHECK(p.cp == want.cp, label + ": checkingProviderId is [" + want.cp.toStdString() + "], got [" + p.cp.toStdString() + "]");
    PCHECK(p.cancelVisible == want.cancelVisible && p.cancelEnabled == want.cancelVisible, label + ": Cancel visible/enabled == " + (want.cancelVisible ? "true" : "false"));
    if (want.cancelVisible) PCHECK(p.cancelText == want.cancelText, label + ": Cancel text [" + want.cancelText.toStdString() + "], got [" + p.cancelText.toStdString() + "]");
    PCHECK(p.checkEnabled == want.checkEnabled, label + ": Check enabled == " + (want.checkEnabled ? "true" : "false"));
    PCHECK(p.checkText == want.checkText, label + ": Check text [" + want.checkText.toStdString() + "], got [" + p.checkText.toStdString() + "]");
    PCHECK(p.note == want.note, label + ": note [" + want.note.toStdString() + "], got [" + p.note.toStdString() + "]");
    PCHECK(p.main == want.main, label + ": main text [" + want.main.toStdString() + "], got [" + p.main.toStdString() + "]");
}

// One real click on Check; then waits (bounded) until the NEW request (a requestId other than the one shown before) reached `state` and no
// worker is left. A record of an earlier request is never mistaken for the new result.
void checkOnce(PageHost& host, Rig& rig, const app::ProviderId& id, const char* state, const std::string& label)
{
    const QString before = rig.connection->viewFor(q(id)).value(QStringLiteral("requestId")).toString();
    host.click("providerConnectionCheckButton");
    host.until(label + ": reached " + state, [&] {
        const QVariantMap view = rig.connection->viewFor(q(id));
        return view.value(QStringLiteral("state")).toString() == QString::fromLatin1(state) && view.value(QStringLiteral("requestId")).toString() != before
            && !rig.connection->busy();
    });
}

// ================================================================================================================================
// U3 / U4: every state, every refusal
// ================================================================================================================================

bool obj_plain(PageHost& host, const char* name)
{
    return host.obj(name)->property("textFormat").toInt() == static_cast<int>(Qt::PlainText);
}

void u3States(QQmlEngine& engine)
{
    Rig rig;
    const app::ProviderId id = rig.addProvider("Alpha");
    PageHost host(rig, engine);
    host.until("the page selected the provider", [&] { return rig.connection->providerId() == q(id); });
    host.until("the panel read the provider", [&] { return host.readPanel().state == QStringLiteral("not_checked"); });

    // not_checked
    expectPanel(host, {L("not_checked"), false, QString(), false, QString(), true, L("Check connection"), QString(), kNotChecked}, "U3 not_checked");
    PCHECK(!host.readPanel().modelsEnabled && !host.readPanel().setKeyVisible && !host.readPanel().refusalVisible, "U3 not_checked: no models, no Set key, no refusal");
    PCHECK(rig.port.calls() == 0, "U3: opening the page and selecting a provider sent no request");

    // checking, then Cancel from the real button, with the worker still draining
    cc::Latch& gate1 = rig.newGate();
    useHolds(rig, {{1, &gate1}});
    host.click("providerConnectionCheckButton");
    PCHECK(rig.port.waitCalls(1), "U3 checking: the request reached the port");
    expectPanel(host, {L("checking"), true, q(id), true, L("Cancel check"), false, L("Check connection"), QString(), kChecking}, "U3 checking");
    PCHECK(!host.readPanel().modelsEnabled, "U3 checking: Models disabled");
    host.click("providerConnectionCancelButton");
    // the check was LAUNCHED: while its worker drains the provider's record reads "cancelling" (design 76.5, T2)
    expectPanel(host, {L("cancelling"), true, QString(), false, QString(), false, L("Check connection"), QString(), kCancelling}, "U3 cancelling during the drain");
    gate1.set();
    host.until("the drain ended", [&] { return !rig.connection->busy(); });
    expectPanel(host, {L("cancelled"), false, QString(), false, QString(), true, L("Check connection"), QString(), kCancelled}, "U3 cancelled after the drain");
    checkInvariant(host, rig, "U3 cancelled");

    // report
    useReport(rig, {"alpha", "beta"});
    checkOnce(host, rig, id, "report", "U3 report");
    expectPanel(host, {L("report"), false, QString(), false, QString(), true, L("Check again"), QString(), kReportHeadline}, "U3 report");
    PCHECK(host.text("providerConnectionReachability") == L("The server answered"), "U3 report: reachability");
    PCHECK(host.text("providerConnectionVerdict") == L("The server returned a model list"), "U3 report: verdict");
    PCHECK(host.text("providerConnectionHttpStatus") == L("200"), "U3 report: HTTP status shown on its own");
    PCHECK(host.text("providerConnectionCompleteness") == L("Complete list."), "U3 report: completeness (complete / none)");
    PCHECK(host.text("providerConnectionModelCount") == L("2"), "U3 report: model count");
    PCHECK(host.visible("providerConnectionCheckedUrl") && host.text("providerConnectionCheckedUrl") == L("http://127.0.0.1:9/v1/models"), "U3 report: the checked address");
    PCHECK(!host.visible("providerConnectionRedirectOrigin"), "U3 report: no redirect line without a redirect");
    PCHECK(host.visible("providerConnectionLimitNote") && host.text("providerConnectionLimitNote") == kLimitNote, "U3 report: the permanent limit sentence");
    PCHECK(host.visible("providerConnectionElapsed"), "U3 report: elapsed shown (for reference)");
    PCHECK(host.readPanel().modelsEnabled, "U3 report: Models enabled for a published list");
    checkInvariant(host, rig, "U3 report");

    // a report whose list was not published, and a published empty list
    useReport(rig, {}, [](app::ModelDiscoveryReport& r) { r.list.listPublished = false; r.list.completeness = {app::CompletenessKind::Unknown, app::CompletenessReason::NoList}; });
    checkOnce(host, rig, id, "report", "U3 unpublished");
    PCHECK(!host.readPanel().modelsEnabled, "U3 unpublished: Models disabled");
    PCHECK(host.text("providerConnectionCompleteness") == L("Completeness unknown: no list was found."), "U3 unpublished: unknown / no-list");
    useReport(rig, {});
    checkOnce(host, rig, id, "report", "U3 empty");
    PCHECK(host.readPanel().modelsEnabled && host.text("providerConnectionModelCount") == L("0"), "U3 empty published list: Models enabled, 0 models");
    PCHECK(!host.visible("providerConnectionNextStep"), "U3: a reachable report has no next step");

    // L9-2: the next step belongs to a READY report whose reachability token is connect-failed, and to nothing else
    {
        useReport(rig, {}, [](app::ModelDiscoveryReport& r) {
            r.reachability = app::Reachability::ConnectFailed;
            r.verdict = app::ProtocolVerdict::NotChecked;
            r.httpStatus = 0;
            r.list = app::ParsedModelList {};
        });
        checkOnce(host, rig, id, "report", "U3 connect-failed");
        PCHECK(host.text("providerConnectionReachability") == L("The server could not be reached"), "U3 connect-failed: the reachability label of the report");
        PCHECK(host.visible("providerConnectionNextStep") && !host.text("providerConnectionNextStep").isEmpty(), "U3 connect-failed: the next step is shown");
        PCHECK(obj_plain(host, "providerConnectionNextStep"), "U3 connect-failed: the next step is plain text");
        PCHECK(host.visible("providerConnectionLimitNote") && !host.readPanel().modelsEnabled, "U3 connect-failed: the permanent limit sentence stays, Models stay disabled");
        const int calls = rig.port.calls();
        host.settleFor(200ms);
        PCHECK(rig.port.calls() == calls, "U3 connect-failed: showing the next step sent no request by itself");
        // another unreachable token has none
        useReport(rig, {}, [](app::ModelDiscoveryReport& r) { r.reachability = app::Reachability::TimedOut; r.verdict = app::ProtocolVerdict::NotChecked; r.httpStatus = 0; r.list = app::ParsedModelList {}; });
        checkOnce(host, rig, id, "report", "U3 timed-out");
        PCHECK(!host.visible("providerConnectionNextStep"), "U3 timed-out: no next step for another token");
        // a fresh connect-failed report, then the settings change underneath it: the discarded result shows no old advice
        useReport(rig, {}, [](app::ModelDiscoveryReport& r) { r.reachability = app::Reachability::ConnectFailed; r.verdict = app::ProtocolVerdict::NotChecked; r.httpStatus = 0; r.list = app::ParsedModelList {}; });
        checkOnce(host, rig, id, "report", "U3 connect-failed again");
        PCHECK(host.visible("providerConnectionNextStep"), "U3 connect-failed again: shown");
        PCHECK(rig.catalog.updateProvider(q(id), L("Alpha"), L("local"), L("http://127.0.0.1:11/v1")), "U3 connect-failed: a real update of the address through the catalog controller");
        host.until("the report was discarded", [&] { return host.readPanel().state == QStringLiteral("stale"); });
        PCHECK(!host.visible("providerConnectionNextStep"), "U3 stale after connect-failed: the old advice is gone");
        // and a successful check removes it as well
        useReport(rig, {"alpha"});
        checkOnce(host, rig, id, "report", "U3 reachable again");
        PCHECK(!host.visible("providerConnectionNextStep"), "U3 reachable again: no next step");
        // an error and a drained cancel never show it
        useReport(rig, {}, [](app::ModelDiscoveryReport& r) { r.reachability = app::Reachability::ConnectFailed; r.verdict = app::ProtocolVerdict::NotChecked; r.httpStatus = 0; r.list = app::ParsedModelList {}; });
        checkOnce(host, rig, id, "report", "U3 connect-failed third");
        useError(rig, "provider_runtime.unavailable");
        checkOnce(host, rig, id, "error", "U3 error after connect-failed");
        PCHECK(!host.visible("providerConnectionNextStep"), "U3 error after connect-failed: no next step");
    }

    // error: every code of the closed set, its fixed sentence, the extra line and the Set key button
    struct ErrorCase { const char* code; const char* text; const char* extra; bool setKey; };
    const ErrorCase errors[] = {
        {"provider.not_found", "The provider was not found.", "", false},
        {"provider.unsupported_kind", "This provider kind cannot be checked.", "Model discovery is not available for this kind of provider.", false},
        {"credential.unavailable", "The stored credential could not be read.", "", true},
        {"credential.missing", "No credential is stored for this provider.", "", true},
        {"credential.invalid", "The stored credential cannot be used.", "", true},
        {"provider_runtime.unavailable", "Connection checks are not available in this build.", "", false},
        {"provider.storage_error", "The provider settings could not be read.", "", false},
        {"provider.thread_start_failed", "The check could not be started.", "", false},
        {"provider.request_id_exhausted", "No more checks can be started in this session.", "", false},
        {"provider.unexpected_failure", "The check failed unexpectedly.", "", false},
        {"some.unknown.code", "The check failed unexpectedly.", "", false}};
    for (const ErrorCase& item : errors) {
        useError(rig, item.code);
        checkOnce(host, rig, id, "error", std::string("U3 error ") + item.code);
        const PageHost::Panel p = host.readPanel();
        const std::string label = std::string("U3 error ") + item.code;
        PCHECK(p.main == L(item.text), label + ": the fixed sentence [" + p.main.toStdString() + "]");
        PCHECK(p.extra == L(item.extra), label + ": the extra line");
        PCHECK(p.setKeyVisible == item.setKey, label + ": Set key visible == " + (item.setKey ? "true" : "false"));
        PCHECK(p.checkText == L("Try again") && p.checkEnabled && !p.modelsEnabled && !p.cancelVisible, label + ": Try again enabled, Models disabled, no Cancel");
        PCHECK(!p.main.contains(QStringLiteral("DIAGNOSTIC")), label + ": no diagnostic text of the port");
    }

    // config_busy / config_changed returned by the port are mapped by the coordinator to the Busy / Stale OUTCOMES, never to an error text
    useError(rig, "provider.config_busy");
    checkOnce(host, rig, id, "stale", "U3 port config_busy");   // stored as a Stale record (only its terminal token is "busy")
    PCHECK(host.readPanel().main == kStale && host.readPanel().checkEnabled && !host.readPanel().modelsEnabled, "U3 port config_busy: a discarded result, Check enabled");
    useError(rig, "provider.config_changed");
    checkOnce(host, rig, id, "stale", "U3 port config_changed");
    PCHECK(host.readPanel().main == kStale && host.readPanel().checkEnabled && !host.readPanel().modelsEnabled, "U3 port config_changed: the stale sentence, Check enabled");

    // "Try again" is only a click: with the runtime-unavailable error shown nothing is retried by itself
    useError(rig, "provider_runtime.unavailable");
    checkOnce(host, rig, id, "error", "U3 runtime error");
    const int callsBefore = rig.port.calls();
    host.settleFor(300ms);
    PCHECK(rig.port.calls() == callsBefore, "U3/U4 runtime.unavailable: no automatic retry");
    host.click("providerConnectionCheckButton");
    PCHECK(rig.port.waitCalls(callsBefore + 1), "U3/U4 runtime.unavailable: an explicit click sends exactly one more request");
    host.until("worker done again", [&] { return !rig.connection->busy(); });
    host.settleFor(100ms);
    PCHECK(rig.port.calls() == callsBefore + 1, "U3/U4 runtime.unavailable: one click, one request");

    // Set key... opens the REAL credential dialog for this provider; nothing is read or sent
    useError(rig, "credential.missing");
    checkOnce(host, rig, id, "error", "U4 credential error");
    PCHECK(host.readPanel().setKeyVisible, "U4: Set key is shown");
    host.click("providerConnectionSetKeyButton");
    QObject* dialog = host.obj("credentialDialog");
    PCHECK(waitForPopupOpened(dialog), "U4 Set key: the real CredentialDialog opened");
    PCHECK(dialog->property("providerId").toString() == q(id) && dialog->property("providerName").toString() == L("Alpha"), "U4 Set key: the dialog is for this provider");
    PCHECK(host.credentialStub()->property("setCalls").toInt() == 0 && host.credentialStub()->property("removeCalls").toInt() == 0, "U4 Set key: no secret was sent or removed");
    QMetaObject::invokeMethod(dialog, "close");
    host.until("credential dialog closed", [&] { return !dialog->property("visible").toBool(); });

    // stale: the provider's address changes while the check runs
    cc::Latch& gate2 = rig.newGate();
    const int base = rig.port.calls();
    rig.port.setBehavior([&rig, &gate2](int, const app::ModelDiscoveryRequest& request) {
        rig.faults.waited(gate2.wait(), "stale gate ran out");
        return cc::okResult(request);
    });
    host.click("providerConnectionCheckButton");
    PCHECK(rig.port.waitCalls(base + 1), "U3 stale: the check started");
    PCHECK(rig.catalog.updateProvider(q(id), L("Alpha"), L("local"), L("http://127.0.0.1:10/v1")), "U3 stale: a real update of the address through the catalog controller");
    gate2.set();
    host.until("stale arrived", [&] { return host.readPanel().state == QStringLiteral("stale"); });
    expectPanel(host, {L("stale"), false, QString(), false, QString(), true, L("Check connection"), QString(), kStale}, "U3 stale");
    PCHECK(!host.readPanel().modelsEnabled, "U3 stale: Models disabled");

    // busy: a provider mutation scope is open when the check completes
    cc::Latch& gate3 = rig.newGate();
    const int base2 = rig.port.calls();
    rig.port.setBehavior([&rig, &gate3](int, const app::ModelDiscoveryRequest& request) {
        rig.faults.waited(gate3.wait(), "busy gate ran out");
        return cc::okResult(request);
    });
    host.click("providerConnectionCheckButton");
    PCHECK(rig.port.waitCalls(base2 + 1), "U3 busy: the check started");
    std::optional<app::MutationScope> scope;
    PCHECK(!rig.service.openMutationScope(scope, id).has_value(), "U3 busy: a mutation scope was opened (gate fixture)");
    gate3.set();
    host.until("busy arrived", [&] { return host.readPanel().state == QStringLiteral("busy"); });
    expectPanel(host, {L("busy"), false, QString(), false, QString(), true, L("Check connection"), QString(), kBusyText}, "U3 busy");
    scope.reset();
    rig.connection->onConfigurationSignal();   // the slot the bridge connects to catalogChanged: a scope closed behind the controller's back is announced here
    host.pump();
    checkInvariant(host, rig, "U3 end");
}

void u4Refusals(QQmlEngine& engine)
{
    struct Case { const char* code; const char* text; bool checkEnabledAfter; };
    const Case cases[] = {
        {"provider.config_busy", "Provider settings are being changed; try again.", true},
        {"provider.config_changed", "Provider settings changed; check again.", true},
        {"provider.not_found", "This provider no longer exists.", false},
        {"provider.storage_error", "Provider settings could not be read.", true},
        {"provider.request_id_exhausted", "The request counter of this session is exhausted; restart the application.", false}};
    for (const Case& item : cases) {
        const std::string label = std::string("U4 refusal ") + item.code;
        const bool exhausted = std::string(item.code) == "provider.request_id_exhausted";
        Rig rig(exhausted ? std::numeric_limits<std::uint64_t>::max() : 1);
        const app::ProviderId id = rig.addProvider("Alpha");
        useReport(rig, {"alpha"});
        PageHost host(rig, engine);
        host.until(label + ": selected", [&] { return rig.connection->providerId() == q(id); });
        host.until(label + ": panel ready", [&] { return host.readPanel().state == QStringLiteral("not_checked"); });
        std::optional<app::MutationScope> scope;
        const std::string code = item.code;
        if (code == "provider.config_busy") {
            PCHECK(!rig.service.openMutationScope(scope, id).has_value(), label + ": a mutation scope is open");
        } else if (code == "provider.config_changed") {
            rig.providers.duringFind = [&rig, &id] {
                std::optional<app::MutationScope> inner;
                (void)rig.service.openMutationScope(inner, id);   // the gate changes while the record is read
            };
            rig.providers.armed.store(true);
        } else if (code == "provider.not_found") {
            rig.providers.hide(id);
        } else if (code == "provider.storage_error") {
            rig.providers.failReads.store(true);
        }
        host.click("providerConnectionCheckButton");
        host.until(label + ": the refusal is shown", [&] { return host.readPanel().refusalVisible; });
        const PageHost::Panel p = host.readPanel();
        PCHECK(p.refusal == L(item.text), label + ": the fixed sentence [" + p.refusal.toStdString() + "]");
        PCHECK(p.state == QStringLiteral("not_checked") && p.main == kNotChecked, label + ": the refusal is a separate line, the state is unchanged");
        PCHECK(p.checkEnabled == item.checkEnabledAfter, label + ": Check enabled == " + (item.checkEnabledAfter ? "true" : "false"));
        PCHECK(rig.port.calls() == 0, label + ": nothing was sent");
        checkInvariant(host, rig, label);
        if (item.checkEnabledAfter) {
            // the refusal goes away with the next accepted request, never by itself
            scope.reset();
            rig.providers.failReads.store(false);
            checkOnce(host, rig, id, "report", label + " retry");
            PCHECK(!host.readPanel().refusalVisible, label + ": the accepted request removed the refusal");
        }
    }
}

// ================================================================================================================================
// U5 / U12: T1-T4 step by step through the real page
// ================================================================================================================================

void u5Traces(QQmlEngine& engine)
{
    Rig rig;
    const app::ProviderId a = rig.addProvider("Alpha");
    const app::ProviderId b = rig.addProvider("Beta");
    const app::ProviderId c = rig.addProvider("Gamma");
    cc::Latch& gateA = rig.newGate();
    cc::Latch& gateC = rig.newGate();
    useHolds(rig, {{1, &gateA}, {2, &gateC}});
    PageHost host(rig, engine);
    Counts counts(*rig.connection);
    host.until("the page lists three providers", [&] { return host.page()->property("providersSnapshot").toList().size() == 3; });

    // step 0: S = A, Check -> W(A)
    host.clickProvider(L("Alpha"));
    host.until("A selected", [&] { return rig.connection->providerId() == q(a) && host.readPanel().state == QStringLiteral("not_checked"); });
    host.click("providerConnectionCheckButton");
    PCHECK(rig.port.waitCalls(1), "T1 step 0: W(A) entered the port");
    expectPanel(host, {L("checking"), true, q(a), true, L("Cancel check"), false, L("Check connection"), QString(), kChecking}, "T1 step 0 (S=A)");
    checkInvariant(host, rig, "T1 step 0");
    const std::size_t busyFrom = counts.busyAtState.size();   // busy must not fall from the first check on

    // step 1: select B (no cancel, no start)
    const int callsBeforeSelect = rig.port.calls();
    host.clickProvider(L("Beta"));
    host.until("B selected", [&] { return rig.connection->providerId() == q(b); });
    expectPanel(host, {L("not_checked"), true, q(a), true, L("Cancel check of Alpha"), true, L("Check connection"),
                       L("This will replace the running check of Alpha."), kNotChecked}, "T1 step 1 (S=B)");
    PCHECK(rig.port.calls() == callsBeforeSelect && rig.connection->busy() && rig.connection->checkingProviderId() == q(a), "T1 step 1: the selection neither cancelled nor started anything");
    checkInvariant(host, rig, "T1 step 1");

    // step 2: Check B -> pending (A superseded, W(A) draining), HTTP for B NOT sent
    host.click("providerConnectionCheckButton");
    expectPanel(host, {L("checking"), true, q(b), true, L("Cancel check"), false, L("Check connection"), QString(), kChecking}, "T1 step 2 (S=B pending)");
    PCHECK(rig.port.calls() == 1, "T1 step 2: the request of B is pending, nothing was sent for it");
    PCHECK(!host.text("providerConnectionStateText").contains(QStringLiteral("sent")), "T1 step 2: the text does not claim that a request was sent");
    checkInvariant(host, rig, "T1 step 2");

    // step 3: Cancel -> cancelled, busy by the drain, cp empty
    host.click("providerConnectionCancelButton");
    expectPanel(host, {L("cancelled"), true, QString(), false, QString(), true, L("Check connection"), kDrainNote, kCancelled}, "T1 step 3 (cancel of the pending B)");
    PCHECK(rig.port.calls() == 1, "T1 step 3: still nothing sent for B");
    checkInvariant(host, rig, "T1 step 3");

    // T3: a repeated cancel without an intention: false, no signals, the panel is unchanged
    const int signalsBefore = counts.total();
    bool second = true;
    PCHECK(QMetaObject::invokeMethod(rig.connection.get(), "cancel", Q_RETURN_ARG(bool, second)), "T3: cancel() is callable");
    host.pump();
    PCHECK(!second, "T3: a second cancel returns false");
    PCHECK(counts.total() == signalsBefore, "T3: a second cancel emitted no signal");
    expectPanel(host, {L("cancelled"), true, QString(), false, QString(), true, L("Check connection"), kDrainNote, kCancelled}, "T3 panel unchanged");

    // T2: select A during the same drain -> cancelling
    host.clickProvider(L("Alpha"));
    host.until("A selected again", [&] { return rig.connection->providerId() == q(a); });
    expectPanel(host, {L("cancelling"), true, QString(), false, QString(), false, L("Check connection"), QString(), kCancelling}, "T2 (S=A during the drain)");
    checkInvariant(host, rig, "T2");

    // T4: Check C during the drain -> pending C
    host.clickProvider(L("Gamma"));
    host.until("C selected", [&] { return rig.connection->providerId() == q(c); });
    host.click("providerConnectionCheckButton");
    expectPanel(host, {L("checking"), true, q(c), true, L("Cancel check"), false, L("Check connection"), QString(), kChecking}, "T4 (S=C pending)");
    PCHECK(rig.port.calls() == 1, "T4: nothing sent for C while W(A) drains");
    // the panel of A while C is pending: Cancel names C, Check replaces it
    host.clickProvider(L("Alpha"));
    host.until("A selected a third time", [&] { return rig.connection->providerId() == q(a); });
    {
        const PageHost::Panel p = host.readPanel();
        PCHECK(p.busy && p.cp == q(c) && p.cancelVisible && p.cancelText == L("Cancel check of Gamma"), "T4 S=A: Cancel names C");
        PCHECK(p.state != QStringLiteral("cancelling") && p.checkEnabled && p.note == L("This will replace the running check of Gamma."), "T4 S=A: Check replaces the check of C");
    }
    checkInvariant(host, rig, "T4 S=A");

    // W(A) ends: the pending C starts inside the same entry; busy never falls in between
    gateA.set();
    // the pending request starts inside the OWNER thread's pump (the controller's timer), so the owner must keep processing events
    host.until("T4: the pending request of C started after W(A) ended", [&] { return rig.port.calls() >= 2; });
    const std::vector<std::string> providers = rig.port.providers();
    PCHECK(providers.size() >= 2 && providers[0] == a && providers[1] == c, "T4: the port saw A then C, never B");
    PCHECK(std::find(counts.busyAtState.begin() + static_cast<std::ptrdiff_t>(busyFrom), counts.busyAtState.end(), false) == counts.busyAtState.end(),
        "T4/U12: busy was never false from the first check until C started");
    PCHECK(rig.port.maxConcurrent() == 1, "U12: at most one worker at a time");
    PCHECK(rig.viewState(a) != QStringLiteral("report"), "U12: the completion of the superseded A returned no list");
    PCHECK(!rig.browser->browse(q(a)).value(QStringLiteral("available")).toBool(), "U12: and the browser shows none for A");
    PCHECK(rig.connection->checkingProviderId() == q(c) && rig.connection->busy(), "T4: cp stays C while C runs");
    checkInvariant(host, rig, "T4 C running");
    gateC.set();
    host.until("C finished", [&] { return !rig.connection->busy() && rig.viewState(c) == QStringLiteral("report"); });
    PCHECK(counts.busyAtState.back() == false, "U12: busy fell only when the last worker was done");
    host.clickProvider(L("Gamma"));
    host.until("C selected for the report", [&] { return rig.connection->providerId() == q(c); });
    expectPanel(host, {L("report"), false, QString(), false, QString(), true, L("Check again"), QString(), kReportHeadline}, "T4 C report");
    PCHECK(rig.port.calls() == 2 && rig.port.maxConcurrent() == 1, "U12: exactly two requests overall");
    checkInvariant(host, rig, "T4 end");
}

// ================================================================================================================================
// U6: the selected provider disappears (modelled by a repository that stops returning it)
// ================================================================================================================================

void u6Disappearance(QQmlEngine& engine)
{
    Rig rig;
    const app::ProviderId id = rig.addProvider("Alpha");
    useReport(rig, {"alpha", "beta"});
    PageHost host(rig, engine);
    Counts counts(*rig.connection);
    host.until("selected", [&] { return rig.connection->providerId() == q(id); });
    checkOnce(host, rig, id, "report", "U6");
    host.openModels();
    PCHECK(host.popupVisible() && host.waitRows(2), "U6: the model list is open with two rows");

    rig.providers.hide(id);   // MODELLING of a vanished record: the product has no delete command
    rig.catalog.refresh();
    host.until("the page lost its selection", [&] { return host.selectedId().isEmpty(); });
    host.until("the connection controller was told", [&] { return rig.connection->providerId().isEmpty(); });
    host.until("the popup closed", [&] { return !host.popupVisible(); });
    PCHECK(host.readPanel().hidden, "U6: the connection panel is hidden");
    PCHECK(!host.enabled("providerConnectionCheckButton") && !host.enabled("providerConnectionModelsButton"), "U6: Check and Models are disabled");
    PCHECK(host.panelView().isEmpty() && host.popupResult().isEmpty(), "U6: no view and no rows are kept");
    PCHECK(rig.port.calls() == 1 && !rig.connection->busy(), "U6: no new request and no cancel");
    PCHECK(rig.connection->state() == QStringLiteral("not_checked"), "U6: the empty selection reads as not_checked");
    PCHECK(counts.refused == 0, "U6: nothing was refused or requested");
    checkInvariant(host, rig, "U6");
}

// ================================================================================================================================
// U7 / U8: invalidation and model-only refresh with the popup open; invariants after every step
// ================================================================================================================================

void u7u8Invalidation(QQmlEngine& engine)
{
    Rig rig;
    const app::ProviderId id = rig.addProvider("Alpha");
    const app::ModelId alphaModel = rig.addModel(id, "alpha");
    useReport(rig, {"alpha", "beta", "gamma"});
    PageHost host(rig, engine);
    Counts counts(*rig.connection);
    host.until("selected", [&] { return rig.connection->providerId() == q(id); });
    checkInvariant(host, rig, "U8 start");
    PCHECK(rig.port.calls() == 0, "U8: Completed / NOTIFY / refresh sent no request");

    checkOnce(host, rig, id, "report", "U7 first");
    host.openModels();
    checkInvariant(host, rig, "U8 popup open");
    {
        const auto rows = host.rows();
        PCHECK(rows.size() == 3 && rows[0].membership == L("In catalog") && rows[1].membership == L("Not in catalog") && rows[2].membership == L("Not in catalog"),
            "U7: the first read: alpha in the catalog, the others not");
    }
    const int requests = rig.port.calls();
    const int reportViewId = counts.view;

    // a model-only change: the report is intact, the label changes, no Stale, no new discover
    PCHECK(rig.catalog.setModelEnabled(q(alphaModel), false), "U7 model-only: a real disable through the catalog controller");
    host.until("the disabled membership reaches the delegate", [&] {
        const auto rows = host.rows();
        return rows.size() == 3 && rows[0].membership == L("In catalog (disabled)");
    });
    PCHECK(host.readPanel().state == QStringLiteral("report") && host.popupVisible(), "U7 model-only: the report and the popup are intact");
    PCHECK(host.rows().size() == 3 && host.rows()[0].membership == L("In catalog (disabled)"), "U7 model-only: the label of alpha is now 'In catalog (disabled)'");
    PCHECK(rig.port.calls() == requests, "U7 model-only: no new discover");
    checkInvariant(host, rig, "U8 after the model-only disable");
    const QString betaId = q(rig.addModel(id, "beta"));
    host.until("the new membership reaches the delegate", [&] {
        const auto rows = host.rows();
        return rows.size() == 3 && rows[1].membership == L("In catalog");
    });
    PCHECK(host.rows().size() == 3 && host.rows()[1].membership == L("In catalog"), "U7 model-only: a new catalog model labels beta 'In catalog'");
    PCHECK(rig.port.calls() == requests && host.readPanel().state == QStringLiteral("report"), "U7 model-only: still one request, still a report");
    checkInvariant(host, rig, "U8 after the model-only create");
    PCHECK(!betaId.isEmpty(), "U7: fixture model id");

    // a metadata change (rename): stale; the open popup shows the reason and no rows
    PCHECK(rig.catalog.updateProvider(q(id), L("Alpha renamed"), L("local"), L(kBase)), "U7 rename: a real update through the catalog controller");
    host.pump();
    PCHECK(host.readPanel().state == QStringLiteral("stale") && host.readPanel().main == kStale, "U7 rename: the panel shows stale");
    PCHECK(host.popupVisible() && host.rows().empty() && host.text("providerModelsBanner") == kStale, "U7 rename: the popup shows the reason instead of the list");
    PCHECK(!host.readPanel().modelsEnabled, "U7 rename: Models disabled");
    checkInvariant(host, rig, "U8 after the rename");
    PCHECK(counts.view > reportViewId && counts.state > 0, "U8: viewChanged / stateChanged were delivered");

    // a new explicit check refills the open popup without reopening it. The popup is modal (a click on Check behind it is not possible),
    // so the command is sent through the controller, exactly as the page's Check handler does.
    PCHECK(rig.connection->checkConnection(q(id)) != 0, "U7: an explicit check was accepted");
    host.until("report again", [&] { return host.readPanel().state == QStringLiteral("report") && !rig.connection->busy(); });
    host.until("the open popup refilled", [&] { return host.rows().size() == 3; });
    checkInvariant(host, rig, "U8 second report");

    // an address change: stale again
    PCHECK(rig.catalog.updateProvider(q(id), L("Alpha renamed"), L("local"), L("http://127.0.0.1:10/v1")), "U7 address: a real update");
    host.pump();
    PCHECK(host.readPanel().state == QStringLiteral("stale") && host.rows().empty(), "U7 address: stale, no rows");
    checkInvariant(host, rig, "U8 after the address change");
    PCHECK(rig.connection->checkConnection(q(id)) != 0, "U7: a third explicit check was accepted");
    host.until("report 3", [&] { return host.readPanel().state == QStringLiteral("report") && !rig.connection->busy(); });
    host.until("popup refilled 3", [&] { return host.rows().size() == 3; });

    // a key epoch (gate fixture + the slot the bridge connects to credentialChanged): stale
    PCHECK(rig.service.setCredentialReference(id, std::optional<std::string>("synthetic-key-reference")).success(), "U7 key epoch: the gate opened for a reference change");
    rig.connection->onConfigurationSignal();
    host.pump();
    PCHECK(host.readPanel().state == QStringLiteral("stale") && host.rows().empty(), "U7 key epoch: stale, no rows");
    checkInvariant(host, rig, "U8 after the key epoch");

    // open / close / selection / refresh are not commands
    const int callsNow = rig.port.calls();
    host.closeModels();
    host.clickProvider(L("Alpha renamed"));
    host.click("providerConnectionModelsButton");   // disabled: no effect
    host.pump();
    PCHECK(rig.port.calls() == callsNow && !rig.connection->busy(), "U8: open / close / repeated selection added no request and no cancel");
    checkInvariant(host, rig, "U8 end");
}

// ================================================================================================================================
// U9: the model list
// ================================================================================================================================

void u9Browser(QQmlEngine& engine)
{
    Rig rig;
    const app::ProviderId id = rig.addProvider("Alpha");
    const app::ProviderId other = rig.addProvider("Other");
    rig.addModel(id, "alpha");
    rig.addModel(id, "beta", false);
    rig.addModel(other, "gamma");   // the same api id of ANOTHER provider must not count
    PageHost host(rig, engine);
    host.until("the page lists two providers", [&] { return host.page()->property("providersSnapshot").toList().size() == 2; });
    host.clickProvider(L("Alpha"));
    host.until("selected", [&] { return rig.connection->providerId() == q(id); });

    auto checkAndOpen = [&](Tweak tweak, std::vector<std::string> ids, const std::string& label) {
        useReport(rig, std::move(ids), std::move(tweak));
        checkOnce(host, rig, id, "report", label);
    };

    // full list: names, owner, the three labels
    checkAndOpen([](app::ModelDiscoveryReport& r) { r.list.models[0].ownedBy = "organisation"; }, {"alpha", "beta", "gamma", "delta"}, "U9 full");
    host.openModels();
    PCHECK(host.text("providerModelsBanner") == L("Complete list."), "U9 full: the banner is exactly 'Complete list.'");
    PCHECK(!host.visible("providerModelsEmpty") && !host.visible("providerModelsCatalogNote"), "U9 full: no empty line, no catalog note");
    {
        const auto rows = host.rows();
        PCHECK(rows.size() == 4, "U9 full: four rows");
        if (rows.size() == 4) {
            PCHECK(rows[0].name == L("alpha") && rows[0].ownerVisible && rows[0].owner == L("organisation") && rows[0].membership == L("In catalog"), "U9 full: alpha (owner, in catalog)");
            PCHECK(rows[1].name == L("beta") && !rows[1].ownerVisible && rows[1].membership == L("In catalog (disabled)"), "U9 full: beta is in the catalog, disabled");
            PCHECK(rows[2].name == L("gamma") && rows[2].membership == L("Not in catalog"), "U9 full: gamma belongs to ANOTHER provider -> not in this catalog");
            PCHECK(rows[3].name == L("delta") && rows[3].membership == L("Not in catalog"), "U9 full: delta is not in the catalog");
        }
    }
    PCHECK(host.text("providerModelsLimitNote") == kBrowserNote, "U9 full: the permanent limit sentence");
    const int modelCountBefore = rig.service.listModels().success() ? static_cast<int>(rig.service.listModels().value().size()) : -1;
    host.closeModels();

    // a published empty complete list
    checkAndOpen({}, {}, "U9 empty");
    host.openModels();
    PCHECK(host.text("providerModelsBanner") == L("Complete list.") && host.visible("providerModelsEmpty") && host.text("providerModelsEmpty") == L("The server returned an empty model list."),
        "U9 empty: complete, and the empty-list sentence");
    PCHECK(host.rows().empty() && !host.visible("providerModelsList"), "U9 empty: zero rows, no list");
    host.closeModels();

    // not published: the button is disabled; a direct open (test hook) shows the reason from the closed table
    checkAndOpen([](app::ModelDiscoveryReport& r) { r.list.listPublished = false; r.list.completeness = {app::CompletenessKind::Unknown, app::CompletenessReason::NoList}; }, {}, "U9 unpublished");
    PCHECK(!host.readPanel().modelsEnabled, "U9 unpublished: View models is disabled");
    QMetaObject::invokeMethod(host.obj("providerModelsBrowser"), "openFor", Q_ARG(QVariant, q(id)), Q_ARG(QVariant, L("Alpha")));
    host.until("direct open (a hook: the button is disabled)", [&] { return host.obj("providerModelsBrowser")->property("opened").toBool(); });
    PCHECK(host.text("providerModelsBanner") == L("The server did not publish a usable model list.") && host.rows().empty(), "U9 unpublished: no_list text, no rows");
    host.closeModels();

    // every pair of the completeness table, and the fallback
    struct Pair { app::CompletenessKind kind; app::CompletenessReason reason; const char* text; };
    const Pair pairs[] = {
        {app::CompletenessKind::Complete, app::CompletenessReason::None, "Complete list."},
        {app::CompletenessKind::Incomplete, app::CompletenessReason::EntryCap, "The list may be cut off: the entry limit was reached."},
        {app::CompletenessKind::Incomplete, app::CompletenessReason::ServerSignalsMore, "The server signals that more models exist."},
        {app::CompletenessKind::Incomplete, app::CompletenessReason::MalformedElements, "Some entries of the list could not be read."},
        {app::CompletenessKind::Unknown, app::CompletenessReason::AmbiguousPagination, "Completeness unknown: the paging of the server is ambiguous."},
        {app::CompletenessKind::Unknown, app::CompletenessReason::ConflictingPagination, "Completeness unknown: the paging signals conflict."},
        {app::CompletenessKind::Unknown, app::CompletenessReason::ProfileUnrecognized, "Completeness unknown: the list format is not recognised."},
        {app::CompletenessKind::Unknown, app::CompletenessReason::NoList, "Completeness unknown: no list was found."},
        {app::CompletenessKind::Complete, app::CompletenessReason::EntryCap, "Completeness unknown."},   // a pair outside the table: never "complete"
        {app::CompletenessKind::Incomplete, app::CompletenessReason::None, "Completeness unknown."}};
    int pairNumber = 0;
    for (const Pair& pair : pairs) {
        const std::string label = "U9 completeness pair " + std::to_string(++pairNumber);
        checkAndOpen([pair](app::ModelDiscoveryReport& r) { r.list.completeness = {pair.kind, pair.reason}; }, {"alpha"}, label);
        PCHECK(host.text("providerConnectionCompleteness") == L(pair.text), label + ": the panel row");
        host.openModels();
        PCHECK(host.text("providerModelsBanner") == L(pair.text), label + ": the browser banner is the same sentence");
        host.closeModels();
    }

    // the catalog cannot be read: unknown, never "Not in catalog"; the two failures differ in code only; no error text
    useReport(rig, {"alpha", "beta"});
    checkOnce(host, rig, id, "report", "U9 before the catalog failure");
    for (const auto mode : {ScriptedModelRepository::ReadMode::Fail, ScriptedModelRepository::ReadMode::ThrowRuntime}) {
        const std::string label = mode == ScriptedModelRepository::ReadMode::Fail ? "U9 catalog Result failure" : "U9 catalog exception";
        rig.models.setMode(mode);
        host.openModels();
        const QVariantMap browse = rig.browser->browse(q(id));
        PCHECK(browse.value(QStringLiteral("catalogErrorCode")).toString() == (mode == ScriptedModelRepository::ReadMode::Fail ? L("catalog.read_failed") : L("catalog.read_exception")),
            label + ": its own code");
        PCHECK(host.visible("providerModelsCatalogNote") && host.text("providerModelsCatalogNote") == L("The catalog could not be read; membership is unknown."), label + ": the fixed catalog note");
        const auto rows = host.rows();
        bool allUnknown = rows.size() == 2;
        for (const auto& row : rows) allUnknown = allUnknown && row.membership == L("Catalog unavailable");
        PCHECK(allUnknown, label + ": every row is 'Catalog unavailable', none is 'Not in catalog'");
        bool leaked = false;
        for (QObject* object : host.obj("providerModelsBrowser")->findChildren<QObject*>()) {
            const QVariant value = object->property("text");
            if (value.typeId() == QMetaType::QString && (value.toString().contains(QStringLiteral("SENTINEL")) || value.toString().contains(QStringLiteral("what")))) leaked = true;
        }
        PCHECK(!leaked, label + ": no error text of the repository anywhere in the popup");
        host.closeModels();
        rig.models.setMode(ScriptedModelRepository::ReadMode::Pass);
    }

    // the same display for different exact ids; HTML-like text stays plain text
    rig.addModel(id, std::string("dup") + '\001' + "x");
    useReport(rig, {std::string("dup") + '\001' + "x", std::string("dup") + '\002' + "x", "<b>bold</b>"},
        [](app::ModelDiscoveryReport& r) { r.list.models[2].ownedBy = "<i>owner</i>"; });
    checkOnce(host, rig, id, "report", "U9 duplicates");
    host.openModels();
    {
        const auto rows = host.rows();
        PCHECK(rows.size() == 3, "U9 duplicates: three rows");
        if (rows.size() == 3) {
            const QString shown = QStringLiteral("dup") + kFffd + QStringLiteral("x");
            PCHECK(rows[0].name == shown && rows[1].name == shown, "U9 duplicates: the two ids show the same text");
            PCHECK(rows[0].membership == L("In catalog") && rows[1].membership == L("Not in catalog"), "U9 duplicates: independent labels by the exact bytes");
            PCHECK(rows[2].name == L("<b>bold</b>") && rows[2].owner == L("<i>owner</i>"), "U9 html: the markup is shown as characters");
        }
        int plain = 0, other = 0;
        auto* content = host.obj("providerModelsList")->property("contentItem").value<QQuickItem*>();
        for (QQuickItem* rowItem : content->childItems()) {
            if (rowItem->objectName() != QStringLiteral("providerModelRow")) continue;
            for (QObject* object : rowItem->findChildren<QObject*>()) {
                const QVariant format = object->property("textFormat");
                if (!format.isValid()) continue;
                if (format.toInt() == static_cast<int>(Qt::PlainText)) ++plain;
                else ++other;
            }
        }
        PCHECK(plain >= 6 && other == 0, "U9 html: every row text is Text.PlainText (" + std::to_string(plain) + " plain, " + std::to_string(other) + " other)");
    }
    host.closeModels();

    // 500 rows: a bounded popup, a real scroll, the last row reachable, no model created
    std::vector<std::string> many;
    for (int i = 0; i < 500; ++i) {
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "m%03d", i);
        many.emplace_back(buffer);
    }
    checkAndOpen({}, many, "U9 500");
    host.openModels();
    {
        QObject* list = host.obj("providerModelsList");
        PCHECK(list->property("count").toInt() == 500, "U9 500: the list holds 500 rows");
        const double height = list->property("height").toDouble();
        PCHECK(height > 0 && height <= 760 * 0.5, "U9 500: the list is bounded (" + std::to_string(height) + " px)");
        PCHECK(list->property("contentHeight").toDouble() > height * 5, "U9 500: the content is far taller than the viewport");
        PCHECK(host.rows().size() < 100, "U9 500: delegates are virtualised (" + std::to_string(host.rows().size()) + " instantiated)");
        const QRectF dialog(host.obj("providerModelsBrowser")->property("x").toDouble(), host.obj("providerModelsBrowser")->property("y").toDouble(),
            host.obj("providerModelsBrowser")->property("width").toDouble(), host.obj("providerModelsBrowser")->property("height").toDouble());
        PCHECK(host.windowRect().contains(dialog), "U9 500: the popup lies inside the window");
        list->setProperty("contentY", list->property("contentHeight").toDouble() - height);
        host.until("U9 500: last row polished after scrolling", [&] {
            for (const auto& row : host.rows()) if (row.name == L("m499")) return true;
            return false;
        });
        bool lastVisible = false;
        for (const auto& row : host.rows()) lastVisible = lastVisible || row.name == L("m499");
        PCHECK(lastVisible, "U9 500: after scrolling to the end the last row exists");
    }
    PCHECK(rig.service.listModels().success() && static_cast<int>(rig.service.listModels().value().size()) == modelCountBefore + 1,
        "U9: the popup created, imported or enabled nothing (only the fixture's own duplicate model was added)");
    host.closeModels();
}

// ================================================================================================================================
// U10: exact request ids beyond 2^53
// ================================================================================================================================

void u10BigIds(QQmlEngine& engine)
{
    const std::uint64_t first = 9007199254740993ULL;   // 2^53 + 1
    Rig rig(first);
    const app::ProviderId id = rig.addProvider("Alpha");
    useReport(rig, {"alpha"});
    PageHost host(rig, engine);
    host.until("selected", [&] { return rig.connection->providerId() == q(id); });
    QStringList seen;
    for (int n = 0; n < 2; ++n) {
        checkOnce(host, rig, id, "report", "U10 check " + std::to_string(n));
        const QString expected = QString::number(first + static_cast<std::uint64_t>(n));
        seen.push_back(host.panelView().value(QStringLiteral("requestId")).toString());
        PCHECK(seen.back() == expected, "U10: the panel holds the exact decimal id " + expected.toStdString());
        PCHECK(rig.browser->browse(q(id)).value(QStringLiteral("requestId")).toString() == expected, "U10: browse() holds the same exact id");
        host.openModels();
        PCHECK(host.popupResult().value(QStringLiteral("requestId")).toString() == expected, "U10: the popup holds the same exact id");
        host.closeModels();
    }
    PCHECK(seen.size() == 2 && seen[0] != seen[1], "U10: two neighbouring ids above 2^53 stay different strings");
    PCHECK(seen[0] == L("9007199254740993") && seen[1] == L("9007199254740994"), "U10: literal values");
}

// ================================================================================================================================
// U11: the page is destroyed and created again with a live backend and an active check
// ================================================================================================================================

void u11Recreate(QQmlEngine& engine)
{
    Rig rig;
    const app::ProviderId id = rig.addProvider("Alpha");
    cc::Latch& gate = rig.newGate();
    useHolds(rig, {{2, &gate}}, {"alpha", "beta"});
    PageHost host(rig, engine);
    host.until("selected", [&] { return rig.connection->providerId() == q(id); });
    checkOnce(host, rig, id, "report", "U11 first");
    host.openModels();
    PCHECK(host.rows().size() == 2, "U11: the first popup lists two models");
    host.closeModels();
    host.click("providerConnectionCheckButton");   // a second check starts and stays active (held by the latch)
    PCHECK(rig.port.waitCalls(2), "U11: the second check is active");
    PCHECK(rig.connection->busy() && !host.readPanel().modelsEnabled, "U11: busy, and View models is disabled while it runs");
    // open the popup for the provider directly so that it is open at the moment of destruction (a hook; the page owns it)
    QMetaObject::invokeMethod(host.obj("providerModelsBrowser"), "openFor", Q_ARG(QVariant, q(id)), Q_ARG(QVariant, L("Alpha")));
    host.until("popup open while the check runs", [&] { return host.obj("providerModelsBrowser")->property("opened").toBool(); });

    QPointer<QObject> controllerGuard(rig.connection.get());
    QPointer<QObject> browserGuard(rig.browser.get());
    const int callsBefore = rig.port.calls();
    host.setPageActive(false);
    PCHECK(!host.has("providersPage"), "U11: the real page was destroyed");
    PCHECK(!controllerGuard.isNull() && !browserGuard.isNull(), "U11: the controller and the browser outlive the page");
    PCHECK(rig.connection->busy() && rig.connection->checkingProviderId() == q(id), "U11: the active check is still the controller's (no cancel by the destruction)");
    PCHECK(rig.port.calls() == callsBefore, "U11: the destruction sent no request");

    gate.set();   // the completion arrives while NO page exists
    host.until("the check completed without a page", [&] { return !rig.connection->busy() && rig.viewState(id) == QStringLiteral("report"); });
    host.setPageActive(true);
    host.until("a new page exists", [&] { return host.has("providersPage"); });
    host.until("the new page selected the provider", [&] { return host.selectedId() == q(id) && rig.connection->providerId() == q(id); });
    host.until("the new panel read the fresh report", [&] { return host.readPanel().state == QStringLiteral("report"); });
    PCHECK(rig.port.calls() == callsBefore, "U11: creating the page again sent no request");
    expectPanel(host, {L("report"), false, QString(), false, QString(), true, L("Check again"), QString(), kReportHeadline}, "U11 new page");
    checkInvariant(host, rig, "U11");
    host.openModels();
    PCHECK(host.rows().size() == 2, "U11: the new popup shows the fresh list");
    host.closeModels();
}

// ================================================================================================================================
// wiring of the real page: the form's advisor, create, Check / Cancel routing, the credential and models actions
// ================================================================================================================================

void pageWiring(QQmlEngine& engine)
{
    Rig rig;
    const app::ProviderId id = rig.addProvider("Alpha");
    cc::Latch& gate = rig.newGate();
    useHolds(rig, {{1, &gate}});
    PageHost host(rig, engine);
    host.until("selected", [&] { return rig.connection->providerId() == q(id); });

    // the page's form is the real ProviderFormDialog with THE advisor of the backend facade
    host.click("providerEditAction");
    host.until("the edit form is up", [&] { return host.has("providerAddressHint") && host.obj("providerAddressHint")->property("visible").toBool(); });
    QObject* form = nullptr;
    for (QObject* object : host.page()->findChildren<QObject*>()) {
        if (object->property("originalKind").isValid() && object->property("advisor").isValid()) form = object;
    }
    PCHECK(form != nullptr && form->property("advisor").value<QObject*>() == &rig.advisor, "wiring: the form of the page got the very advisor of the backend");
    PCHECK(host.text("providerAddressHintText") == L("The stored address is kept as it is."), "wiring: Edit shows the advice for the stored address");
    if (form != nullptr) QMetaObject::invokeMethod(form, "close");
    host.until("the form closed", [&] { return !form->property("visible").toBool(); });

    // create through the page: Local runtime gets the preset, the real Save creates it through the real catalog controller
    host.clickButtonWithText(L("Add provider"), L("+"));
    host.until("the create form is up", [&] { return form != nullptr && form->property("visible").toBool() && !form->property("editMode").toBool(); });
    QObject* nameField = nullptr;
    QObject* combo = nullptr;
    QObject* saveButton = nullptr;
    QObject* urlField = nullptr;
    for (QObject* object : form->findChildren<QObject*>()) {
        if (object->objectName() == QStringLiteral("providerNameField")) nameField = object;
        if (object->objectName() == QStringLiteral("providerTypeCombo")) combo = object;
        if (object->objectName() == QStringLiteral("providerSaveButton")) saveButton = object;
        if (object->objectName() == QStringLiteral("providerBaseUrlField")) urlField = object;
    }
    PCHECK(nameField && combo && saveButton && urlField, "wiring: the form controls exist");
    if (nameField && combo && saveButton && urlField) {
        nameField->setProperty("text", L("Created locally"));
        combo->setProperty("currentIndex", 3);   // Local runtime
        host.pump();
        PCHECK(urlField->property("text").toString() == L("http://localhost:11434/v1"), "wiring: Local runtime received the preset of the advisor");
        PCHECK(saveButton->property("enabled").toBool(), "wiring: Save is enabled");
        const int before = static_cast<int>(rig.service.listProviders().value().size());
        host.click(saveButton);
        host.until("the provider was created", [&] { return static_cast<int>(rig.service.listProviders().value().size()) == before + 1; });
        bool found = false;
        std::string seen = "none; providers:";
        const auto allProviders = rig.service.listProviders();   // kept alive: value() refers into it
        for (const app::Provider& provider : allProviders.value()) seen += " [" + provider.name + "|" + provider.kind + "|" + provider.baseUrl + "]";
        for (const app::Provider& provider : allProviders.value()) {
            if (provider.name == "Created locally") {
                found = provider.baseUrl == "http://localhost:11434/v1" && provider.kind == "local";
                seen = "kind=" + provider.kind + " url=" + provider.baseUrl;
            }
        }
        PCHECK(found, "wiring: the real catalog controller created the provider with the canonical address (" + seen + ")");
    }

    // Check of the selected provider reaches the discovery port exactly once; Cancel goes to the ACTUAL checking provider
    host.clickProvider(L("Alpha"));
    host.until("Alpha selected", [&] { return rig.connection->providerId() == q(id); });
    const int before = rig.port.calls();
    host.click("providerConnectionCheckButton");
    PCHECK(rig.port.waitCalls(before + 1), "wiring: Check reached the port");
    host.pump();
    PCHECK(rig.port.calls() == before + 1 && rig.port.providers().back() == id, "wiring: exactly one request, for the selected provider");
    host.click("providerConnectionCancelButton");
    // the check was launched: its record reads "cancelling" while the worker drains, then "cancelled"
    host.until("cancelling after the page's Cancel", [&] { return host.readPanel().state == QStringLiteral("cancelling"); });
    PCHECK(rig.connection->checkingProviderId().isEmpty(), "wiring: the page's Cancel cancelled the actual intention");
    gate.set();
    host.until("drain ended", [&] { return !rig.connection->busy() && host.readPanel().state == QStringLiteral("cancelled"); });
    useReport(rig, {"alpha"});
    checkOnce(host, rig, id, "report", "wiring");
    host.openModels();
    PCHECK(host.popupVisible() && host.obj("providerModelsBrowser")->property("providerId").toString() == q(id), "wiring: Models opened the real popup for the selected provider");
    PCHECK(host.rows().size() == 1, "wiring: and it lists the model of the report");
    host.closeModels();
    PCHECK(host.credentialStub()->property("setCalls").toInt() == 0, "wiring: no secret was sent");
}


// ================================================================================================================================
// follow-up R1: the Cancel caption carries another provider's NAME (external data): an explicit PlainText label, a capped width, reachable
// ================================================================================================================================

void r1CancelName(QQmlEngine& engine)
{
    // markup-like characters (never an image or a URL) and a long tail
    std::string longName = "<b>Alpha</b>&amp;&lt; ";
    for (int i = 0; i < 10; ++i) longName += "LongNameTail";
    const QString nameA = q(longName);
    for (const auto& size : {std::pair<int, int>(900, 760), std::pair<int, int>(800, 600)}) {
        const std::string label = "R1 " + std::to_string(size.first) + "x" + std::to_string(size.second);
        Rig rig;
        const app::ProviderId a = rig.addProvider(longName);
        const app::ProviderId b = rig.addProvider("Beta");
        cc::Latch& gate = rig.newGate();
        useHolds(rig, {{1, &gate}});
        PageHost host(rig, engine, size.first, size.second);
        Counts counts(*rig.connection);
        host.until(label + ": two providers", [&] { return host.page()->property("providersSnapshot").toList().size() == 2; });
        host.clickProvider(nameA);
        host.until(label + ": A selected", [&] { return rig.connection->providerId() == q(a); });
        PCHECK(host.reachable(host.obj("providerConnectionCheckButton")), label + ": Check is reachable");
        host.click("providerConnectionCheckButton");
        PCHECK(rig.port.waitCalls(1), label + ": the worker of A is running");
        host.clickProvider(L("Beta"));
        host.until(label + ": B selected", [&] { return rig.connection->providerId() == q(b) && host.readPanel().cancelVisible; });

        QObject* cancel = host.obj("providerConnectionCancelButton");
        QObject* caption = cancel->property("contentItem").value<QObject*>();
        const QString expected = QStringLiteral("Cancel check of ") + nameA;
        PCHECK(caption != nullptr && caption->objectName() == QStringLiteral("providerConnectionCancelLabel"), label + ": the renderer of the caption is the explicit label");
        if (caption != nullptr) {
            PCHECK(caption->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), label + ": the label is Text.PlainText (not the inherited AutoText)");
            PCHECK(caption->property("text").toString() == expected, label + ": the displayed text is the literal name, markup characters unchanged");
            PCHECK(caption->property("text").toString().contains(QStringLiteral("<b>Alpha</b>")), label + ": the markup-like characters are still characters");
            PCHECK(caption->property("elide").toInt() == static_cast<int>(Qt::ElideRight), label + ": the long caption is elided");
        }
        PCHECK(cancel->property("caption").toString() == expected && cancel->property("text").toString().isEmpty(),
            label + ": the full logical caption is the button's caption (accessible name); its text stays empty, so a name with '&' cannot become a mnemonic");
        PCHECK(cancel->property("enabled").toBool() && host.readPanel().cp == q(a), label + ": the button belongs to A (cp), not to the selected B");
        // the same name in the note line is plain text as well
        QObject* note = host.obj("providerConnectionCheckNote");
        PCHECK(note->property("text").toString() == QStringLiteral("This will replace the running check of ") + nameA + QStringLiteral(".")
                   && note->property("textFormat").toInt() == static_cast<int>(Qt::PlainText),
            label + ": the replace note carries the literal name as PlainText");

        // geometry: every action lies inside the panel and is reachable; the long name cannot push Cancel out of the panel
        const QRectF panelRect = host.sceneRect(host.obj("providerConnectionPanelHost"));
        for (const char* name : {"providerConnectionCheckButton", "providerConnectionCancelButton", "providerConnectionModelsButton"}) {
            PCHECK(host.reachable(host.obj(name)), label + ": " + name + " is reachable after the ordinary scroll");
            const QRectF rect = host.sceneRect(host.obj(name));
            PCHECK(rect.left() >= panelRect.left() - 0.5 && rect.right() <= panelRect.right() + 0.5, label + ": " + name + " lies inside the panel horizontally ("
                       + std::to_string(rect.left()) + ".." + std::to_string(rect.right()) + " in " + std::to_string(panelRect.left()) + ".." + std::to_string(panelRect.right()) + ")");
        }

        // a real click cancels A exactly once
        const int finishedBefore = counts.finished;
        host.click(cancel);
        host.until(label + ": A was cancelled", [&] { return counts.finished == finishedBefore + 1; });
        host.settleFor(100ms);
        PCHECK(counts.finished == finishedBefore + 1, label + ": exactly one cancellation was delivered");
        PCHECK(rig.connection->checkingProviderId().isEmpty() && !host.readPanel().cancelVisible, label + ": no intention is left, the button is gone");
        gate.set();
        host.until(label + ": drain ended", [&] { return !rig.connection->busy(); });
        PCHECK(rig.viewState(a) == QStringLiteral("cancelled") && rig.port.calls() == 1, label + ": A is cancelled, no other request was made");
        checkInvariant(host, rig, label);
    }
}

// follow-up: the real 500-row popup at both window sizes: bounded height, Close reachable, scroll to the last row
void r1Models500(QQmlEngine& engine)
{
    std::vector<std::string> many;
    for (int i = 0; i < 500; ++i) {
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "m%03d", i);
        many.emplace_back(buffer);
    }
    for (const auto& size : {std::pair<int, int>(900, 760), std::pair<int, int>(800, 600)}) {
        const std::string label = "R1 500 rows " + std::to_string(size.first) + "x" + std::to_string(size.second);
        Rig rig;
        const app::ProviderId id = rig.addProvider("Alpha");
        useReport(rig, many);
        PageHost host(rig, engine, size.first, size.second);
        host.until(label + ": selected", [&] { return rig.connection->providerId() == q(id); });
        checkOnce(host, rig, id, "report", label);
        PCHECK(host.reachable(host.obj("providerConnectionModelsButton")), label + ": View models is reachable");
        host.openModels();
        QObject* list = host.obj("providerModelsList");
        QObject* popup = host.obj("providerModelsBrowser");
        const double height = list->property("height").toDouble();
        PCHECK(list->property("count").toInt() == 500 && height > 0 && height <= size.second * 0.5, label + ": the list is bounded (" + std::to_string(height) + " px of " + std::to_string(size.second) + ")");
        const QRectF dialog(popup->property("x").toDouble(), popup->property("y").toDouble(), popup->property("width").toDouble(), popup->property("height").toDouble());
        PCHECK(host.windowRect().contains(dialog), label + ": the popup lies inside the window");
        PCHECK(host.reachable(host.obj("providerModelsCloseButton")), label + ": Close is reachable");
        list->setProperty("contentY", list->property("contentHeight").toDouble() - height);
        host.until(label + ": last row polished after scrolling", [&] {
            for (const auto& row : host.rows()) if (row.name == L("m499")) return true;
            return false;
        });
        bool last = false;
        for (const auto& row : host.rows()) last = last || row.name == L("m499");
        PCHECK(last, label + ": the last row exists after scrolling to the end");
        host.closeModels();
        PCHECK(host.popupResult().isEmpty(), label + ": closing dropped the rows");
    }
}

// ================================================================================================================================
// follow-up R2: the open list follows its INPUTS (browser, providerId) and every opening reads the live state. The assignments below are
// COMPONENT HOOKS (the page never changes them); they do not replace the page-level click scenarios above.
// ================================================================================================================================

void r2Browser(QQmlEngine& engine)
{
    Rig rig;
    const app::ProviderId a = rig.addProvider("Alpha");
    const app::ProviderId b = rig.addProvider("Beta");
    rig.addModel(a, "a1");
    rig.port.setBehavior([&a](int, const app::ModelDiscoveryRequest& request) {
        return cc::okResult(request, request.config.providerId == a ? std::vector<std::string> {"a1", "a2"} : std::vector<std::string> {"b1", "b2", "b3"});
    });
    PageHost host(rig, engine);
    host.until("two providers", [&] { return host.page()->property("providersSnapshot").toList().size() == 2; });
    host.clickProvider(L("Beta"));
    host.until("B selected", [&] { return rig.connection->providerId() == q(b); });
    checkOnce(host, rig, b, "report", "R2 B");
    host.clickProvider(L("Alpha"));
    host.until("A selected", [&] { return rig.connection->providerId() == q(a); });
    checkOnce(host, rig, a, "report", "R2 A");
    const QString requestA = rig.connection->viewFor(q(a)).value(QStringLiteral("requestId")).toString();
    const QString requestB = rig.connection->viewFor(q(b)).value(QStringLiteral("requestId")).toString();
    PCHECK(requestA != requestB, "R2: the two providers hold different saved reports");
    const int callsAfterChecks = rig.port.calls();

    host.openModels();   // the page click path
    QObject* popup = host.obj("providerModelsBrowser");
    host.waitRows(2);
    PCHECK(host.popupResult().value(QStringLiteral("requestId")).toString() == requestA, "R2 start: the open list is the report of A");

    // (a) the browser is replaced by null and back
    popup->setProperty("browser", QVariant::fromValue(static_cast<QObject*>(nullptr)));
    host.pump();
    PCHECK(host.popupResult().isEmpty() && !host.popupResult().value(QStringLiteral("available")).toBool() && host.rows().empty(),
        "R2 (a): with no browser the old map and its rows are gone at once");
    PCHECK(host.text("providerModelsBanner") == L("The list could not be shown."), "R2 (a): and the neutral sentence is shown");
    popup->setProperty("browser", QVariant::fromValue(static_cast<QObject*>(rig.browser.get())));
    host.waitRows(2);
    PCHECK(host.popupResult().value(QStringLiteral("requestId")).toString() == requestA && host.popupResult().value(QStringLiteral("available")).toBool(),
        "R2 (a): the browser came back and the fresh map of A is shown");

    // (b) the provider id of the open list changes: no row or id of the earlier provider survives
    popup->setProperty("providerId", q(b));
    host.waitRows(3);
    {
        const QVariantMap result = host.popupResult();
        PCHECK(result.value(QStringLiteral("requestId")).toString() == requestB, "R2 (b): the list shows the report (requestId) of B");
        const auto rows = host.rows();
        PCHECK(rows.size() == 3 && rows[0].name == L("b1") && rows[2].name == L("b3"), "R2 (b): the rows are B's, none of A's remains");
        bool anyA = false;
        for (const auto& row : rows) anyA = anyA || row.name == L("a1") || row.name == L("a2");
        PCHECK(!anyA, "R2 (b): no row of A is left");
    }
    popup->setProperty("providerId", QString());
    host.pump();
    PCHECK(host.popupResult().isEmpty() && host.rows().empty(), "R2 (b): an empty provider id removes the map and the rows at once");
    popup->setProperty("providerId", q(a));
    host.waitRows(2);
    PCHECK(host.popupResult().value(QStringLiteral("requestId")).toString() == requestA, "R2 (b): back to A: A's own report");
    PCHECK(rig.port.calls() == callsAfterChecks, "R2: replacing the inputs sent no request");

    // (c) a closed list keeps no map; a change while it is closed is read at the next opening, through the lifecycle (not openFor)
    host.closeModels();
    PCHECK(host.popupResult().isEmpty(), "R2 (c): the closed list holds no map");
    popup->setProperty("providerId", q(b));
    host.pump();
    PCHECK(host.popupResult().isEmpty(), "R2 (c): changing the input of a CLOSED list does not fill it");
    popup->setProperty("providerId", q(a));
    host.pump();
    rig.port.setBehavior([](int, const app::ModelDiscoveryRequest& request) { return cc::okResult(request, {"a1", "a2", "a3", "a4"}); });
    PCHECK(rig.connection->checkConnection(q(a)) != 0, "R2 (c): a new explicit check while the list is closed (hook: nothing is clicked)");
    host.until("the new report", [&] {
        return rig.connection->viewFor(q(a)).value(QStringLiteral("requestId")).toString() != requestA && rig.viewState(a) == QStringLiteral("report") && !rig.connection->busy();
    });
    const QString requestNew = rig.connection->viewFor(q(a)).value(QStringLiteral("requestId")).toString();
    PCHECK(host.popupResult().isEmpty(), "R2 (c): the closed list is still empty after the report changed");
    PCHECK(QMetaObject::invokeMethod(popup, "open"), "R2 (c): open() without openFor (hook)");
    host.until("opened", [&] { return popup->property("opened").toBool(); });
    host.waitRows(4);
    PCHECK(host.popupResult().value(QStringLiteral("requestId")).toString() == requestNew && requestNew != requestA,
        "R2 (c): the opening read the NEW report (new requestId), not an empty or the old map");
    PCHECK(rig.port.calls() == callsAfterChecks + 1, "R2 (c): only the one explicit check; opening and replacing inputs sent no request");
    checkInvariant(host, rig, "R2 end");
}

void runGuarded(const char* name, QQmlEngine& engine, void (*scenario)(QQmlEngine&))
{
    try {
        scenario(engine);
    } catch (const PageAbort&) {
        // already recorded as a fixture fault
    } catch (const std::exception& error) {
        pageFault(std::string(name) + ": exception: " + error.what());
    } catch (...) {
        pageFault(std::string(name) + ": unknown exception");
    }
    // the controller and its worker of the scenario are gone: the faults of the shared core fixture aggregate count too
    for (const std::string& fault : cc::fixtureFaults().take()) pageFault(std::string(name) + ": " + fault);
}

} // namespace

int pageChecks() { return g_checks; }
int pageFailures() { return g_failures; }
int pageFixtureFaults() { return g_faults; }

void runProviderConnectionPageTests(QQmlEngine& engine)
{
    runGuarded("U3 states", engine, u3States);
    runGuarded("U4 refusals", engine, u4Refusals);
    runGuarded("U5/U12 traces", engine, u5Traces);
    runGuarded("U6 disappearance", engine, u6Disappearance);
    runGuarded("U7/U8 invalidation", engine, u7u8Invalidation);
    runGuarded("U9 browser", engine, u9Browser);
    runGuarded("U10 big ids", engine, u10BigIds);
    runGuarded("U11 recreate", engine, u11Recreate);
    runGuarded("page wiring", engine, pageWiring);
    runGuarded("follow-up R1 Cancel name", engine, r1CancelName);
    runGuarded("follow-up R1 500 rows compact", engine, r1Models500);
    runGuarded("follow-up R2 browser inputs", engine, r2Browser);
}
