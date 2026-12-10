// L1-6d (design sections 76.4, 76.8 and 84): U1-U2 of the provider address form.
//
// The REAL ProviderFormDialog.qml and ProviderAddressHint.qml of the QML module, the REAL ProviderAddressAdvisor and the REAL
// ProviderCatalogController over the real ProviderCatalogService and in-memory repositories, in a minimal QML host that only forwards the
// form's providerAccepted signal to the real create/update and records the exact arguments and the number of calls. No BackendBridge, no
// database, no owner profile, no OS credential store, no network, no provider, no product EXE.
//
//   U1-presets  the Ollama preset: automatic (create + Local + empty + untouched, once per open) and explicit, the touched flag from REAL key
//               events, no automatic preset in edit / after a user edit / after a user clear / for OpenAI-compatible, reopen resets.
//   U1-save     the name is separate from the address; valid / empty / invalid / policy_refused; D10 for the cloud kinds; unchanged legacy;
//               a kind change with the same text gets no bypass; the enabled state of the REAL Save button is read after every change and a
//               click on a disabled button emits nothing.
//   U1-JS       the real JS String.trim() of the create submit text (ASCII whitespace and NBSP at the edges), the exact edit text, no duplicate
//               signal, the field is never rewritten by the canonical form.
//   U1-legacy   the snapshot through the real model roles -> openForEdit -> rename -> Save -> the stored RAW bytes (empty, whitespace,
//               non-UTF-8, NUL, non-canonical, remote), with the advisor, for a caller with and without `kind`; one record changed after the
//               form was opened shows the boundary of the snapshot advice (no CAS is promised).
//   U2-hints    every status of the closed C++ map through the real form (and unknown_kind through a standalone real hint), the 14 invalid
//               tokens, requirement, the fixed loopback sentence, canonical / path-empty lines, rich-text-like input stays plain text.
//   U2-null     advisor = null keeps the earlier predicate and texts and hides the new elements; replace / re-set the advisor; the
//               credential input stays disabled and hidden; open / input / preset / advice / cancel change nothing and emit nothing;
//               the buttons stay reachable in 900x760 and in the compact 800x600 window.
//
// Expectations are LITERALS of this file; no production formatter builds them. The C++ tests of the caller side (L1-6c) already prove the
// advisor itself; here the object under test is the form that uses it. The expected values of the typed text are the seeded literals.
//
// Checks do not abort. A fixture fault (a missing control, a window that did not show, a wait that timed out outside a check) is recorded
// separately and fails the run; so does every QML warning. Every scenario runs in its own try block: an exception becomes a fixture fault and
// the next scenario still runs; the objects are RAII.
#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/ui/ProviderAddressAdvisor.hpp>
#include <ai/ui/ProviderCatalogController.hpp>

#include "../test_support/PopupTestSupport.hpp"

#include <QAbstractItemModel>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QList>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRectF>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

/// Defined in ProviderConnectionPageTests.cpp (L1-6e, U3-U12): runs inside THIS engine and THIS message guard, before the engine is destroyed.
void runProviderConnectionPageTests(QQmlEngine& engine);

namespace {

using namespace std::chrono_literals;
using ai::application::Provider;
using ai::ui::test_support::waitForCondition;
using ai::ui::test_support::waitForPopupOpened;

int g_checks = 0;
int g_failures = 0;
int g_faults = 0;

// A record of Qt warnings that is safe to use from any thread: the Qt message handler may be called concurrently from different threads
// (qlogging.cpp requires a reentrant handler), the QQmlEngine::warnings slot runs on the owner thread and the totals are read by main().
// Every access goes through the mutex; readers get a copy. Nothing here calls into a QObject.
class WarningLog {
public:
    explicit WarningLog(bool echo) : echo_(echo) {}
    void add(const QString& message)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            messages_.push_back(message);
        }
        if (echo_) {
            std::fprintf(stderr, "[qml-warning] %s\n", message.toLocal8Bit().constData());
            std::fflush(stderr);
        }
    }
    [[nodiscard]] int count() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<int>(messages_.size());
    }
    [[nodiscard]] QStringList snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return messages_;
    }

private:
    const bool echo_;
    mutable std::mutex mutex_;
    QStringList messages_;
};

// The AGGREGATE of the run: every real scenario's warning lands here and nowhere is it reset. Controls use their own local logs.
const std::shared_ptr<WarningLog> g_qmlWarnings = std::make_shared<WarningLog>(true);

void check(bool ok, const std::string& what, int line)
{
    ++g_checks;
    if (ok) return;
    ++g_failures;
    std::fprintf(stderr, "[provider-connection-ui] FAILED (line %d): %s\n", line, what.c_str());
    std::fflush(stderr);
}
#define CHECK(condition, what) check(static_cast<bool>(condition), (what), __LINE__)

void fixtureFault(const std::string& what)
{
    ++g_faults;
    std::fprintf(stderr, "[provider-connection-ui] FIXTURE FAULT: %s\n", what.c_str());
    std::fflush(stderr);
}

/// A fixture fault that makes the rest of the scenario meaningless: recorded, then the scenario unwinds (RAII) and the next one runs.
struct ScenarioAbort : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] void fatal(const std::string& what)
{
    fixtureFault(what);
    throw ScenarioAbort(what);
}

std::string hex(const std::string& bytes)
{
    static const char digits[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char byte : bytes) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0F]);
    }
    return out;
}

void checkBytes(const std::string& actual, const std::string& expected, const std::string& label, int line)
{
    check(actual == expected && actual.size() == expected.size(),
        label + ": expected " + std::to_string(expected.size()) + " bytes [" + hex(expected) + "], got " + std::to_string(actual.size())
            + " bytes [" + hex(actual) + "]", line);
}
#define CHECK_BYTES(actual, expected, label) checkBytes((actual), (expected), (label), __LINE__)

void checkText(const QString& actual, const QString& expected, const std::string& label, int line)
{
    check(actual == expected && actual.size() == expected.size(),
        label + ": expected " + std::to_string(expected.size()) + " UTF-16 units [" + expected.toUtf8().toHex().toStdString() + "], got "
            + std::to_string(actual.size()) + " units [" + actual.toUtf8().toHex().toStdString() + "]", line);
}
#define CHECK_TEXT(actual, expected, label) checkText((actual), (expected), (label), __LINE__)

QString q(const std::string& value) { return QString::fromStdString(value); }
QString lit(const char* value) { return QString::fromLatin1(value); }
QString nbsp() { return QString(QChar(0x00A0)); }

const QString kPreset = QStringLiteral("http://localhost:11434/v1");

// ---- the rig: real controller over real service over in-memory repositories -----------------------------------------------------

struct Rig {
    ai::application::InMemoryProviderRepository providers;
    ai::application::InMemoryModelRepository models;
    ai::application::ProviderCatalogService catalog {providers, models};
    ProviderCatalogController controller {catalog};
    std::vector<std::pair<std::string, std::string>> failures;   // (code, message) of operationFailed

    Rig()
    {
        QObject::connect(&controller, &ProviderCatalogController::operationFailed, &controller,
            [this](const QString& code, const QString& message) { failures.emplace_back(code.toStdString(), message.toStdString()); });
    }

    void seed(const std::string& id, const std::string& name, const std::string& kind, const std::string& baseUrl,
        std::optional<std::string> reference = std::nullopt)
    {
        Provider provider;
        provider.id = id;
        provider.name = name;
        provider.kind = kind;
        provider.baseUrl = baseUrl;
        provider.enabled = true;
        provider.credentialReference = std::move(reference);
        provider.createdAt = std::chrono::system_clock::time_point {std::chrono::seconds(1700000000)};
        provider.updatedAt = std::chrono::system_clock::time_point {std::chrono::seconds(1700000100)};
        if (!providers.insert(std::move(provider)).success()) fatal("seeding a provider failed: " + id);
        controller.refresh();
    }

    std::optional<Provider> find(const std::string& id) const
    {
        const auto found = catalog.findProvider(id);
        if (!found.success() || !found.value().has_value()) return std::nullopt;
        return found.value();
    }

    Provider stored(const std::string& id) const
    {
        const auto found = find(id);
        if (!found) fatal("the stored provider is missing: " + id);
        return *found;
    }

    std::size_t count() const
    {
        const auto all = catalog.listProviders();
        return all.success() ? all.value().size() : 0;
    }

    // The real source of the text QML sees: the model role "baseUrl".
    QString display(const std::string& id) const
    {
        QAbstractItemModel* model = const_cast<ProviderCatalogController&>(controller).providers();
        int role = -1;
        int idRole = -1;
        const auto names = model->roleNames();
        for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
            if (it.value() == "baseUrl") role = it.key();
            if (it.value() == "providerId") idRole = it.key();
        }
        if (role < 0 || idRole < 0) fatal("the provider model has no baseUrl/providerId role");
        for (int row = 0; row < model->rowCount(); ++row) {
            const QModelIndex index = model->index(row, 0);
            if (model->data(index, idRole).toString() == q(id)) return model->data(index, role).toString();
        }
        fatal("the provider is not in the model: " + id);
    }

    std::string lastCode() const { return failures.empty() ? std::string() : failures.back().first; }
};

// ---- the legacy addresses of the matrix ----------------------------------------------------------------------------------------

std::string embeddedNul()
{
    std::string value = "http://127.0.0.1:11434/v1";
    value.push_back('\0');
    value += "tail-after-nul";
    return value;
}

std::string nonUtf8()
{
    std::string value = "http://127.0.0.1:11434/v1";
    value.push_back('\xFF');
    value.push_back('\xFE');
    value += "tail";
    return value;
}

struct Legacy {
    std::string label;
    std::string kind;
    std::string bytes;
};

std::vector<Legacy> legacyAddresses()
{
    return {
        {"empty", "local", ""},
        {"whitespace-only", "local", "   "},
        {"invalid ASCII", "local", "not a url"},
        {"non-canonical (case, slash, spaces)", "openai_compatible", "  HTTP://LOCALHOST:80/V1/  "},
        {"non-UTF-8 (0xFF 0xFE)", "local", nonUtf8()},
        {"embedded NUL", "local", embeddedNul()},
        {"non-loopback", "local", "https://example.invalid/v1"},
    };
}

// ---- the QML host ---------------------------------------------------------------------------------------------------------------

const char* kHarness = R"QML(
import QtQuick
import QtQuick.Controls
import UI_AI_Orchestrator

