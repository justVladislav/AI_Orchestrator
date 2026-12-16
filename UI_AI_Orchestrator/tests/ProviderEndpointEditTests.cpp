// L1-3c: the Qt boundary of editing a provider address - the REAL ProviderCatalogController over the REAL
// ProviderCatalogService and in-memory repositories, and the REAL ProviderFormDialog.qml (its Save handler, its
// enabled predicate, openForEdit/openForCreate) in a minimal QML host. No BackendBridge, no database, no OS keychain,
// no network, no provider. Legacy rows are seeded straight into the repository (createProvider would now validate).
//
// What is proved: while the displayed address text is unchanged, the exact stored std::string bytes survive an unrelated
// edit (empty, invalid, non-canonical, non-UTF-8, embedded NUL, non-loopback); a really changed text is judged by the
// Application; the form never trims an edited address and does not block renaming an untouched empty legacy address.
//
// Checks do not abort: every failure is printed with its own label and the exit code is 1 when any failed.
#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/ui/ProviderCatalogController.hpp>

#include "../test_support/PopupTestSupport.hpp"

#include <QAbstractItemModel>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QList>
#include <QMetaObject>
#include <QMouseEvent>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using ai::application::Provider;
using ai::ui::test_support::waitForCondition;
using ai::ui::test_support::waitForPopupOpened;

int g_checks = 0;
int g_failures = 0;
QStringList g_qmlWarnings;

void check(bool ok, const std::string& what, int line)
{
    ++g_checks;
    if (ok) return;
    ++g_failures;
    std::fprintf(stderr, "[provider-endpoint-edit] FAILED (line %d): %s\n", line, what.c_str());
    std::fflush(stderr);
}
#define CHECK(condition, what) check(static_cast<bool>(condition), (what), __LINE__)

[[noreturn]] void fatal(const std::string& what)
{
    std::fprintf(stderr, "[provider-endpoint-edit] FATAL: %s\n", what.c_str());
    std::fflush(stderr);
    std::exit(2);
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

// Byte-exact, length-aware comparison (never a C-string comparison).
void checkBytes(const std::string& actual, const std::string& expected, const std::string& label, int line)
{
    check(actual == expected && actual.size() == expected.size(),
        label + ": expected " + std::to_string(expected.size()) + " bytes [" + hex(expected) + "], got "
            + std::to_string(actual.size()) + " bytes [" + hex(actual) + "]", line);
}
#define CHECK_BYTES(actual, expected, label) checkBytes((actual), (expected), (label), __LINE__)

void checkText(const QString& actual, const QString& expected, const std::string& label, int line)
{
    check(actual == expected && actual.size() == expected.size(),
        label + ": expected " + std::to_string(expected.size()) + " UTF-16 units [" + expected.toUtf8().toHex().toStdString()
            + "], got " + std::to_string(actual.size()) + " units [" + actual.toUtf8().toHex().toStdString() + "]", line);
}
#define CHECK_TEXT(actual, expected, label) checkText((actual), (expected), (label), __LINE__)

QString q(const std::string& value) { return QString::fromStdString(value); }

// ---- the legacy addresses of the matrix ---------------------------------------------------------------------------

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

// ---- the rig: real controller over real service over in-memory repositories ---------------------------------------

struct Rig {
    ai::application::InMemoryProviderRepository providers;
    ai::application::InMemoryModelRepository models;
    ai::application::ProviderCatalogService catalog {providers, models};
    ProviderCatalogController controller {catalog};
    std::vector<std::pair<std::string, std::string>> failures; // (code, message) of operationFailed

    Rig()
    {
        QObject::connect(&controller, &ProviderCatalogController::operationFailed, &controller,
            [this](const QString& code, const QString& message) {
                failures.emplace_back(code.toStdString(), message.toStdString());
            });
    }

    static std::chrono::system_clock::time_point seededCreatedAt() { return std::chrono::system_clock::time_point {std::chrono::seconds(1700000000)}; }
    static std::chrono::system_clock::time_point seededUpdatedAt() { return std::chrono::system_clock::time_point {std::chrono::seconds(1700000100)}; }

    void seed(const std::string& id, const std::string& name, const std::string& kind, const std::string& baseUrl,
        std::optional<std::string> reference = std::nullopt, bool enabled = true)
    {
        Provider provider;
        provider.id = id;
        provider.name = name;
        provider.kind = kind;
        provider.baseUrl = baseUrl;
        provider.enabled = enabled;
        provider.credentialReference = std::move(reference);
        provider.createdAt = seededCreatedAt();
        provider.updatedAt = seededUpdatedAt();
        const auto inserted = providers.insert(std::move(provider));
        if (!inserted.success()) fatal("seeding a provider failed: " + id);
        controller.refresh();
    }

    Provider stored(const std::string& id) const
    {
        const auto found = catalog.findProvider(id);
        if (!found.success() || !found.value().has_value()) fatal("the stored provider is missing: " + id);
        return *found.value();
    }

    // The real source of the text QML sees: the model role "baseUrl".
    QString display(const std::string& id) const
    {
        QAbstractItemModel* model = const_cast<ProviderCatalogController&>(controller).providers();
        int role = -1;
        const auto names = model->roleNames();
        for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
            if (it.value() == "baseUrl") role = it.key();
        }
        int idRole = -1;
        for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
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
    std::uint32_t mutating(const std::string& id) const { return catalog.configGate().read(id).mutating; }
};

// Everything except the name, address and update time is untouched.
void checkRowUntouchedBesides(const Rig& rig, const std::string& id, const Provider& before, const std::string& label)
{
    const Provider after = rig.stored(id);
    CHECK(after.kind == before.kind, label + ": kind unchanged");
    CHECK(after.enabled == before.enabled, label + ": enabled unchanged");
    CHECK(after.credentialReference == before.credentialReference, label + ": credential reference unchanged");
    CHECK(after.createdAt == before.createdAt, label + ": createdAt unchanged");
    CHECK(rig.mutating(id) == 0, label + ": the gate holds no open mutation");
}

// ---- controller scenarios --------------------------------------------------------------------------------------------

// An unchanged displayed text keeps the exact stored bytes through a rename.
void testUnchangedDisplayKeepsBytes()
{
    int n = 0;
    for (const Legacy& legacy : legacyAddresses()) {
        const std::string label = "unchanged display / " + legacy.label;
        Rig rig;
        const std::string id = "p" + std::to_string(++n);
        rig.seed(id, "Legacy", legacy.kind, legacy.bytes, std::string("provider:") + id, /*enabled=*/false);
        const Provider before = rig.stored(id);
        const QString display = rig.display(id);
        CHECK_TEXT(display, q(legacy.bytes), label + ": the model role is QString::fromStdString(stored bytes)");

        const bool ok = rig.controller.updateProvider(q(id), QStringLiteral("Renamed"), q(legacy.kind), display);
        CHECK(ok, label + ": the rename succeeds");
        CHECK(rig.failures.empty() && rig.controller.lastError().isEmpty(), label + ": no error reported");
        const Provider after = rig.stored(id);
        CHECK_BYTES(after.baseUrl, legacy.bytes, label + ": stored address bytes");
        CHECK(after.name == "Renamed", label + ": the name changed");
        CHECK(after.updatedAt != before.updatedAt, label + ": the update time moved");
        checkRowUntouchedBesides(rig, id, before, label);
        CHECK_BYTES(rig.stored(id).baseUrl, legacy.bytes, label + ": and the refreshed model agrees");
    }
}

// A really changed text is judged by the Application and never replaced by the old bytes.
void testChangedTextIsJudgedByApplication()
{
    {   // valid loopback is canonicalised
        Rig rig;
        rig.seed("p", "Legacy", "local", nonUtf8(), std::string("provider:p"));
        const Provider before = rig.stored("p");
        const bool ok = rig.controller.updateProvider("p", "Legacy", "local", "HTTP://LOCALHOST:11434/v1/");
        CHECK(ok && rig.failures.empty(), "changed valid address: accepted");
        CHECK_BYTES(rig.stored("p").baseUrl, "http://localhost:11434/v1", "changed valid address: canonical form stored");
        checkRowUntouchedBesides(rig, "p", before, "changed valid address");
    }
    struct Refused { std::string label; std::string text; std::string code; };
    for (const Refused& refused : {
             Refused {"invalid scheme", "ftp://x/v1", "provider.address_invalid"},
             Refused {"query part", "http://127.0.0.1:11434/v1?x=1", "provider.address_invalid"},
             Refused {"non-loopback", "http://example.com/v1", "provider.address_policy_refused"},
             Refused {"spaces replacing an empty address", "   ", "provider.address_invalid"}}) {
        const std::string label = "changed address / " + refused.label;
        Rig rig;
        rig.seed("p", "Legacy", "local", nonUtf8(), std::string("provider:p"));
        const Provider before = rig.stored("p");
        const bool ok = rig.controller.updateProvider("p", "Other name", "local", q(refused.text));
        CHECK(!ok, label + ": refused");
        CHECK(rig.lastCode() == refused.code, label + ": typed code " + refused.code + ", got '" + rig.lastCode() + "'");
        CHECK(!rig.controller.lastError().isEmpty(), label + ": lastError is set");
        const Provider after = rig.stored("p");
        CHECK_BYTES(after.baseUrl, nonUtf8(), label + ": the row is not changed");
        CHECK(after.name == before.name && after.updatedAt == before.updatedAt, label + ": name and update time are not changed");
        checkRowUntouchedBesides(rig, "p", before, label);
    }
    {   // the empty legacy address replaced by spaces is a change, not an unchanged bypass
        Rig rig;
        rig.seed("p", "Legacy", "local", "");
        const bool ok = rig.controller.updateProvider("p", "Legacy", "local", " ");
        CHECK(!ok && rig.lastCode() == "provider.address_invalid", "empty legacy -> ' ' is judged, not bypassed");
        CHECK_BYTES(rig.stored("p").baseUrl, "", "empty legacy -> ' ': the row is not changed");
    }
    {   // an unknown provider keeps its old typed error
        Rig rig;
        const bool ok = rig.controller.updateProvider("absent", "N", "local", "http://127.0.0.1:1/v1");
        CHECK(!ok && rig.lastCode() == "provider.not_found", "unknown provider: provider.not_found");
    }
}

// A kind change with an unchanged displayed text still reaches the Application and its rules of the NEW kind.
void testKindChangeWithUnchangedDisplay()
{
    {   // cloud -> configurable with a non-loopback legacy address: refused
        Rig rig;
        rig.seed("p", "Cloud", "openai", "https://api.openai.com/v1", std::string("provider:p"));
        const Provider before = rig.stored("p");
        const bool ok = rig.controller.updateProvider("p", "Cloud", "local", rig.display("p"));
        CHECK(!ok && rig.lastCode() == "provider.address_policy_refused", "cloud -> local, non-loopback legacy: refused, got '" + rig.lastCode() + "'");
        CHECK(rig.stored("p").kind == "openai", "cloud -> local refused: the kind stays");
        CHECK_BYTES(rig.stored("p").baseUrl, "https://api.openai.com/v1", "cloud -> local refused: the bytes stay");
        checkRowUntouchedBesides(rig, "p", before, "cloud -> local refused");
    }
    {   // cloud -> configurable with an invalid legacy address: refused
        Rig rig;
        rig.seed("p", "Cloud", "openai", "not a url");
        const bool ok = rig.controller.updateProvider("p", "Cloud", "openai_compatible", rig.display("p"));
        CHECK(!ok && rig.lastCode() == "provider.address_invalid", "cloud -> compatible, invalid legacy: refused, got '" + rig.lastCode() + "'");
        CHECK(rig.stored("p").kind == "openai", "cloud -> compatible refused: the kind stays");
        CHECK_BYTES(rig.stored("p").baseUrl, "not a url", "cloud -> compatible refused: the bytes stay");
    }
    {   // cloud -> configurable with a valid non-canonical legacy address: canonicalised
        Rig rig;
        rig.seed("p", "Cloud", "openai", "HTTP://LOCALHOST:80/V1/");
        const bool ok = rig.controller.updateProvider("p", "Cloud", "openai_compatible", rig.display("p"));
        CHECK(ok && rig.failures.empty(), "cloud -> compatible, valid legacy: accepted");
        CHECK(rig.stored("p").kind == "openai_compatible", "cloud -> compatible: the kind changed");
        CHECK_BYTES(rig.stored("p").baseUrl, "http://localhost/V1", "cloud -> compatible: canonical form stored");
    }
    {   // configurable -> cloud keeps the legacy bytes (the cloud kind does not use the address)
        Rig rig;
        rig.seed("p", "Local", "local", "not a url", std::string("provider:p"));
        const bool ok = rig.controller.updateProvider("p", "Local", "openai", rig.display("p"));
        CHECK(ok && rig.failures.empty(), "local -> openai: accepted");
        CHECK(rig.stored("p").kind == "openai", "local -> openai: the kind changed");
        CHECK_BYTES(rig.stored("p").baseUrl, "not a url", "local -> openai: the bytes are kept");
    }
    {   // a cloud rename keeps every legacy byte, with the cloud semantics unchanged
        Rig rig;
        rig.seed("p", "Cloud", "openai", "  https://API.example.com/v1/ ");
        const bool ok = rig.controller.updateProvider("p", "Renamed", "openai", rig.display("p"));
        CHECK(ok, "cloud rename: accepted");
        CHECK_BYTES(rig.stored("p").baseUrl, "  https://API.example.com/v1/ ", "cloud rename: bytes kept");
    }
}

// ---- the real form -----------------------------------------------------------------------------------------------------

const char* kHarness = R"QML(
import QtQuick
import QtQuick.Controls
import UI_AI_Orchestrator

Item {
    id: root
    required property var catalog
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
            if (item && item.providerId === id)
                return {providerId: item.providerId, name: item.name, type: root.typeLabel(item.kind), baseUrl: item.baseUrl}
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
}
)QML";