Item {
    id: root
    required property var catalog
    // null / undefined = the form without an advisor (the earlier behaviour)
    property var advisorRef: null
    // the advice a standalone ProviderAddressHint shows (a kind the form's combo can never produce)
    property var standaloneAdvice: null
    // false: the caller of the earlier form, which passes only the display `type`
    property bool passKind: true
    width: 900
    height: 760

    property int acceptedCount: 0
    property bool lastEdit: false
    property string sentId: ""
    property string sentName: ""
    property string sentType: ""
    property string sentUrl: ""
    property bool lastOk: false
    property string createdId: ""

    AppTheme { id: theme; mode: "dark"; scaleFactor: 1.0 }

    // The same one-to-one mapping as ProvidersPage.providerTypeLabel / providerKind.
    function typeLabel(kind) {
        switch (kind) {
        case "openai": return "OpenAI"
        case "anthropic": return "Anthropic"
        case "openai_compatible": return "OpenAI-compatible"
        case "local": return "Local runtime"
        default: return kind
        }
    }
    function kindOf(providerType) {
        switch (providerType) {
        case "OpenAI": return "openai"
        case "Anthropic": return "anthropic"
        case "Local runtime": return "local"
        default: return "openai_compatible"
        }
    }

    // The same path the page uses: model role -> delegate property -> snapshot map -> openForEdit.
    Repeater {
        id: mirror
        model: root.catalog.providers
        delegate: Item {
            required property string providerId
            required property string name
            required property string kind
            required property string baseUrl
        }
    }
    function providerData(id) {
        for (let i = 0; i < mirror.count; ++i) {
            const item = mirror.itemAt(i)
            if (item && item.providerId === id) {
                if (root.passKind)
                    return {providerId: item.providerId, name: item.name, kind: item.kind, type: root.typeLabel(item.kind), baseUrl: item.baseUrl}
                return {providerId: item.providerId, name: item.name, type: root.typeLabel(item.kind), baseUrl: item.baseUrl}
            }
        }
        return null
    }
    function openEdit(id) {
        const data = providerData(id)
        if (!data)
            return false
        form.openForEdit(data)
        return true
    }
    function openCreate() { form.openForCreate() }

    ProviderFormDialog {
        id: form
        objectName: "providerForm"
        hostWindow: theme
        colors: theme
        advisor: root.advisorRef
        // The same call the page makes in saveProvider(), recording exactly what the form emitted.
        onProviderAccepted: (editMode, providerId, name, providerType, baseUrl, credential) => {
            root.acceptedCount += 1
            root.lastEdit = editMode
            root.sentId = providerId
            root.sentName = name
            root.sentType = providerType
            root.sentUrl = baseUrl
            if (editMode) {
                root.lastOk = root.catalog.updateProvider(providerId, name, root.kindOf(providerType), baseUrl)
            } else {
                root.createdId = root.catalog.createProvider(name, root.kindOf(providerType), baseUrl)
                root.lastOk = root.createdId.length > 0
            }
        }
    }

    ProviderAddressHint {
        id: standalone
        objectName: "standaloneHint"
        hostWindow: theme
        colors: theme
        advice: root.standaloneAdvice
        x: 0
        y: 0
        width: 400
    }
}
)QML";

class FormRig {
public:
    FormRig(Rig& rig, QQmlEngine& engine, QObject* advisor, bool passKind = true)
    {
        QQmlComponent component(&engine);
        component.setData(kHarness, QUrl(QStringLiteral("qrc:/provider-connection-ui/Harness.qml")));
        if (component.isError()) {
            for (const auto& error : component.errors()) std::fprintf(stderr, "[provider-connection-ui] %s\n", error.toString().toUtf8().constData());
        }
        if (!component.isReady()) fatal("the form harness does not compile");
        QVariantMap initial;
        initial.insert(QStringLiteral("catalog"), QVariant::fromValue(static_cast<QObject*>(&rig.controller)));
        initial.insert(QStringLiteral("advisorRef"), QVariant::fromValue(advisor));
        initial.insert(QStringLiteral("passKind"), passKind);
        owner_.reset(component.createWithInitialProperties(initial));
        root_ = qobject_cast<QQuickItem*>(owner_.get());
        if (root_ == nullptr) fatal("the harness is not an item");
        // The fixture tests QML content, not native decorations. Keep the 900x760
        // client area inside the CI desktop instead of asking Windows to shrink it.
        window_.setFlags(Qt::Window | Qt::FramelessWindowHint);
        window_.resize(900, 760);
        root_->setParentItem(window_.contentItem());
        window_.show();
        if (!waitForCondition("form window exposed", [&] { return window_.isExposed(); }, 5s)) fatal("the window is not exposed");
        if (!waitForCondition("form client size", [&] { return window_.size() == QSize(900, 760); }, 5s)) fatal("the client size was changed by the window manager");
        window_.requestActivate();
        if (!waitForCondition("form window active", [&] { return window_.isActive(); }, 5s)) fatal("the window did not become active (key events need it)");
        form_ = root_->findChild<QObject*>(QStringLiteral("providerForm"));
        if (form_ == nullptr) fatal("the real ProviderFormDialog is missing");
        name_ = control("providerNameField");
        url_ = control("providerBaseUrlField");
        type_ = control("providerTypeCombo");
        save_ = control("providerSaveButton");
        cancel_ = control("providerCancelButton");
        ollama_ = control("providerUseOllamaButton");
    }

    // Cleanup AUDIT: the close of the form is requested and awaited with a bound; a failed invoke, a timeout or an exception is a fixture
    // fault (never silently dropped, never thrown out of the destructor, also while the stack unwinds), and the objects are released
    // either way. The default sink is the run's fixture-fault counter.
    ~FormRig()
    {
        try {
            closeForCleanup();
        } catch (...) {
            reportCleanup("cleanup: an exception escaped the wait for the form to close");
        }
        owner_.reset();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    FormRig(const FormRig&) = delete;
    FormRig& operator=(const FormRig&) = delete;

    QObject* control(const char* objectName)
    {
        QObject* found = form_->findChild<QObject*>(QString::fromLatin1(objectName));
        if (found == nullptr) found = root_->window()->findChild<QObject*>(QString::fromLatin1(objectName));
        if (found == nullptr) fatal(std::string("the control is missing: ") + objectName);
        return found;
    }

    QObject* hint(const char* objectName) { return control(objectName); }

    bool openEdit(const std::string& id)
    {
        QVariant opened;
        if (!QMetaObject::invokeMethod(root_, "openEdit", Q_RETURN_ARG(QVariant, opened), Q_ARG(QVariant, q(id)))) fatal("openEdit is not callable");
        return opened.toBool() && waitForPopupOpened(form_);
    }

    bool openCreate() { return QMetaObject::invokeMethod(root_, "openCreate") && waitForPopupOpened(form_); }

    bool waitClosed() { return waitForCondition("provider form closed", [&] { return !form_->property("visible").toBool(); }, 5s); }

    using FaultSink = std::function<void(const std::string&)>;

    // TEST-ONLY seam of the cleanup audit control (R1): a short bound, a local sink for the cleanup faults and, optionally, a replacement of the
    // "form is closed" probe (a probe that never succeeds makes the cleanup time out). The destructor path itself is the one under test.
    void setCleanupAuditForTest(std::chrono::milliseconds bound, FaultSink sink, std::function<bool()> closedProbe)
    {
        cleanupBound_ = bound;
        cleanupSink_ = std::move(sink);
        cleanupProbe_ = std::move(closedProbe);
    }
    QPointer<QObject> ownerGuard() const { return owner_.get(); }
    QPointer<QQuickWindow> windowGuard() { return &window_; }

    void pump() { ai::ui::test_support::pumpOneEventCycle(); }

    QString text(QObject* field) const { return field->property("text").toString(); }

    // PROGRAMMATIC text: like the load of a snapshot, it never raises textEdited.
    void setText(QObject* field, const QString& value)
    {
        field->setProperty("text", value);
        pump();
    }

    bool enabled(QObject* button) const { return button->property("enabled").toBool(); }
    bool visible(QObject* item) const { return item->property("visible").toBool(); }
    bool flag(const char* name) const { return form_->property(name).toBool(); }

    void setType(int index)
    {
        type_->setProperty("currentIndex", index);
        pump();
    }

    // ---- REAL key events delivered to the window (they reach the focused TextInput and raise textEdited) ----
    void focusUrl()
    {
        QMetaObject::invokeMethod(url_, "forceActiveFocus");
        if (!waitForCondition("address field has the active focus", [&] { return url_->property("activeFocus").toBool(); }, 5s))
            fatal("the address field did not get the active focus");
    }

    void key(int keyCode, Qt::KeyboardModifiers modifiers = Qt::NoModifier, const QString& text = QString())
    {
        QKeyEvent press(QEvent::KeyPress, keyCode, modifiers, text);
        QCoreApplication::sendEvent(&window_, &press);
        QKeyEvent release(QEvent::KeyRelease, keyCode, modifiers, text);
        QCoreApplication::sendEvent(&window_, &release);
        pump();
    }

    void typeText(const QString& value)
    {
        focusUrl();
        key(Qt::Key_End);
        for (const QChar c : value) key(0, Qt::NoModifier, QString(c));
    }

    void clearByUser()
    {
        focusUrl();
        key(Qt::Key_A, Qt::ControlModifier);
        key(Qt::Key_Backspace);
    }

    // A real press + release at the centre of the control. The caller decides whether the button is enabled.
    void click(QObject* button)
    {
        auto* item = qobject_cast<QQuickItem*>(button);
        if (item == nullptr) fatal("the button is not an item");
        const QPointF point = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
        QMouseEvent press(QEvent::MouseButtonPress, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &release);
        pump();
    }

    // Save: the handler must run exactly once and the dialog must close.
    bool clickSave()
    {
        const int before = acceptedCount();
        click(save_);
        const bool ran = waitForCondition("Save handler ran", [&] { return acceptedCount() > before; }, 5s);
        return ran && acceptedCount() == before + 1 && waitClosed();
    }

    // A click on a Save button that is disabled: nothing is emitted and the dialog stays open.
    bool clickSaveIsRefused()
    {
        const int before = acceptedCount();
        click(save_);
        pump();
        return acceptedCount() == before && form_->property("visible").toBool();
    }

    bool clickCancel()
    {
        click(cancel_);
        return waitClosed();
    }

    bool clickOllama()
    {
        click(ollama_);
        return true;
    }

    int acceptedCount() const { return root_->property("acceptedCount").toInt(); }
    QString sentUrl() const { return root_->property("sentUrl").toString(); }
    QString sentName() const { return root_->property("sentName").toString(); }
    QString sentType() const { return root_->property("sentType").toString(); }
    bool lastEdit() const { return root_->property("lastEdit").toBool(); }
    bool lastOk() const { return root_->property("lastOk").toBool(); }
    QString createdId() const { return root_->property("createdId").toString(); }
    bool editMode() const { return form_->property("editMode").toBool(); }
    QVariantMap advice() const { return form_->property("advice").toMap(); }
    QString adviceField(const char* key) const { return advice().value(QString::fromLatin1(key)).toString(); }

    void setAdvisor(QObject* advisor)
    {
        root_->setProperty("advisorRef", QVariant::fromValue(advisor));
        pump();
    }
    void setStandaloneAdvice(const QVariant& map)
    {
        root_->setProperty("standaloneAdvice", map);
        pump();
    }
    void resizeWindow(int w, int h)
    {
        window_.resize(w, h);
        root_->setWidth(w);
        root_->setHeight(h);
        pump();
    }

    QRectF sceneRect(QObject* object) const
    {
        const auto* item = qobject_cast<const QQuickItem*>(object);
        if (item == nullptr) fatal("not an item");
        return QRectF(item->mapToScene(QPointF(0, 0)), QSizeF(item->width(), item->height()));
    }
    QRectF windowRect() const { return QRectF(0, 0, window_.width(), window_.height()); }
    // the popup is not an item: its x/y/width/height are in the coordinates of its parent (the harness root at the window origin)
    QRectF popupRect() const
    {
        return QRectF(form_->property("x").toDouble(), form_->property("y").toDouble(), form_->property("width").toDouble(), form_->property("height").toDouble());
    }
    // an object declared in the harness root (not below the form)
    QObject* rootChild(const char* objectName)
    {
        QObject* found = root_->findChild<QObject*>(QString::fromLatin1(objectName));
        if (found == nullptr) fatal(std::string("the harness object is missing: ") + objectName);
        return found;
    }

    // every text-like descendant of `ancestor` whose text contains `needle`
    QList<QObject*> textsContaining(QObject* ancestor, const QString& needle) const
    {
        QList<QObject*> found;
        for (QObject* child : ancestor->findChildren<QObject*>()) {
            const QVariant value = child->property("text");
            if (value.typeId() == QMetaType::QString && value.toString().contains(needle)) found.push_back(child);
        }
        return found;
    }

    QObject* form_ {nullptr};
    QObject* name_ {nullptr};
    QObject* url_ {nullptr};
    QObject* type_ {nullptr};
    QObject* save_ {nullptr};
    QObject* cancel_ {nullptr};
    QObject* ollama_ {nullptr};

private:
    void reportCleanup(const std::string& what) noexcept
    {
        try {
            if (cleanupSink_) cleanupSink_(what);
            else fixtureFault(what);
        } catch (...) {
            ++g_faults;   // the sink itself failed: still counted, still not thrown
        }
    }

    void closeForCleanup()
    {
        if (form_ == nullptr) return;
        if (!QMetaObject::invokeMethod(form_, "close")) {
            reportCleanup("cleanup: close() could not be invoked on the form");
            return;
        }
        const std::function<bool()> closed = cleanupProbe_ ? cleanupProbe_ : std::function<bool()>([&] { return !form_->property("visible").toBool(); });
        if (!waitForCondition("provider form closed (cleanup)", closed, cleanupBound_))
            reportCleanup("cleanup: the form did not close within " + std::to_string(cleanupBound_.count()) + " ms");
    }

    QQuickWindow window_;
    std::unique_ptr<QObject> owner_;
    QQuickItem* root_ {nullptr};
    std::chrono::milliseconds cleanupBound_ {5000};
    FaultSink cleanupSink_;
    std::function<bool()> cleanupProbe_;
};

// ---- helpers over the hint ------------------------------------------------------------------------------------------------------

struct Shown {
    QString text;
    bool loopback;
    bool canonicalVisible;
    QString canonical;
    bool pathEmptyVisible;
    bool requirementVisible;
    QString requirement;
    bool hintVisible;
    bool serverNote;
};

Shown shown(FormRig& f)
{
    Shown s;
    QObject* root = f.hint("providerAddressHint");
    s.hintVisible = f.visible(root);
    s.text = f.text(f.hint("providerAddressHintText"));
    s.loopback = f.visible(f.hint("providerAddressLoopbackNote"));
    s.canonicalVisible = f.visible(f.hint("providerAddressCanonical"));
    s.canonical = f.text(f.hint("providerAddressCanonical"));
    s.pathEmptyVisible = f.visible(f.hint("providerAddressPathEmpty"));
    s.requirementVisible = f.visible(f.hint("providerAddressRequirement"));
    s.requirement = f.text(f.hint("providerAddressRequirement"));
    s.serverNote = f.visible(f.hint("providerAddressServerNote"));
    return s;
}

const QString kTextValid = QStringLiteral("The address is accepted.");
const QString kTextCanonical = QStringLiteral("It will be saved in its canonical form.");
const QString kTextEmpty = QStringLiteral("Enter the address of a server on this computer.");
const QString kTextPolicy = QStringLiteral("Only an address on this computer is accepted (localhost, 127.0.0.1 or [::1]).");
const QString kTextUnchanged = QStringLiteral("The stored address is kept as it is.");
const QString kTextLegacy = QStringLiteral("The stored address would not be accepted today; a connection check will report it.");
const QString kTextNotApplicable = QStringLiteral("This kind uses a fixed endpoint; the address is not used.");
const QString kTextUnknown = QStringLiteral("Unknown provider kind.");
const QString kReqOptional = QStringLiteral("A key is optional for a local server; set it only if the server asks for one.");
const QString kReqRequired = QStringLiteral("A key is required; set it through the credential dialog.");
const QString kReqUnknown = QStringLiteral("The key requirement is unknown for this provider type.");

// ================================================================================================================================
// U1-presets
// ================================================================================================================================

void u1Presets(QQmlEngine& engine)
{
    ProviderAddressAdvisor advisor;
    {   // create: Local + empty + untouched -> the preset ONCE, from advisor.ollamaPreset, no user flag
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "presets/auto: create opens (opened)");
        CHECK(!f.editMode() && f.text(f.url_).isEmpty(), "presets/auto: empty address on open");
        CHECK(!f.visible(f.ollama_), "presets/auto: no preset button for OpenAI (cloud)");
        CHECK(!f.flag("addressTouched") && !f.flag("presetAutoApplied"), "presets/auto: flags are clear after open");
        f.setType(3);
        CHECK_TEXT(f.text(f.url_), kPreset, "presets/auto: Local runtime fills the preset");
        CHECK(f.flag("presetAutoApplied") && !f.flag("addressTouched"), "presets/auto: applied once, and it is NOT a user edit");
        CHECK(f.visible(f.ollama_), "presets/auto: the preset button is visible for Local runtime");
        CHECK(f.adviceField("status") == "valid" && f.adviceField("canonical") == kPreset, "presets/auto: the advice is the fresh literal valid result");
        f.setText(f.url_, QString());   // programmatic clear: still untouched
        f.setType(0);
        f.setType(3);
        CHECK(f.text(f.url_).isEmpty(), "presets/auto: a second selection of Local in the same open does not refill (once per open)");
        CHECK(rig.count() == 0 && f.acceptedCount() == 0, "presets/auto: nothing was created or emitted");
    }
    {   // create: OpenAI-compatible has no automatic preset; the explicit button works and is a user edit
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "presets/explicit: create opens");
        f.setType(1);
        CHECK(f.text(f.url_).isEmpty(), "presets/explicit: OpenAI-compatible does not auto-fill");
        CHECK(f.visible(f.ollama_), "presets/explicit: the preset button is visible for OpenAI-compatible");
        f.clickOllama();
        CHECK_TEXT(f.text(f.url_), kPreset, "presets/explicit: the button writes the preset");
        CHECK(f.flag("addressTouched") && !f.flag("presetAutoApplied"), "presets/explicit: explicit use is a user edit and not the automatic one");
        CHECK(f.adviceField("status") == "valid", "presets/explicit: the advice is recomputed from the new text");
        f.setType(3);
        CHECK_TEXT(f.text(f.url_), kPreset, "presets/explicit: a non-empty address is not changed by a kind change");
    }
    {   // create: a typed address (REAL key events) is never replaced, and marks the field touched
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "presets/typed: create opens");
        f.setType(1);
        f.typeText(QStringLiteral("x"));
        CHECK_TEXT(f.text(f.url_), QStringLiteral("x"), "presets/typed: the real key event reached the field");
        CHECK(f.flag("addressTouched"), "presets/typed: textEdited marked the field touched");
        f.setType(3);
        CHECK_TEXT(f.text(f.url_), QStringLiteral("x"), "presets/typed: switching to Local keeps the non-empty typed text");
        CHECK(f.adviceField("status") == "invalid", "presets/typed: and the advice judges that text");
    }
    {   // create: the auto preset, then the USER clears the field -> no refill by a later kind change
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "presets/cleared: create opens");
        f.setType(3);
        CHECK_TEXT(f.text(f.url_), kPreset, "presets/cleared: auto preset");
        f.clearByUser();
        CHECK(f.text(f.url_).isEmpty(), "presets/cleared: the user cleared the field with real key events");
        CHECK(f.flag("addressTouched"), "presets/cleared: the clear is a user edit");
        f.setType(1);
        f.setType(3);
        CHECK(f.text(f.url_).isEmpty(), "presets/cleared: no refill after the user cleared it");
    }
    {   // create: a typed-then-deleted field (empty but touched) gets no automatic preset
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "presets/touched-empty: create opens");
        f.setType(1);
        f.typeText(QStringLiteral("a"));
        f.clearByUser();
        CHECK(f.text(f.url_).isEmpty() && f.flag("addressTouched"), "presets/touched-empty: empty and touched");
        f.setType(3);
        CHECK(f.text(f.url_).isEmpty(), "presets/touched-empty: Local does not auto-fill a touched field");
    }
    {   // edit: never automatic, the explicit button gives a correct advice; the natural unchanged is not distorted
        Rig rig;
        rig.seed("e1", "Edit one", "local", "");
        rig.seed("e2", "Edit two", "local", "http://localhost:11434/v1");
        FormRig f(rig, engine, &advisor);
        CHECK(f.openEdit("e1"), "presets/edit: e1 opens");
        CHECK(!f.flag("addressTouched"), "presets/edit: loading the snapshot is programmatic (not touched)");
        CHECK(f.text(f.url_).isEmpty() && f.flag("editMode") == true, "presets/edit: empty Local legacy address, edit mode");
        f.setType(1);
        f.setType(3);
        CHECK(f.text(f.url_).isEmpty(), "presets/edit: never an automatic preset in edit");
        CHECK(f.visible(f.ollama_), "presets/edit: the explicit button is available in edit");
        f.clickOllama();
        CHECK_TEXT(f.text(f.url_), kPreset, "presets/edit: explicit use writes the preset");
        CHECK(f.adviceField("status") == "valid" && f.adviceField("canonical") == kPreset && f.adviceField("saveAllowed") == "true",
            "presets/edit: a changed address is judged: valid (not unchanged)");
        CHECK(f.clickCancel(), "presets/edit: Cancel closes");

        CHECK(f.openEdit("e2"), "presets/edit: e2 opens");
        CHECK(f.adviceField("status") == "unchanged", "presets/edit: e2 shows its own stored text: unchanged");
        f.setText(f.url_, QStringLiteral("http://localhost:1/other"));
        CHECK(f.adviceField("status") == "valid", "presets/edit: a changed text is valid");
        f.clickOllama();
        CHECK_TEXT(f.text(f.url_), kPreset, "presets/edit: the preset equals the stored text");
        CHECK(f.adviceField("status") == "unchanged" && f.flag("addressTouched"),
            "presets/edit: a natural unchanged is reported as unchanged even though the field was touched (no artificial flag)");
        CHECK(f.acceptedCount() == 0 && rig.stored("e2").baseUrl == "http://localhost:11434/v1", "presets/edit: nothing was emitted or changed");
    }
    {   // close / reopen resets the flags and the address; the snapshot of another record is taken afresh
        Rig rig;
        rig.seed("b", "B", "openai_compatible", "http://127.0.0.1:1/v1");
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "presets/reopen: create opens");
        f.setType(3);
        f.typeText(QStringLiteral("z"));
        CHECK(f.flag("addressTouched") && f.flag("presetAutoApplied"), "presets/reopen: both flags set in the first open");
        CHECK(f.clickCancel(), "presets/reopen: Cancel");
        CHECK(f.openCreate(), "presets/reopen: create opens again");
        CHECK(!f.flag("addressTouched") && !f.flag("presetAutoApplied"), "presets/reopen: the flags do not carry over");
        CHECK(f.text(f.url_).isEmpty() && f.type_->property("currentIndex").toInt() == 0, "presets/reopen: no address and the first kind again");
        f.setType(3);
        CHECK_TEXT(f.text(f.url_), kPreset, "presets/reopen: the automatic preset works again in the new open");
        CHECK(f.clickCancel(), "presets/reopen: Cancel again");
        CHECK(f.openEdit("b"), "presets/reopen: edit B opens");
        CHECK(!f.flag("addressTouched") && !f.flag("presetAutoApplied"), "presets/reopen: edit starts with clear flags");
        CHECK_TEXT(f.text(f.url_), QStringLiteral("http://127.0.0.1:1/v1"), "presets/reopen: B's own address, nothing from the create form");
        CHECK(f.form_->property("originalKind").toString() == "openai_compatible", "presets/reopen: the kind snapshot is B's");
        CHECK(f.clickCancel(), "presets/reopen: Cancel");
        CHECK(f.openCreate() && f.form_->property("originalKind").toString().isEmpty(), "presets/reopen: create after edit clears the kind snapshot");
        CHECK(f.acceptedCount() == 0 && rig.count() == 1, "presets/reopen: nothing was emitted or created");
    }
    {   // L9-2: the example shown in the EMPTY address field follows the kind and never becomes a value, a preset or a reason to save
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "placeholder: create opens");
        QObject* placeholder = f.control("providerBaseUrlPlaceholder");
        f.setText(f.name_, QStringLiteral("Named"));
        const QString cloud = f.text(placeholder);
        CHECK(f.visible(placeholder) && f.text(f.url_).isEmpty() && !cloud.isEmpty(), "placeholder/cloud: shown over the empty field, the field stays empty");
        f.setType(1);   // OpenAI-compatible
        const QString compatible = f.text(placeholder);
        CHECK(f.visible(placeholder) && compatible != cloud && f.text(f.url_).isEmpty(), "placeholder/compatible: a different example, the field stays empty");
        CHECK(placeholder->property("textFormat").toInt() == static_cast<int>(Qt::PlainText) && compatible.contains(QStringLiteral("<port>")),
            "placeholder/compatible: plain text, so the angle-bracket example is not read as markup");
        CHECK(!f.flag("addressTouched") && !f.flag("presetAutoApplied") && !f.enabled(f.save_) && f.adviceField("status") == "empty",
            "placeholder/compatible: not touched, no preset, and an example is not an address: Save stays disabled");
        f.setType(3);   // Local runtime: the automatic preset fills the field once; the example is then covered
        CHECK(!f.visible(placeholder) && f.flag("presetAutoApplied"), "placeholder/local: the preset fills the field and hides the example");
        f.setText(f.url_, QString());
        CHECK(f.visible(placeholder) && f.text(placeholder) == advisor.property("ollamaPreset").toString() && f.text(f.url_).isEmpty(),
            "placeholder/local: the example of an emptied field is the advisor's Ollama address, and it is not a value");
        f.setType(0);
        CHECK(f.text(placeholder) == cloud, "placeholder/cloud again: back to the first example");
        CHECK(f.acceptedCount() == 0 && rig.count() == 0, "placeholder: nothing was emitted or created");
        CHECK(f.clickCancel(), "placeholder: Cancel");
    }
}