class FormRig {
public:
    FormRig(Rig& rig, QQmlEngine& engine)
    {
        QQmlComponent component(&engine);
        component.setData(kHarness, QUrl(QStringLiteral("qrc:/provider-endpoint-edit/Harness.qml")));
        if (component.isError()) {
            for (const auto& error : component.errors())
                std::fprintf(stderr, "[provider-endpoint-edit] %s\n", error.toString().toUtf8().constData());
        }
        if (!component.isReady()) fatal("the form harness does not compile");
        owner_.reset(component.createWithInitialProperties(
            {{QStringLiteral("catalog"), QVariant::fromValue(static_cast<QObject*>(&rig.controller))}}));
        root_ = qobject_cast<QQuickItem*>(owner_.get());
        if (root_ == nullptr) fatal("the harness is not an item");
        window_.resize(900, 760);
        root_->setParentItem(window_.contentItem());
        window_.show();
        if (!waitForCondition("form window exposed", [&] { return window_.isExposed(); }, 5s)) fatal("the window is not exposed");
        form_ = root_->findChild<QObject*>(QStringLiteral("providerForm"));
        if (form_ == nullptr) fatal("the real ProviderFormDialog is missing");
        name_ = control("providerNameField");
        url_ = control("providerBaseUrlField");
        type_ = control("providerTypeCombo");
        save_ = control("providerSaveButton");
        cancel_ = control("providerCancelButton");
    }