// ================================================================================================================================
// U1-save
// ================================================================================================================================

void u1SaveCreate(QQmlEngine& engine)
{
    ProviderAddressAdvisor advisor;
    Rig rig;
    FormRig f(rig, engine, &advisor);
    CHECK(f.openCreate(), "save/create: opens");
    CHECK(!f.enabled(f.save_), "save/create: nothing entered: disabled");
    f.setText(f.name_, QStringLiteral("N"));
    CHECK(!f.enabled(f.save_), "save/create: OpenAI with an empty address: disabled (D10, though C++ says not_applicable)");
    CHECK(f.adviceField("status") == "not_applicable" && f.adviceField("saveAllowed") == "true", "save/create: the advice itself allows (D10 is the form's rule)");
    CHECK(f.clickSaveIsRefused(), "save/create: a click on the disabled Save emits nothing");
    f.setText(f.url_, QStringLiteral("   "));
    CHECK(!f.enabled(f.save_), "save/create: OpenAI with whitespace only: disabled");
    f.setText(f.url_, QStringLiteral("anything"));
    CHECK(f.enabled(f.save_), "save/create: OpenAI with any text: enabled (the address is not used)");
    f.setType(3);   // the field is not empty: no automatic preset
    CHECK(f.adviceField("status") == "invalid" && f.adviceField("problem") == "scheme", "save/create: the same text as Local runtime is invalid (scheme)");
    CHECK(!f.enabled(f.save_), "save/create: invalid address: disabled");
    f.setText(f.url_, QString());
    CHECK(f.adviceField("status") == "empty" && !f.enabled(f.save_), "save/create: empty Local address: disabled");
    f.setText(f.url_, QStringLiteral("   "));
    CHECK(f.adviceField("status") == "empty" && !f.enabled(f.save_), "save/create: whitespace-only Local address: disabled");
    f.setText(f.url_, QStringLiteral("http://example.com/v1"));
    CHECK(f.adviceField("status") == "policy_refused" && !f.enabled(f.save_), "save/create: policy-refused remote address: disabled");
    f.setText(f.url_, QStringLiteral("http://192.168.1.5:11434/v1"));
    CHECK(f.adviceField("status") == "policy_refused" && f.adviceField("addressClass") == "private_network" && !f.enabled(f.save_),
        "save/create: policy-refused private address: disabled");
    f.setText(f.url_, QStringLiteral("http://localhost:11434/v1"));
    CHECK(f.adviceField("status") == "valid" && f.enabled(f.save_), "save/create: valid address and a name: enabled");
    f.setText(f.name_, QString());
    CHECK(!f.enabled(f.save_), "save/create: an empty name disables Save even for a valid address");
    f.setText(f.name_, QStringLiteral("   "));
    CHECK(!f.enabled(f.save_), "save/create: a whitespace-only name disables Save");
    CHECK(f.clickSaveIsRefused(), "save/create: a click on the disabled Save (name) emits nothing");
    f.setText(f.name_, QStringLiteral("  N  "));
    CHECK(f.enabled(f.save_), "save/create: name with padding and a valid address: enabled");
    CHECK(f.clickSave(), "save/create: the real Save handler ran and the dialog closed");
    CHECK(f.acceptedCount() == 1 && !f.lastEdit(), "save/create: exactly one create was emitted");
    CHECK_TEXT(f.sentName(), QStringLiteral("N"), "save/create: the name is JS-trimmed as before");
    CHECK_TEXT(f.sentType(), QStringLiteral("Local runtime"), "save/create: the display type is sent as before");
    CHECK_TEXT(f.sentUrl(), kPreset, "save/create: the emitted address");
    CHECK(f.lastOk() && !f.createdId().isEmpty() && rig.count() == 1, "save/create: the real controller created one provider");
    CHECK(rig.stored(f.createdId().toStdString()).kind == "local", "save/create: kind local");
    CHECK_BYTES(rig.stored(f.createdId().toStdString()).baseUrl, "http://localhost:11434/v1", "save/create: stored bytes");
}

void u1SaveCloudD10(QQmlEngine& engine)
{
    ProviderAddressAdvisor advisor;
    Rig rig;
    rig.seed("c", "Cloud", "openai", "");
    rig.seed("l", "Legacy", "local", "ftp://x");
    FormRig f(rig, engine, &advisor);
    CHECK(f.openEdit("c"), "cloud/edit: opens");
    CHECK(f.adviceField("status") == "not_applicable", "cloud/edit: OpenAI is not_applicable");
    CHECK(f.enabled(f.save_), "cloud/edit: an untouched empty cloud address may be renamed (D10: unchanged)");
    f.setText(f.url_, QStringLiteral("   "));
    CHECK(!f.enabled(f.save_), "cloud/edit: changed to whitespace: disabled (D10)");
    f.setText(f.url_, QStringLiteral("x"));
    CHECK(f.enabled(f.save_), "cloud/edit: changed to a non-empty text: enabled");
    f.setText(f.url_, QString());
    CHECK(f.enabled(f.save_), "cloud/edit: back to the untouched empty text: enabled");
    CHECK(f.clickCancel(), "cloud/edit: Cancel");

    // a kind change with the SAME invalid text gets no bypass through baseUrlUnchanged
    CHECK(f.openEdit("l"), "kind change: the legacy Local ftp://x opens");
    CHECK(f.adviceField("status") == "unchanged" && f.adviceField("legacyInvalid") == "true" && f.enabled(f.save_),
        "kind change: unchanged legacy: a rename is allowed");
    f.setType(1);   // OpenAI-compatible, same text
    CHECK(f.adviceField("status") == "invalid" && f.adviceField("problem") == "scheme", "kind change: the same text under another kind is judged");
    CHECK(!f.enabled(f.save_), "kind change: Save is disabled although the text equals the original");
    CHECK(f.clickSaveIsRefused(), "kind change: a click emits nothing");
    f.setType(0);   // OpenAI
    CHECK(f.adviceField("status") == "not_applicable" && f.enabled(f.save_), "kind change: to OpenAI the same text is not_applicable and unchanged: enabled");
    f.setType(3);   // back to the original kind
    CHECK(f.adviceField("status") == "unchanged" && f.enabled(f.save_), "kind change: back to the original kind: unchanged again");
    CHECK(f.clickCancel(), "kind change: Cancel");
    CHECK(f.acceptedCount() == 0, "cloud/kind: nothing was emitted");
    CHECK_BYTES(rig.stored("l").baseUrl, "ftp://x", "cloud/kind: the record is untouched");
}

// U1-JS: the REAL JS String.trim() of the create submit text, the exact edit text, no canonical rewrite of the field
void u1Js(QQmlEngine& engine)
{
    ProviderAddressAdvisor advisor;
    {   // create: ASCII whitespace at the edges
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "js/ascii: create opens");
        f.setType(1);
        f.setText(f.name_, QStringLiteral("N"));
        const QString typed = QStringLiteral("  HTTP://LOCALHOST:11434/v1/  ");
        f.setText(f.url_, typed);
        CHECK(f.adviceField("status") == "valid" && f.adviceField("canonical") == kPreset && f.adviceField("canonicalDiffers") == "true",
            "js/ascii: the advice was asked about the trimmed text and shows the canonical form");
        CHECK(f.enabled(f.save_), "js/ascii: enabled");
        CHECK(f.clickSave(), "js/ascii: Save ran");
        CHECK(f.acceptedCount() == 1, "js/ascii: exactly one signal");
        CHECK_TEXT(f.sentUrl(), QStringLiteral("HTTP://LOCALHOST:11434/v1/"), "js/ascii: the emitted text is the exact JS-trim literal (not canonical)");
        CHECK_TEXT(f.text(f.url_), typed, "js/ascii: the visible field is not rewritten by the form");
        CHECK_BYTES(rig.stored(f.createdId().toStdString()).baseUrl, "http://localhost:11434/v1", "js/ascii: the C++ side stored the canonical form");
    }
    {   // create: NBSP at the edges - JS trim removes it (QString::trimmed is not the model of this)
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "js/nbsp: create opens");
        f.setType(1);
        f.setText(f.name_, QStringLiteral("N"));
        const QString typed = nbsp() + QStringLiteral("http://localhost:11434/v1") + nbsp();
        f.setText(f.url_, typed);
        CHECK(f.adviceField("status") == "valid" && f.adviceField("canonicalDiffers") == "false", "js/nbsp: the advice saw the JS-trimmed text");
        CHECK(f.enabled(f.save_), "js/nbsp: enabled");
        CHECK(f.clickSave(), "js/nbsp: Save ran");
        CHECK(f.acceptedCount() == 1, "js/nbsp: exactly one signal");
        CHECK_TEXT(f.sentUrl(), kPreset, "js/nbsp: the emitted text has no NBSP at the edges");
        CHECK_TEXT(f.text(f.url_), typed, "js/nbsp: the visible field keeps the NBSP");
        CHECK(f.lastOk(), "js/nbsp: the real controller accepted it");
    }
    {   // create: only NBSP is NOT empty for the ASCII parser but JS trim empties it: the form treats it as empty
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "js/nbsp-only: create opens");
        f.setType(1);
        f.setText(f.name_, QStringLiteral("N"));
        f.setText(f.url_, nbsp() + nbsp());
        CHECK(f.adviceField("status") == "empty" && !f.enabled(f.save_), "js/nbsp-only: the JS-trimmed text is empty: disabled");
    }
    {   // edit: an added ASCII space is a change, sent exactly, canonicalised by C++
        Rig rig;
        rig.seed("p", "P", "local", "http://localhost:11434/v1");
        FormRig f(rig, engine, &advisor);
        CHECK(f.openEdit("p"), "js/edit-space: opens");
        f.setText(f.url_, QStringLiteral("http://localhost:11434/v1 "));
        CHECK(f.adviceField("status") == "valid" && f.adviceField("canonicalDiffers") == "true" && f.enabled(f.save_), "js/edit-space: a changed, valid address");
        CHECK(f.clickSave(), "js/edit-space: Save ran");
        CHECK(f.acceptedCount() == 1, "js/edit-space: exactly one signal");
        CHECK_TEXT(f.sentUrl(), QStringLiteral("http://localhost:11434/v1 "), "js/edit-space: the edit text is sent EXACTLY, untrimmed");
        CHECK(f.lastOk(), "js/edit-space: the controller accepted it");
        CHECK_BYTES(rig.stored("p").baseUrl, "http://localhost:11434/v1", "js/edit-space: C++ stored the canonical form");
    }
    {   // edit: an added NBSP is a change that is invalid, never unchanged
        Rig rig;
        rig.seed("p", "P", "local", "http://localhost:11434/v1");
        FormRig f(rig, engine, &advisor);
        CHECK(f.openEdit("p"), "js/edit-nbsp: opens");
        f.setText(f.url_, QStringLiteral("http://localhost:11434/v1") + nbsp());
        CHECK(f.adviceField("status") == "invalid" && f.adviceField("problem") == "bad-character", "js/edit-nbsp: invalid bad-character, not unchanged");
        CHECK(!f.enabled(f.save_) && f.clickSaveIsRefused(), "js/edit-nbsp: Save is disabled and a click emits nothing");
        CHECK(f.acceptedCount() == 0 && rig.stored("p").baseUrl == "http://localhost:11434/v1", "js/edit-nbsp: nothing changed");
    }
    {   // edit: an exact U+0000 / Unicode text is passed untouched (it is the field's text)
        Rig rig;
        rig.seed("p", "P", "local", embeddedNul());
        FormRig f(rig, engine, &advisor);
        const QString display = rig.display("p");
        CHECK(f.openEdit("p"), "js/edit-nul: opens");
        CHECK(f.adviceField("status") == "unchanged" && f.enabled(f.save_), "js/edit-nul: unchanged (the visible text equals the snapshot)");
        f.setText(f.name_, QStringLiteral("Renamed"));
        CHECK(f.clickSave(), "js/edit-nul: Save ran");
        CHECK_TEXT(f.sentUrl(), display, "js/edit-nul: the emitted text is the exact visible text including U+0000");
        CHECK(f.acceptedCount() == 1, "js/edit-nul: exactly one signal");
    }
}

// ================================================================================================================================
// U1-legacy
// ================================================================================================================================

void u1Legacy(QQmlEngine& engine)
{
    ProviderAddressAdvisor advisor;
    int n = 0;
    for (const bool passKind : {true, false}) {
        for (const Legacy& legacy : legacyAddresses()) {
            const std::string label = std::string("legacy/") + (passKind ? "kind" : "type-only") + "/" + legacy.label;
            Rig rig;
            const std::string id = "f" + std::to_string(++n);
            rig.seed(id, "Legacy", legacy.kind, legacy.bytes, std::string("provider:") + id);
            const Provider before = rig.stored(id);
            const QString display = rig.display(id);

            FormRig f(rig, engine, &advisor, passKind);
            CHECK(f.openEdit(id), label + ": the edit form opens (opened)");
            CHECK_TEXT(f.text(f.url_), display, label + ": the field shows the displayed text");
            CHECK(f.form_->property("originalKind").toString() == q(legacy.kind), label + ": the kind snapshot is the record's kind");
            CHECK(f.adviceField("status") == "unchanged" && f.adviceField("saveAllowed") == "true", label + ": the advice is unchanged / allowed");
            f.setText(f.name_, QStringLiteral("Renamed"));
            CHECK_TEXT(f.text(f.url_), display, label + ": the address field is not touched by a name edit");
            const bool saveEnabled = f.enabled(f.save_);
            CHECK(saveEnabled, label + ": Save is enabled for an untouched address");
            if (!saveEnabled) continue;   // never click a disabled control
            CHECK(f.clickSave(), label + ": the real Save handler ran and the dialog closed");
            CHECK(f.acceptedCount() == 1 && f.lastEdit(), label + ": exactly one edit was emitted");
            CHECK_TEXT(f.sentUrl(), display, label + ": the emitted address is the displayed text (no trim)");
            CHECK(f.lastOk(), label + ": the controller accepted it, code=" + rig.lastCode());
            const Provider after = rig.stored(id);
            CHECK_BYTES(after.baseUrl, legacy.bytes, label + ": the stored RAW address bytes");
            CHECK(after.name == "Renamed" && after.kind == before.kind, label + ": the name changed, the kind did not");
            CHECK(after.credentialReference == before.credentialReference, label + ": the opaque reference is preserved");
        }
    }

    {   // the record changes AFTER the form was opened: the snapshot advice stays, the real save decides on the CURRENT bytes
        Rig rig;
        rig.seed("m1", "M1", "local", "ftp://legacy", std::string("provider:m1"));
        FormRig f(rig, engine, &advisor);
        CHECK(f.openEdit("m1"), "boundary/a: opens");
        CHECK(f.adviceField("status") == "unchanged" && f.adviceField("legacyInvalid") == "true", "boundary/a: the advice describes the snapshot");
        const auto other = rig.catalog.updateProvider({"m1", "M1", "local", "http://localhost:9/other", std::string("provider:m1")});
        CHECK(other.success(), "boundary/a: another caller changed the record after the form was opened");
        f.setText(f.name_, QStringLiteral("Renamed"));
        CHECK(f.enabled(f.save_) && f.adviceField("status") == "unchanged", "boundary/a: the form still follows the snapshot: enabled / unchanged");
        CHECK(f.clickSave(), "boundary/a: Save ran");
        CHECK(!f.lastOk() && rig.lastCode() == "provider.address_invalid", "boundary/a: the real update judged the old text against the CURRENT record and refused, code " + rig.lastCode());
        CHECK_BYTES(rig.stored("m1").baseUrl, "http://localhost:9/other", "boundary/a: the other edit is not overwritten");
        CHECK(rig.stored("m1").name == "M1", "boundary/a: nothing else changed");
    }
    {
        Rig rig;
        rig.seed("m2", "M2", "local", "HTTP://LOCALHOST/V1", std::string("provider:m2"));
        FormRig f(rig, engine, &advisor);
        CHECK(f.openEdit("m2"), "boundary/b: opens");
        CHECK(f.adviceField("status") == "unchanged" && f.adviceField("legacyInvalid") == "false", "boundary/b: unchanged, acceptable legacy");
        const auto other = rig.catalog.updateProvider({"m2", "M2", "local", "http://localhost:9/other", std::string("provider:m2")});
        CHECK(other.success(), "boundary/b: another caller changed the record");
        f.setText(f.name_, QStringLiteral("Renamed"));
        CHECK(f.clickSave(), "boundary/b: Save ran");
        CHECK(f.lastOk(), "boundary/b: the real update accepted the text");
        CHECK_BYTES(rig.stored("m2").baseUrl, "http://localhost/V1",
            "boundary/b: the CANONICAL form of the old text was written over the other edit - the hint cannot see this, only the real update decides (no CAS is promised)");
    }
}

// ================================================================================================================================
// U2-hints
// ================================================================================================================================