    ~FormRig()
    {
        if (form_ != nullptr) QMetaObject::invokeMethod(form_, "close");
        waitClosed();
        owner_.reset();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    QObject* control(const char* objectName)
    {
        QObject* found = form_->findChild<QObject*>(QString::fromLatin1(objectName));
        if (found == nullptr) found = root_->window()->findChild<QObject*>(QString::fromLatin1(objectName));
        if (found == nullptr) fatal(std::string("the control is missing: ") + objectName);
        return found;
    }

    bool openEdit(const std::string& id)
    {
        QVariant opened;
        if (!QMetaObject::invokeMethod(root_, "openEdit", Q_RETURN_ARG(QVariant, opened), Q_ARG(QVariant, q(id)))) fatal("openEdit is not callable");
        return opened.toBool() && waitForPopupOpened(form_);
    }

    bool openCreate()
    {
        return QMetaObject::invokeMethod(root_, "openCreate") && waitForPopupOpened(form_);
    }

    bool waitClosed()
    {
        return waitForCondition("provider form closed", [&] { return !form_->property("visible").toBool(); }, 5s);
    }

    QString text(QObject* field) const { return field->property("text").toString(); }
    void setText(QObject* field, const QString& value)
    {
        field->setProperty("text", value);
        ai::ui::test_support::pumpOneEventCycle();
    }
    bool enabled(QObject* button) const { return button->property("enabled").toBool(); }
    void setType(int index)
    {
        type_->setProperty("currentIndex", index);
        ai::ui::test_support::pumpOneEventCycle();
    }

    // A real press + release at the centre of the control, delivered to the window. The caller checks `enabled` BEFORE.
    void click(QObject* button)
    {
        auto* item = qobject_cast<QQuickItem*>(button);
        if (item == nullptr) fatal("the button is not an item");
        const QPointF point = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
        QMouseEvent press(QEvent::MouseButtonPress, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, point, window_.mapToGlobal(point), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&window_, &release);
        ai::ui::test_support::pumpOneEventCycle();
    }

    // Save: the handler must run exactly once and the dialog must close.
    bool clickSave()
    {
        const int before = acceptedCount();
        click(save_);
        const bool ran = waitForCondition("Save handler ran", [&] { return acceptedCount() > before; }, 5s);
        return ran && waitClosed();
    }

    bool clickCancel()
    {
        click(cancel_);
        return waitClosed();
    }

    int acceptedCount() const { return root_->property("acceptedCount").toInt(); }
    QString sentUrl() const { return root_->property("sentUrl").toString(); }
    QString sentName() const { return root_->property("sentName").toString(); }
    bool lastEdit() const { return root_->property("lastEdit").toBool(); }
    bool lastOk() const { return root_->property("lastOk").toBool(); }
    QString createdId() const { return root_->property("createdId").toString(); }
    bool editMode() const { return form_->property("editMode").toBool(); }

    QObject* form_ {nullptr};
    QObject* name_ {nullptr};
    QObject* url_ {nullptr};
    QObject* type_ {nullptr};
    QObject* save_ {nullptr};
    QObject* cancel_ {nullptr};

private:
    QQuickWindow window_;
    std::unique_ptr<QObject> owner_;
    QQuickItem* root_ {nullptr};
};

// Opening the real form on an untouched legacy row, renaming only, clicking the real Save: the emitted address is the
// exact displayed text and the stored bytes are untouched.
void testFormRenameKeepsLegacyBytes(QQmlEngine& engine)
{
    int n = 0;
    for (const Legacy& legacy : legacyAddresses()) {
        const std::string label = "form rename / " + legacy.label;
        Rig rig;
        const std::string id = "f" + std::to_string(++n);
        rig.seed(id, "Legacy", legacy.kind, legacy.bytes, std::string("provider:") + id, /*enabled=*/false);
        const Provider before = rig.stored(id);
        const QString display = rig.display(id);

        FormRig form(rig, engine);
        CHECK(form.openEdit(id), label + ": the edit form opens (opened)");
        CHECK(form.editMode(), label + ": edit mode");
        CHECK_TEXT(form.text(form.url_), display, label + ": the address field shows the displayed text, nothing hidden changed");
        form.setText(form.name_, QStringLiteral("Renamed"));
        CHECK(form.text(form.url_) == display, label + ": the address field is not touched by a name edit");
        const bool saveEnabled = form.enabled(form.save_);
        CHECK(saveEnabled, label + ": Save is enabled for an untouched address");
        if (!saveEnabled) continue;   // never click a disabled control
        CHECK(form.clickSave(), label + ": the real Save handler ran and the dialog closed");
        CHECK(form.acceptedCount() == 1 && form.lastEdit(), label + ": exactly one edit was emitted");
        CHECK_TEXT(form.sentUrl(), display, label + ": the emitted address is the displayed text (no trim)");
        CHECK(form.lastOk(), label + ": the controller accepted it, errors=" + rig.lastCode());
        const Provider after = rig.stored(id);
        CHECK_BYTES(after.baseUrl, legacy.bytes, label + ": stored address bytes");
        CHECK(after.name == "Renamed", label + ": the name changed");
        checkRowUntouchedBesides(rig, id, before, label);
    }
}

// A changed address is the new exact text (never trimmed, never replaced by the snapshot) and is judged by the Application.
void testFormChangedAddress(QQmlEngine& engine)
{
    {   // appending a space to an invalid address is a change: the Application refuses it
        Rig rig;
        rig.seed("p", "Legacy", "local", "not a url");
        FormRig form(rig, engine);
        CHECK(form.openEdit("p"), "negative control: opens");
        form.setText(form.url_, QStringLiteral("not a url "));
        CHECK(form.enabled(form.save_), "negative control: Save enabled for a non-empty changed address");
        CHECK(form.clickSave(), "negative control: Save handler ran");
        CHECK_TEXT(form.sentUrl(), QStringLiteral("not a url "), "negative control: the changed text is emitted exactly, untrimmed");
        CHECK(!form.lastOk() && rig.lastCode() == "provider.address_invalid", "negative control: the Application refuses it, code '" + rig.lastCode() + "'");
        CHECK_BYTES(rig.stored("p").baseUrl, "not a url", "negative control: the row is not changed");
    }
    {   // a legal loopback replaces the legacy address: canonical, not the snapshot
        Rig rig;
        rig.seed("p", "Legacy", "local", nonUtf8());
        FormRig form(rig, engine);
        CHECK(form.openEdit("p"), "replacement: opens");
        form.setText(form.url_, QStringLiteral("HTTP://LOCALHOST:11434/v1/"));
        CHECK(form.enabled(form.save_), "replacement: Save enabled");
        CHECK(form.clickSave(), "replacement: Save handler ran");
        CHECK_TEXT(form.sentUrl(), QStringLiteral("HTTP://LOCALHOST:11434/v1/"), "replacement: the typed text is emitted exactly");
        CHECK(form.lastOk(), "replacement: accepted, code '" + rig.lastCode() + "'");
        CHECK_BYTES(rig.stored("p").baseUrl, "http://localhost:11434/v1", "replacement: canonical form stored");
    }
    {   // changed and then returned exactly to the displayed text: no effective change, bytes preserved
        Rig rig;
        rig.seed("p", "Legacy", "local", nonUtf8());
        const QString display = rig.display("p");
        FormRig form(rig, engine);
        CHECK(form.openEdit("p"), "revert: opens");
        form.setText(form.url_, QStringLiteral("http://127.0.0.1:1/v1"));
        form.setText(form.url_, display);
        form.setText(form.name_, QStringLiteral("After revert"));
        CHECK(form.enabled(form.save_), "revert: Save enabled");
        CHECK(form.clickSave(), "revert: Save handler ran");
        CHECK_TEXT(form.sentUrl(), display, "revert: the displayed text is emitted");
        CHECK(form.lastOk(), "revert: accepted");
        CHECK_BYTES(rig.stored("p").baseUrl, nonUtf8(), "revert: the original bytes are preserved");
    }
    {   // a kind change in the form with an untouched address still reaches the Application
        Rig rig;
        rig.seed("p", "Cloud", "openai", "https://api.openai.com/v1");
        FormRig form(rig, engine);
        CHECK(form.openEdit("p"), "kind change: opens");
        CHECK(form.type_->property("currentText").toString() == QStringLiteral("OpenAI"), "kind change: the form starts on OpenAI");
        form.setType(3);   // "Local runtime"
        CHECK(form.type_->property("currentText").toString() == QStringLiteral("Local runtime"), "kind change: the form is on Local runtime");
        CHECK(form.enabled(form.save_), "kind change: Save enabled");
        CHECK(form.clickSave(), "kind change: Save handler ran");
        CHECK(!form.lastOk() && rig.lastCode() == "provider.address_policy_refused", "kind change: the Application refuses, code '" + rig.lastCode() + "'");
        CHECK(rig.stored("p").kind == "openai", "kind change refused: the kind stays");
        CHECK_BYTES(rig.stored("p").baseUrl, "https://api.openai.com/v1", "kind change refused: the bytes stay");
    }
}

// The enabled predicate of Save.
void testFormSavePredicate(QQmlEngine& engine)
{
    {   // an empty legacy address: rename allowed while untouched; a typed value needs a non-empty trimmed text; back to untouched is allowed
        Rig rig;
        rig.seed("p", "Legacy", "local", "");
        FormRig form(rig, engine);
        CHECK(form.openEdit("p"), "predicate: opens");
        CHECK(form.enabled(form.save_), "predicate: untouched empty legacy address, non-empty name: enabled");
        form.setText(form.url_, QStringLiteral("x"));
        CHECK(form.enabled(form.save_), "predicate: a typed value: enabled");
        form.setText(form.url_, QStringLiteral("   "));
        CHECK(!form.enabled(form.save_), "predicate: changed to whitespace-only: disabled");
        form.setText(form.url_, QString());
        CHECK(form.enabled(form.save_), "predicate: back to the untouched empty text: enabled");
        form.setText(form.name_, QString());
        CHECK(!form.enabled(form.save_), "predicate: an empty name disables Save even for an untouched address");
        form.setText(form.name_, QStringLiteral("   "));
        CHECK(!form.enabled(form.save_), "predicate: a whitespace-only name disables Save");
    }
    {   // create keeps the old rules
        Rig rig;
        FormRig form(rig, engine);
        CHECK(form.openCreate(), "create: opens");
        CHECK(!form.editMode(), "create: not edit mode");
        CHECK(!form.enabled(form.save_), "create: empty name and address: disabled");
        form.setText(form.name_, QStringLiteral("New"));
        CHECK(!form.enabled(form.save_), "create: a name without an address: disabled");
        form.setText(form.url_, QStringLiteral("   "));
        CHECK(!form.enabled(form.save_), "create: a whitespace-only address: disabled");
        form.setText(form.url_, QStringLiteral("  http://127.0.0.1:11434/v1  "));
        CHECK(form.enabled(form.save_), "create: name and address: enabled");
        CHECK(form.clickSave(), "create: Save handler ran");
        CHECK(!form.lastEdit() && form.acceptedCount() == 1, "create: one create was emitted");
        CHECK_TEXT(form.sentUrl(), QStringLiteral("http://127.0.0.1:11434/v1"), "create: the address is trimmed as before");
        CHECK(form.lastOk() && !form.createdId().isEmpty(), "create: accepted");
        CHECK_BYTES(rig.stored(form.createdId().toStdString()).baseUrl, "http://127.0.0.1:11434/v1", "create: canonical address stored");
    }
}

// Cancel / reopen A -> B, edit -> create -> edit: the original text belongs to the provider being edited.
void testFormReopenDoesNotLeak(QQmlEngine& engine)
{
    Rig rig;
    rig.seed("a", "Provider A", "local", "");   // empty legacy address
    rig.seed("b", "Provider B", "local", "http://127.0.0.1:11434/v1");
    FormRig form(rig, engine);

    CHECK(form.openEdit("a"), "reopen: A opens");
    CHECK(form.enabled(form.save_), "reopen: A (empty, untouched): enabled");
    CHECK(form.clickCancel(), "reopen: Cancel closes A");
    CHECK(form.acceptedCount() == 0, "reopen: Cancel emits nothing");

    CHECK(form.openEdit("b"), "reopen: B opens");
    CHECK_TEXT(form.text(form.url_), QStringLiteral("http://127.0.0.1:11434/v1"), "reopen: B's own address is shown");
    form.setText(form.url_, QString());
    CHECK(!form.enabled(form.save_), "reopen: B emptied is a CHANGE (A's empty snapshot did not leak): disabled");
    form.setText(form.url_, QStringLiteral("http://127.0.0.1:11434/v1"));
    CHECK(form.enabled(form.save_), "reopen: B back to its own text: enabled");
    CHECK(form.clickCancel(), "reopen: Cancel closes B");

    // edit -> create: the create form carries no edit snapshot
    CHECK(form.openEdit("a"), "create after edit: A opens");
    CHECK(form.clickCancel(), "create after edit: Cancel closes A");
    CHECK(form.openCreate(), "create after edit: create opens");
    CHECK(!form.editMode(), "create after edit: not edit mode");
    CHECK(form.text(form.name_).isEmpty() && form.text(form.url_).isEmpty(), "create after edit: the fields are cleared");
    form.setText(form.name_, QStringLiteral("Created"));
    CHECK(!form.enabled(form.save_), "create after edit: an empty address (equal to A's old snapshot) does not enable create");
    CHECK(form.clickCancel(), "create after edit: Cancel closes create");

    // create -> edit again: B's snapshot is taken afresh
    CHECK(form.openEdit("b"), "edit after create: B opens");
    CHECK_TEXT(form.text(form.url_), QStringLiteral("http://127.0.0.1:11434/v1"), "edit after create: B's address");
    form.setText(form.url_, QString());
    CHECK(!form.enabled(form.save_), "edit after create: B emptied: disabled");
    form.setText(form.url_, QStringLiteral("http://127.0.0.1:11434/v1"));
    form.setText(form.name_, QStringLiteral("B renamed"));
    CHECK(form.enabled(form.save_), "edit after create: untouched B, new name: enabled");
    CHECK(form.clickSave(), "edit after create: Save handler ran");
    CHECK(form.lastOk(), "edit after create: accepted");
    CHECK_BYTES(rig.stored("b").baseUrl, "http://127.0.0.1:11434/v1", "edit after create: B's address");
    CHECK(rig.stored("b").name == "B renamed", "edit after create: B's name");
    CHECK_BYTES(rig.stored("a").baseUrl, "", "A was never changed");
    CHECK(rig.stored("a").name == "Provider A", "A's name was never changed");
}

} // namespace