struct InvalidCase {
    const char* token;
    const char* input;
    const char* text;
};

void u2Hints(QQmlEngine& engine)
{
    ProviderAddressAdvisor advisor;
    Rig rig;
    rig.seed("u", "U", "local", "http://localhost:11434/v1");
    rig.seed("g", "G", "local", "ftp://x");
    rig.seed("n", "N", "local", "HTTP://LOCALHOST/");
    FormRig f(rig, engine, &advisor);
    CHECK(f.openCreate(), "hints: create opens");
    f.setType(1);   // OpenAI-compatible: no automatic preset

    {   // valid
        f.setText(f.url_, QStringLiteral("http://localhost:11434/v1"));
        const Shown s = shown(f);
        CHECK(f.adviceField("status") == "valid" && f.adviceField("code").isEmpty() && f.adviceField("hintId") == "valid", "hints/valid: status / code / hintId");
        CHECK(s.hintVisible && s.text == kTextValid, "hints/valid: the fixed sentence is shown");
        CHECK(s.loopback && !s.canonicalVisible && !s.pathEmptyVisible, "hints/valid: the loopback sentence, no canonical line, no path line");
        CHECK(s.requirementVisible && s.requirement == kReqOptional, "hints/valid: the key requirement is optional");
        CHECK(s.serverNote, "hints/valid: the local-server preparation line is shown for a configurable kind");
    }
    {   // valid, canonical differs: shown separately, the field is not rewritten
        const QString typed = QStringLiteral("HTTP://LOCALHOST:11434/v1/");
        f.setText(f.url_, typed);
        const Shown s = shown(f);
        CHECK(f.adviceField("hintId") == "valid-canonical" && s.text == kTextCanonical, "hints/canonical: the fixed sentence");
        CHECK(s.canonicalVisible && s.canonical == kPreset, "hints/canonical: the canonical form is shown on its own line");
        CHECK_TEXT(f.text(f.url_), typed, "hints/canonical: the field keeps what the user typed");
    }
    {   // path-empty
        f.setText(f.url_, QStringLiteral("http://127.0.0.1"));
        const Shown s = shown(f);
        CHECK(f.adviceField("status") == "valid" && s.pathEmptyVisible && !s.canonicalVisible, "hints/path-empty: the path hint is shown, canonical equals the text");
    }
    {   // empty
        f.setText(f.url_, QString());
        const Shown s = shown(f);
        CHECK(f.adviceField("status") == "empty" && f.adviceField("code") == "provider.address_invalid" && f.adviceField("hintId") == "empty", "hints/empty: status / code / hintId");
        CHECK(s.text == kTextEmpty && s.loopback && !s.canonicalVisible && !s.pathEmptyVisible, "hints/empty: sentence and the loopback line");
        CHECK(s.serverNote, "hints/empty: the preparation line is shown before any address is entered");
    }
    {   // policy
        f.setText(f.url_, QStringLiteral("http://192.168.0.7:1234/v1"));
        const Shown s = shown(f);
        CHECK(f.adviceField("status") == "policy_refused" && f.adviceField("code") == "provider.address_policy_refused" && f.adviceField("hintId") == "policy-refused",
            "hints/policy: status / code / hintId");
        CHECK(s.text == kTextPolicy && !s.loopback, "hints/policy: the refusal sentence is the loopback explanation and it is shown once");
        CHECK(s.serverNote, "hints/policy: the preparation line does not depend on the address verdict");
    }

    static const InvalidCase invalidCases[] = {
        {"too-long", "", "This is not a valid address: it is too long."},   // input is built below
        {"bad-character", "http://local host/", "This is not a valid address: it contains a space, a control character or a character that is not ASCII."},
        {"backslash", "http://localhost\\v1", "This is not a valid address: it contains a backslash."},
        {"percent", "http://localhost/%2e", "This is not a valid address: it contains a percent sign."},
        {"scheme", "ftp://localhost/", "This is not a valid address: it must start with http:// or https://."},
        {"query-or-fragment", "http://localhost/v1?x=1", "This is not a valid address: it contains a query or a fragment."},
        {"userinfo", "http://user:SECRETSENTINEL@localhost/", "This is not a valid address: it contains a user name or a password."},
        {"host", "http:///v1", "This is not a valid address: the host name is not valid."},
        {"ipv4-form", "http://127.0.0/", "This is not a valid address: the IPv4 address is not valid."},
        {"ipv6", "http://[::1/", "This is not a valid address: the IPv6 address is not valid."},
        {"port", "http://localhost:0/", "This is not a valid address: the port is not valid."},
        {"path-dot-segment", "http://localhost/a/../b", "This is not a valid address: the path contains a . or .. segment."},
        {"empty-path-segment", "http://localhost/a//b", "This is not a valid address: the path contains an empty segment."},
        {"path-character", "http://localhost/a,b", "This is not a valid address: the path contains a character that is not allowed."},
    };
    for (const InvalidCase& item : invalidCases) {
        QString input = lit(item.input);
        if (std::string(item.token) == "too-long") input = QStringLiteral("http://localhost/") + QString(2100, QLatin1Char('a'));
        f.setText(f.url_, input);
        const Shown s = shown(f);
        const std::string label = std::string("hints/invalid/") + item.token;
        CHECK(f.adviceField("status") == "invalid" && f.adviceField("code") == "provider.address_invalid" && f.adviceField("problem") == lit(item.token),
            label + ": status / code / problem token");
        CHECK(f.adviceField("hintId") == QStringLiteral("invalid.") + lit(item.token), label + ": hintId is invalid.<token>");
        CHECK(s.text == lit(item.text) && s.loopback && !s.canonicalVisible, label + ": the fixed reason sentence and the loopback line");
        CHECK(s.serverNote, label + ": the preparation line is shown");
        CHECK(!s.text.contains(QStringLiteral("SECRETSENTINEL")), label + ": the secret-like input is not echoed");
        CHECK_TEXT(f.text(f.url_), input, label + ": the field is never rewritten");
    }

    {   // rich-text-like input: only the fixed sentence is shown, as plain text, and nothing is rewritten
        const QString markup = QStringLiteral("<b>bold</b><img src=x onerror=1>");
        f.setText(f.url_, markup);
        const Shown s = shown(f);
        CHECK(f.adviceField("status") == "invalid" && f.adviceField("problem") == "bad-character", "hints/rich: invalid");
        CHECK(!s.text.contains(QLatin1Char('<')) && !s.text.contains(QStringLiteral("bold")), "hints/rich: the sentence carries no part of the input");
        CHECK_TEXT(f.text(f.url_), markup, "hints/rich: the field keeps the input");
        int plain = 0;
        int others = 0;
        for (QObject* child : f.hint("providerAddressHint")->findChildren<QObject*>()) {
            const QVariant format = child->property("textFormat");
            if (!format.isValid()) continue;
            if (format.toInt() == static_cast<int>(Qt::PlainText)) ++plain;
            else ++others;
        }
        CHECK(plain >= 6 && others == 0, "hints/rich: every text of the hint is Text.PlainText (" + std::to_string(plain) + " plain, " + std::to_string(others) + " other)");
    }

    // unknown kind: the combo cannot produce it; a standalone REAL hint shows the advisor's map for it
    f.setStandaloneAdvice(QVariant::fromValue(advisor.inspect(QStringLiteral("weird"), QStringLiteral("http://localhost/"), QString(), QString(), false)));
    {
        const QObject* standalone = f.rootChild("standaloneHint");
        QObject* text = standalone->findChild<QObject*>(QStringLiteral("providerAddressHintText"));
        QObject* requirement = standalone->findChild<QObject*>(QStringLiteral("providerAddressRequirement"));
        QObject* loopback = standalone->findChild<QObject*>(QStringLiteral("providerAddressLoopbackNote"));
        CHECK(text != nullptr && requirement != nullptr && loopback != nullptr, "hints/unknown: the standalone hint has its parts");
        if (text != nullptr && requirement != nullptr && loopback != nullptr) {
            CHECK(f.text(text) == kTextUnknown, "hints/unknown: the fixed unknown-kind sentence");
            CHECK(f.text(requirement) == kReqUnknown && f.visible(requirement), "hints/unknown: the key requirement is unknown");
            CHECK(!f.visible(loopback), "hints/unknown: no loopback sentence for a kind that has no address");
            CHECK(!f.visible(standalone->findChild<QObject*>(QStringLiteral("providerAddressServerNote"))), "hints/unknown: no local-server line for an unknown kind");
        }
        f.setStandaloneAdvice(QVariant());
        CHECK(!f.visible(f.rootChild("standaloneHint")), "hints/unknown: a null advice hides the standalone hint (and raises no warning)");
        f.setStandaloneAdvice(QVariant::fromValue(QVariantMap()));
        CHECK(!f.visible(f.rootChild("standaloneHint")), "hints/unknown: an empty map hides it as well");
    }

    // cloud
    f.setType(0);
    f.setText(f.url_, QStringLiteral("whatever"));
    {
        const Shown s = shown(f);
        CHECK(f.adviceField("status") == "not_applicable" && f.adviceField("hintId") == "not-applicable", "hints/cloud: status / hintId");
        CHECK(s.text == kTextNotApplicable && !s.loopback && !s.canonicalVisible && !s.pathEmptyVisible, "hints/cloud: sentence, no loopback line, no canonical");
        CHECK(!s.serverNote, "hints/cloud: no local-server line for a fixed-endpoint kind");
        CHECK(s.requirementVisible && s.requirement == kReqRequired, "hints/cloud: a key is required");
    }
    CHECK(f.clickCancel(), "hints: Cancel closes the create form");

    // unchanged and unchanged-legacy
    CHECK(f.openEdit("u"), "hints/unchanged: edit opens");
    {
        const Shown s = shown(f);
        CHECK(f.adviceField("status") == "unchanged" && f.adviceField("hintId") == "unchanged" && s.text == kTextUnchanged, "hints/unchanged: sentence");
        CHECK(s.loopback && !s.canonicalVisible && !s.pathEmptyVisible, "hints/unchanged: loopback line only");
        CHECK(s.serverNote, "hints/unchanged: an edit of a configurable provider shows the preparation line too");
    }
    CHECK(f.clickCancel(), "hints/unchanged: Cancel");
    CHECK(f.openEdit("g"), "hints/legacy: edit opens");
    {
        const Shown s = shown(f);
        CHECK(f.adviceField("status") == "unchanged" && f.adviceField("hintId") == "unchanged-legacy" && f.adviceField("legacyInvalid") == "true" && s.text == kTextLegacy,
            "hints/legacy: the legacy warning sentence");
    }
    CHECK(f.clickCancel(), "hints/legacy: Cancel");
    CHECK(f.openEdit("n"), "hints/unchanged-path: edit opens");
    {
        const Shown s = shown(f);
        CHECK(f.adviceField("status") == "unchanged" && f.adviceField("pathEmpty") == "true" && s.pathEmptyVisible && !s.canonicalVisible,
            "hints/unchanged-path: path-empty is shown for an acceptable unchanged address, canonical is not");
        CHECK(f.acceptedCount() == 0 && rig.count() == 3, "hints: viewing advice emitted nothing and changed no record");
    }
}

// ================================================================================================================================
// U2-null / lifetime / layout
// ================================================================================================================================

void u2Null(QQmlEngine& engine)
{
    ProviderAddressAdvisor advisor;
    {   // advisor = null: the earlier predicate and texts, the new elements hidden
        Rig rig;
        rig.seed("e", "Empty legacy", "local", "");
        rig.seed("k", "Cloud", "openai", "https://api.openai.com/v1");
        FormRig f(rig, engine, nullptr);
        CHECK(f.openCreate(), "null/create: opens");
        CHECK(!f.visible(f.hint("providerAddressHint")) && !f.visible(f.ollama_), "null/create: no address hint and no preset button");
        CHECK(!f.enabled(f.save_), "null/create: nothing entered: disabled");
        f.setText(f.name_, QStringLiteral("N"));
        f.setText(f.url_, QStringLiteral("   "));
        CHECK(!f.enabled(f.save_), "null/create: whitespace-only address: disabled");
        f.setText(f.url_, QStringLiteral("x"));
        CHECK(f.enabled(f.save_), "null/create: any non-empty trimmed text enables Save (no advisor validation)");
        f.setType(3);
        CHECK_TEXT(f.text(f.url_), QStringLiteral("x"), "null/create: Local does not touch the text");
        f.setText(f.url_, QString());
        f.setType(0);
        f.setType(3);
        CHECK(f.text(f.url_).isEmpty(), "null/create: no automatic preset without an advisor");
        CHECK(!f.form_->property("advice").isValid() || f.form_->property("advice").isNull(), "null/create: no advice");
        {   // the earlier example text without an advisor, and no preparation line (the hint is hidden as a whole)
            QObject* placeholder = f.control("providerBaseUrlPlaceholder");
            f.setText(f.url_, QString());
            CHECK(f.text(placeholder).startsWith(QStringLiteral("https://")) && !f.visible(f.hint("providerAddressServerNote")), "null/create: the earlier cloud example and no local-server line");
        }
        CHECK(!f.textsContaining(f.form_, QStringLiteral("Credentials are disabled until a secure OS credential-store adapter")).isEmpty()
                && f.visible(f.textsContaining(f.form_, QStringLiteral("Credentials are disabled until a secure OS credential-store adapter")).first()),
            "null/create: the earlier credential sentence is still shown");
        CHECK(!f.textsContaining(f.form_, QStringLiteral("Secure credentials will be configured separately in a later stage")).isEmpty(),
            "null/create: the earlier header sentence is kept");
        CHECK(f.clickCancel(), "null/create: Cancel");

        CHECK(f.openEdit("e"), "null/edit: opens");
        CHECK(f.enabled(f.save_), "null/edit: an untouched empty legacy address: enabled (earlier rule)");
        f.setType(1);
        CHECK(f.enabled(f.save_), "null/edit: a kind change with the same text keeps the earlier rule (enabled: baseUrlUnchanged)");
        f.setText(f.url_, QStringLiteral("   "));
        CHECK(!f.enabled(f.save_), "null/edit: changed to whitespace: disabled");
        CHECK(f.clickCancel(), "null/edit: Cancel");
        CHECK(f.acceptedCount() == 0 && rig.count() == 2, "null: nothing emitted, nothing created");
    }
    {   // the credential input stays hidden and disabled; the new text replaces the old claim only with an advisor
        Rig rig;
        FormRig f(rig, engine, &advisor);
        CHECK(f.openCreate(), "credential: opens");
        QObject* password = nullptr;
        for (QObject* child : f.form_->findChildren<QObject*>()) {
            const QVariant echo = child->property("echoMode");
            if (echo.isValid() && echo.toInt() == 2) password = child;   // TextInput.Password
        }
        CHECK(password != nullptr, "credential: the password input exists");
        if (password != nullptr) CHECK(!f.enabled(password) && !f.visible(password), "credential: disabled and not visible");
        CHECK(f.textsContaining(f.form_, QStringLiteral("Credentials are disabled until a secure OS credential-store adapter")).isEmpty()
                || !f.visible(f.textsContaining(f.form_, QStringLiteral("Credentials are disabled until a secure OS credential-store adapter")).first()),
            "credential: with an advisor the old 'adapter not available' claim is not shown");
        CHECK(!f.textsContaining(f.form_, QStringLiteral("set in a separate credential dialog")).isEmpty(), "credential: the header names the separate dialog");
        const Shown s = shown(f);
        CHECK(s.requirementVisible && s.requirement == kReqRequired, "credential: the hint says a key is required for OpenAI and where to set it");
        CHECK(f.acceptedCount() == 0, "credential: nothing was emitted");
    }
    {   // replace the advisor with null and back: no stale advice
        Rig rig;
        rig.seed("p", "P", "local", "http://localhost:11434/v1");
        FormRig f(rig, engine, &advisor);
        CHECK(f.openEdit("p"), "replace: opens");
        f.setText(f.url_, QStringLiteral("ftp://x"));
        CHECK(f.adviceField("status") == "invalid" && !f.enabled(f.save_), "replace: invalid with the advisor");
        f.setAdvisor(nullptr);
        CHECK(f.form_->property("advice").isNull() || !f.form_->property("advice").isValid(), "replace: advisor null: the advice is gone");
        CHECK(!f.visible(f.hint("providerAddressHint")) && !f.visible(f.ollama_), "replace: the hint and the preset button disappear");
        CHECK(f.enabled(f.save_), "replace: the earlier predicate applies (non-empty text): enabled");
        f.setAdvisor(&advisor);
        CHECK(f.adviceField("status") == "invalid" && !f.enabled(f.save_) && f.visible(f.hint("providerAddressHint")), "replace: a new advisor gives a fresh advice again");
        CHECK(f.acceptedCount() == 0 && rig.stored("p").baseUrl == "http://localhost:11434/v1", "replace: nothing changed");
    }
    {   // type change, edit/create switches and reopen leave no old advice; no side effects
        Rig rig;
        rig.seed("p", "P", "local", "http://localhost:11434/v1");
        FormRig f(rig, engine, &advisor);
        CHECK(f.openEdit("p"), "lifetime: edit opens");
        f.setText(f.url_, QStringLiteral("http://example.com"));
        CHECK(f.adviceField("status") == "policy_refused", "lifetime: a refused address in edit");
        f.setType(0);
        CHECK(f.adviceField("status") == "not_applicable", "lifetime: a kind change refreshes the advice");
        CHECK(f.clickCancel(), "lifetime: Cancel");
        CHECK(f.openCreate(), "lifetime: create opens");
        CHECK(f.adviceField("status") == "not_applicable" && shown(f).text == kTextNotApplicable, "lifetime: the create form shows ITS advice, nothing of the edit");
        f.setType(1);
        CHECK(f.adviceField("status") == "empty" && shown(f).text == kTextEmpty, "lifetime: empty create address: the empty advice");
        CHECK(f.clickCancel(), "lifetime: Cancel create");
        CHECK(f.openEdit("p"), "lifetime: edit opens again");
        CHECK(f.adviceField("status") == "unchanged" && shown(f).text == kTextUnchanged, "lifetime: reopened edit starts from the snapshot, not from the refused text");
        CHECK(f.clickCancel(), "lifetime: Cancel");
        CHECK(f.acceptedCount() == 0 && rig.failures.empty() && rig.count() == 1, "lifetime: no signal, no error, no create");
        CHECK_BYTES(rig.stored("p").baseUrl, "http://localhost:11434/v1", "lifetime: the record is untouched");
    }
}

void checkReachable(FormRig& f, const std::string& label)
{
    const QRectF window = f.windowRect();
    for (QObject* button : {f.save_, f.cancel_}) {
        const QRectF rect = f.sceneRect(button);
        CHECK(window.contains(rect), label + ": " + button->objectName().toStdString() + " lies inside the window (" + std::to_string(rect.left()) + "," + std::to_string(rect.top())
            + " " + std::to_string(rect.width()) + "x" + std::to_string(rect.height()) + ")");
    }
    const QRectF dialog = f.popupRect();
    CHECK(dialog.top() >= 0 && dialog.bottom() <= window.bottom() + 0.5, label + ": the dialog does not exceed the window height");
    for (QObject* field : {f.name_, f.type_, f.url_}) {
        const QRectF rect = f.sceneRect(field);
        CHECK(window.contains(rect), label + ": " + field->objectName().toStdString() + " is reachable at the top of the form");
    }
}

void u2Layout(QQmlEngine& engine)
{
    ProviderAddressAdvisor advisor;
    for (const auto& size : {std::pair<int, int>(900, 760), std::pair<int, int>(800, 600)}) {
        const std::string label = "layout " + std::to_string(size.first) + "x" + std::to_string(size.second);
        Rig rig;
        rig.seed("p", "P", "local", "http://localhost:11434/v1");
        FormRig f(rig, engine, &advisor);
        f.resizeWindow(size.first, size.second);
        CHECK(f.openEdit("p"), label + ": edit opens");
        checkReachable(f, label + " unchanged");
        // the longest hint: invalid + loopback + requirement
        f.setText(f.url_, QStringLiteral("http://user:secret@localhost/v1?x=1"));
        checkReachable(f, label + " invalid");
        // the tallest content: valid with a differing canonical form and the path line
        f.setText(f.url_, QStringLiteral("  HTTP://LOCALHOST:80/  "));
        checkReachable(f, label + " canonical");
        CHECK(f.adviceField("status") == "valid" && f.enabled(f.save_), label + ": the canonical advice is valid and Save is enabled");
        // with the content taller than the viewport the form scrolls: the last hint line becomes visible
        QObject* scroller = f.control("providerFormScroller");
        const double contentHeight = scroller->property("contentHeight").toDouble();
        const double viewport = scroller->property("height").toDouble();
        scroller->setProperty("contentY", qMax(0.0, contentHeight - viewport));
        f.pump();
        QObject* requirement = f.hint("providerAddressRequirement");
        const QRectF reqRect = f.sceneRect(requirement);
        const QRectF scrollRect = f.sceneRect(scroller);
        CHECK(scrollRect.contains(QPointF(reqRect.center().x(), reqRect.center().y())), label + ": scrolled to the end, the last hint line is inside the visible viewport");
        // the real Save button is clickable in this window
        f.setText(f.name_, QStringLiteral("Renamed"));
        CHECK(f.enabled(f.save_), label + ": Save enabled");
        CHECK(f.clickSave(), label + ": the real Save click reaches the handler and closes the dialog");
        CHECK(f.acceptedCount() == 1 && f.lastOk(), label + ": exactly one edit was emitted and accepted");
        CHECK_BYTES(rig.stored("p").baseUrl, "http://localhost", label + ": C++ stored the canonical form of the typed text");
    }
}