int main(int argc, char* argv[])
{
    ai::ui::test_support::configureHeadlessFailureMode();
    // Same entry-point conditions as the application: a non-native style before the application object exists.
    QQuickStyle::setStyle(QStringLiteral("Basic"));
    QCoreApplication::setOrganizationName(QStringLiteral("AIOrchestrator"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("ai-orchestrator.local"));
    QCoreApplication::setApplicationName(QStringLiteral("AIOrchestratorProviderEndpointEditTests"));
    QGuiApplication app(argc, argv);

    QQmlEngine engine;
    QObject::connect(&engine, &QQmlEngine::warnings, &engine, [](const QList<QQmlError>& warnings) {
        for (const auto& warning : warnings) {
            g_qmlWarnings.push_back(warning.toString());
            std::fprintf(stderr, "[qml-warning] %s\n", warning.toString().toLocal8Bit().constData());
        }
        std::fflush(stderr);
    });

    testUnchangedDisplayKeepsBytes();
    testChangedTextIsJudgedByApplication();
    testKindChangeWithUnchangedDisplay();
    testFormRenameKeepsLegacyBytes(engine);
    testFormChangedAddress(engine);
    testFormSavePredicate(engine);
    testFormReopenDoesNotLeak(engine);

    CHECK(g_qmlWarnings.isEmpty(), "no QML warning was emitted (" + std::to_string(g_qmlWarnings.size()) + ")");
    std::fprintf(stderr, "[provider-endpoint-edit] checks=%d failures=%d qmlWarnings=%d\n", g_checks, g_failures,
        static_cast<int>(g_qmlWarnings.size()));
    std::fflush(stderr);
    return g_failures == 0 ? 0 : 1;
}