// ================================================================================================================================

void runScenario(const char* name, QQmlEngine& engine, void (*scenario)(QQmlEngine&))
{
    try {
        scenario(engine);
    } catch (const ScenarioAbort&) {
        // already recorded as a fixture fault
    } catch (const std::exception& error) {
        fixtureFault(std::string(name) + ": exception: " + error.what());
    } catch (...) {
        fixtureFault(std::string(name) + ": unknown exception");
    }
}

// ---- R1 control: the SAME cleanup path (the FormRig destructor) with a short bound and a local fault sink ----------------------------

void cleanupControl(QQmlEngine& engine)
{
    ProviderAddressAdvisor advisor;
    {   // normal cleanup of a form that is still open: it closes in time, no fault, the objects are gone
        std::vector<std::string> faults;
        QPointer<QObject> owner;
        QPointer<QQuickWindow> window;
        {
            Rig rig;
            FormRig f(rig, engine, &advisor);
            f.setCleanupAuditForTest(5s, [&](const std::string& what) { faults.push_back(what); }, {});
            CHECK(f.openCreate(), "R1 normal: the form opens and is left open for the destructor");
            owner = f.ownerGuard();
            window = f.windowGuard();
            CHECK(!owner.isNull() && !window.isNull(), "R1 normal: the objects exist before the destructor");
        }
        CHECK(faults.empty(), "R1 normal: a normal cleanup reports no fault (" + std::to_string(faults.size()) + ")");
        CHECK(owner.isNull() && window.isNull(), "R1 normal: the QML owner and the window are destroyed");
    }
    {   // the form never reports closed: bounded wait, exactly ONE fault into the local sink, objects destroyed anyway
        std::vector<std::string> faults;
        QPointer<QObject> owner;
        QPointer<QQuickWindow> window;
        {
            Rig rig;
            FormRig f(rig, engine, &advisor);
            f.setCleanupAuditForTest(100ms, [&](const std::string& what) { faults.push_back(what); }, [] { return false; });
            owner = f.ownerGuard();
            window = f.windowGuard();
        }
        CHECK(faults.size() == 1, "R1 timeout: exactly one cleanup fault (" + std::to_string(faults.size()) + ")");
        CHECK(!faults.empty() && faults.front().find("did not close within 100 ms") != std::string::npos, "R1 timeout: the fault names the timeout and the bound");
        CHECK(owner.isNull() && window.isNull(), "R1 timeout: the QML owner and the window are destroyed after the fault");
    }
    {   // the same timeout while the scope is left through an exception: one fault, no exception out of the destructor, objects destroyed
        std::vector<std::string> faults;
        QPointer<QObject> owner;
        QPointer<QQuickWindow> window;
        bool caught = false;
        try {
            Rig rig;
            FormRig f(rig, engine, &advisor);
            f.setCleanupAuditForTest(100ms, [&](const std::string& what) { faults.push_back(what); }, [] { return false; });
            owner = f.ownerGuard();
            window = f.windowGuard();
            throw std::runtime_error("R1 control: leave the scope through an exception");
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(caught, "R1 exception: the original exception reached the handler (the destructor threw nothing)");
        CHECK(faults.size() == 1, "R1 exception: exactly one cleanup fault (" + std::to_string(faults.size()) + ")");
        CHECK(owner.isNull() && window.isNull(), "R1 exception: the QML owner and the window are destroyed");
    }
    CHECK(g_faults == 0, "R1: none of the controlled faults reached the run's fixture-fault counter");
}

// ---- R2: ONE guard owns the install and the restore of the Qt message handler; the collection is thread-safe ---------------------------

std::mutex g_handlerMutex;
std::vector<std::shared_ptr<WarningLog>> g_handlerSinks;   // the innermost guard is last
QtMessageHandler g_baseHandler = nullptr;                    // the handler that was installed before the OUTERMOST guard

// May be called from any thread, concurrently. It takes copies under the mutex and works on the copies afterwards: it calls no QObject, waits
// for no owner, holds no lock while the earlier handler runs, and the log it writes to stays alive through its own shared_ptr.
void guardedHandler(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    std::shared_ptr<WarningLog> sink;
    QtMessageHandler base = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_handlerMutex);
        if (!g_handlerSinks.empty()) sink = g_handlerSinks.back();
        base = g_baseHandler;
    }
    if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg) {
        if (sink) sink->add(message);   // collected AND (for the aggregate) printed: diagnostics are never dropped
        return;
    }
    if (base != nullptr) base(type, context, message);
}

class MessageGuard {
public:
    explicit MessageGuard(std::shared_ptr<WarningLog> sink)
    {
        std::lock_guard<std::mutex> lock(g_handlerMutex);
        const bool outermost = g_handlerSinks.empty();
        g_handlerSinks.push_back(std::move(sink));
        if (outermost) g_baseHandler = qInstallMessageHandler(guardedHandler);
    }
    ~MessageGuard()
    {
        std::lock_guard<std::mutex> lock(g_handlerMutex);
        g_handlerSinks.pop_back();
        if (g_handlerSinks.empty()) {
            qInstallMessageHandler(g_baseHandler);   // restores the earlier handler (also when this scope is left by an exception)
            g_baseHandler = nullptr;
        }
    }
    MessageGuard(const MessageGuard&) = delete;
    MessageGuard& operator=(const MessageGuard&) = delete;
};

std::atomic<int> g_probeMessages {0};
void probeHandler(QtMsgType, const QMessageLogContext&, const QString&) { ++g_probeMessages; }

// A warning raised while the guarded scope unwinds.
struct NoisyScope {
    ~NoisyScope() { qWarning("R2 control: warning raised while the guarded scope unwinds"); }
};

void collectorControls()
{
    {   // two joined threads send a fixed number of warnings through the REAL installed handler; a reader polls the log meanwhile
        constexpr int kPerThread = 300;
        const auto local = std::make_shared<WarningLog>(false);
        {
            MessageGuard guard(local);
            std::atomic<int> finished {0};
            const auto sender = [&finished](const char* tag) {
                for (int i = 0; i < kPerThread; ++i) qWarning("R2 control %s %d", tag, i);
                ++finished;
            };
            std::jthread a(sender, "A");
            std::jthread b(sender, "B");   // joined before the guard is destroyed (declared after it)
            int last = 0;
            bool monotonic = true;
            while (finished.load() < 2) {
                const int now = local->count();   // a reader racing the writers: always a consistent, never shrinking count
                monotonic = monotonic && now >= last;
                last = now;
                std::this_thread::yield();
            }
            CHECK(monotonic, "R2 threads: the reader polling during the sends saw a never-shrinking count");
        }
        const QStringList all = local->snapshot();
        QSet<QString> unique;
        for (const QString& message : all) unique.insert(message);
        CHECK(all.size() == 2 * kPerThread, "R2 threads: every message was recorded (" + std::to_string(all.size()) + " of " + std::to_string(2 * kPerThread) + ")");
        bool complete = unique.size() == 2 * kPerThread;
        for (const char* tag : {"A", "B"})
            for (int i = 0; i < kPerThread; ++i) complete = complete && unique.contains(QStringLiteral("R2 control %1 %2").arg(QString::fromLatin1(tag)).arg(i));
        CHECK(complete, "R2 threads: each expected message exists exactly once");
    }
    {   // a scope left by an exception: the earlier handler is restored (observed by what it receives), the warning of the cleanup is recorded
        g_probeMessages = 0;
        const QtMessageHandler original = qInstallMessageHandler(probeHandler);
        const auto local = std::make_shared<WarningLog>(false);
        bool caught = false;
        try {
            MessageGuard guard(local);
            NoisyScope noisy;   // destroyed during the unwinding, while the guard is still installed
            throw std::runtime_error("R2 control: leave the guarded scope through an exception");
        } catch (const std::runtime_error&) {
            caught = true;
        }
        const int duringGuard = g_probeMessages.load();
        qWarning("R2 control: sent after the guard");
        const int afterGuard = g_probeMessages.load();
        qInstallMessageHandler(original);
        CHECK(caught, "R2 exception: the exception left the guarded scope");
        CHECK(duringGuard == 0, "R2 exception: while the guard was installed the earlier handler received nothing");
        CHECK(afterGuard == 1, "R2 exception: after the guard the earlier handler is installed again and receives the next message");
        CHECK(local->count() == 1 && local->snapshot().front().contains(QStringLiteral("unwinds")),
            "R2 exception: the warning raised during the unwinding was recorded by the guard's log");
    }
}

// A nested guard collects into ITS log and does not touch the aggregate.
void nestedGuardControl()
{
    const int before = g_qmlWarnings->count();
    const auto local = std::make_shared<WarningLog>(false);
    {
        MessageGuard inner(local);
        qWarning("R2 control: nested warning");
    }
    CHECK(local->count() == 1, "R2 nested: the inner guard recorded the warning");
    CHECK(g_qmlWarnings->count() == before, "R2 nested: the aggregate of the run was not polluted");
}

} // namespace

int uiChecks() { return g_checks; }
int uiFailures() { return g_failures; }
int uiFixtureFaults() { return g_faults; }
int uiQmlWarnings() { return g_qmlWarnings->count(); }

void runProviderConnectionUiTests()
{
    collectorControls();   // R2 controls on an empty handler stack (they install and restore their own guards)

    // The guard lives for the whole run: the engine is destroyed BEFORE it, so a warning of the engine's own teardown is still collected.
    MessageGuard guard(g_qmlWarnings);
    nestedGuardControl();
    {
        QQmlEngine engine;
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [](const QList<QQmlError>& warnings) {
            for (const auto& warning : warnings) g_qmlWarnings->add(warning.toString());
        });

        runScenario("R1-cleanup-control", engine, cleanupControl);
        runScenario("L1-6e-page-tests", engine, runProviderConnectionPageTests);
        runScenario("U1-presets", engine, u1Presets);
        runScenario("U1-save-create", engine, u1SaveCreate);
        runScenario("U1-save-cloud-d10", engine, u1SaveCloudD10);
        runScenario("U1-js", engine, u1Js);
        runScenario("U1-legacy", engine, u1Legacy);
        runScenario("U2-hints", engine, u2Hints);
        runScenario("U2-null", engine, u2Null);
        runScenario("U2-layout", engine, u2Layout);
    }
    // the aggregate is never reset: the controls above wrote to their own logs
    check(g_qmlWarnings->count() == 0, "no QML warning was emitted (" + std::to_string(g_qmlWarnings->count()) + ")", __LINE__);
}
