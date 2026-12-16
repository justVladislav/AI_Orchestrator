// L1-6b: ProviderModelBrowser (the read-only model browser of a connection-check report) over a REAL ProviderConnectionController, a REAL
// ProviderCatalogService over in-memory repositories (the model repository is DECORATED here to count and to disturb reads) and the
// accepted fake discovery port. Headless: QCoreApplication and the event loop only. Called from ProviderModelBrowserMain.cpp.
//
// BR1 every unavailable state, no_list, empty provider: all keys, empty rows, ZERO catalog reads; the successful Report cases (a full
//     list, an empty Complete list, an Incomplete list) are separate positive literal cases.
// BR2 exact membership on conflicting display/raw ids, a decimal requestId above 2^53, no raw bytes in the map.
// BR3 the freshness check P AFTER the catalog read: a mutation inside the read (stale / busy), model-only change inside the read
//     (the map keeps the snapshot of the read, the next browse shows the change), no event processing and no signal inside browse().
//     The `replaced` branch is SYNTHETIC (BR5's seam): a concurrent replacement of a report cannot be produced by an owner-only browse.
// BR4 catalog read failures: a failed Result and an exception are different fixed outcomes, no text leaks, bad_alloc is not masked.
// BR5 SYNTHETIC branches through the TEST_ONLY outcome reader: inconsistent (three misalignments), replaced, and the read counts
//     (early branches: one outcome read and no catalog read; success: two outcome reads and one catalog read).
// BR6 model-only refresh changes the label with no new discovery and no false Stale; a metadata mutation hides the list.
// BR7 the browser connected BEFORE and AFTER the controller's configuration slot: browse() is correct at every notification either way.
// BR8 a real heap BackendBridge over its own temporary SQLite database: stable property/typed accessor, both connects deliver.
//
// No network, no socket, no OS credential store, no Ollama, no owner profile. Every wait is finite; a fixture wait that runs out is a
// recorded fixture fault that main() turns into a failure. Expected maps and tokens are written by hand, never built by the browser.

#include "ProviderConnectionTestSupport.hpp"

#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/ProviderCatalogController.hpp>
#include <ai/ui/ProviderModelBrowser.hpp>

#include <QMetaObject>
#include <QObject>
#include <QStringList>
#include <QtGlobal>

#include <deque>
#include <filesystem>
#include <fstream>
#include <new>
#include <optional>
#include <stdexcept>

using namespace pct;
namespace app = ai::application;

namespace {

namespace fs = std::filesystem;

constexpr const char* kBase = "http://127.0.0.1:9/v1";

const QString kFffd = QString(QChar(0xFFFD));

std::string bytes(std::initializer_list<unsigned char> list)
{
    return std::string(list.begin(), list.end());
}

// ---- the decorated model repository ----------------------------------------------------------------------------------------------
// Forwards to the in-memory repository. listAll counts every read and can run a hook BEFORE the read, a hook AFTER the inner read has
// returned (no repository lock is held then), or fail/throw. The hooks run on the calling thread (the owner thread of the test).

class DecoratedModelRepository final : public app::IModelRepository {
public:
    enum class ReadMode { Pass, Fail, ThrowRuntime, ThrowBadAlloc, ThrowInt };
    static constexpr const char* kFailSentinel = "CATALOG-FAIL-SENTINEL-61";
    static constexpr const char* kThrowSentinel = "CATALOG-THROW-SENTINEL-62";

    mutable std::atomic<int> listCalls {0};
    mutable std::atomic<int> mode {static_cast<int>(ReadMode::Pass)};
    std::function<void()> beforeRead;
    std::function<void()> afterRead;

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
        ++listCalls;
        if (beforeRead) beforeRead();
        switch (static_cast<ReadMode>(mode.load())) {
        case ReadMode::Fail:
            return ai::common::Result<std::vector<app::Model>>::failure({"persistence.read_failed", kFailSentinel});
        case ReadMode::ThrowRuntime:
            throw std::runtime_error(kThrowSentinel);
        case ReadMode::ThrowBadAlloc:
            throw std::bad_alloc();
        case ReadMode::ThrowInt:
            throw 42;
        case ReadMode::Pass:
            break;
        }
        auto result = inner_.listAll(providerId);
        if (afterRead) afterRead();
        return result;
    }

private:
    app::InMemoryModelRepository inner_;
};

// ---- the rig ---------------------------------------------------------------------------------------------------------------------
// Declaration order = destruction order reversed: the browser and the controller (its worker is stopped and joined) go first, then the
// port, the gates' latches (released first by audit()), the service and the repositories.

struct Rig {
    app::InMemoryProviderRepository providers;
    DecoratedModelRepository models;
    app::ProviderCatalogService service {providers, models};
    FaultLog faults;
    std::deque<Latch> gates;
    ControllablePort port;
    std::unique_ptr<PCC> ctrl;
    std::unique_ptr<ProviderModelBrowser> browser;
    bool audited = false;

    explicit Rig(std::uint64_t firstRequestId = 1)
    {
        if (firstRequestId == 1) {
            ctrl = std::make_unique<PCC>(port, service, nullptr);
        } else {
            PCC::TestOptions options;
            options.coordinator.firstRequestId = firstRequestId;
            ctrl = std::make_unique<PCC>(port, service, std::move(options), nullptr);
        }
        browser = std::make_unique<ProviderModelBrowser>(*ctrl, service, nullptr);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    ~Rig() { audit("browser rig teardown"); }

    std::size_t audit(const std::string& what)
    {
        if (audited) return 0;
        audited = true;
        for (Latch& gate : gates) gate.set();   // a worker still inside the port is released BEFORE it is joined
        browser.reset();
        ctrl.reset();
        const std::vector<std::string> found = faults.take();
        for (const std::string& fault : found) fixtureFaults().record(what + ": " + fault);
        return found.size();
    }

    Latch& newGate()
    {
        gates.emplace_back();
        return gates.back();
    }

    app::ProviderId addProvider(const std::string& name)
    {
        auto created = service.createProvider(app::CreateProviderRequest {name, "local", kBase, true, std::nullopt});
        if (!created.success()) throw std::runtime_error("test fixture: createProvider failed");
        return created.value();
    }
    app::ModelId addModel(const app::ProviderId& provider, const std::string& apiId, bool enabled = true)
    {
        auto created = service.createModel(app::CreateModelRequest {provider, apiId, "M", 1000, 100, 0, 0});
        if (!created.success()) throw std::runtime_error("test fixture: createModel failed");
        if (!enabled && !service.setModelEnabled(created.value(), false).success()) throw std::runtime_error("test fixture: setModelEnabled failed");
        return created.value();
    }
    /// A mutation through the real service: changes the name, keeps every other field (opens and closes a MutationScope).
    void rename(const app::ProviderId& id, const std::string& newName)
    {
        auto found = service.findProvider(id);
        if (!found.success() || !found.value().has_value()) throw std::runtime_error("test fixture: provider not found");
        const app::Provider& stored = *found.value();
        auto updated = service.updateProvider(app::UpdateProviderRequest {id, newName, stored.kind, stored.baseUrl, stored.credentialReference});
        if (!updated.success()) throw std::runtime_error("test fixture: updateProvider failed");
    }

    void resetReads() { models.listCalls.store(0); }
    int reads() const { return models.listCalls.load(); }

    QString stateOf(const app::ProviderId& id) const { return ctrl->viewFor(q(id)).value(QStringLiteral("state")).toString(); }
    bool waitState(const app::ProviderId& id, const QString& state) { return processUntil([&] { return stateOf(id) == state; }); }

    /// One check; waits for the terminal state `expect` and returns the accepted request id.
    quint64 check1(const app::ProviderId& id, const QString& expect = QStringLiteral("report"))
    {
        const quint64 request = ctrl->checkConnection(q(id));
        pct::check(request != 0, "rig: the check was accepted");
        pct::check(waitState(id, expect), "rig: the check reached state " + str(expect));
        return request;
    }
};

using Tweak = std::function<void(app::ModelDiscoveryReport&)>;

/// The port answers every request with a report of `ids` (then `tweak`).
void useReport(Rig& rig, std::vector<std::string> ids, Tweak tweak = {})
{
    rig.port.setBehavior([ids = std::move(ids), tweak = std::move(tweak)](int, const app::ModelDiscoveryRequest& request) {
        app::ModelDiscoveryReport report = makeReport(request.config, ids);
        if (tweak) tweak(report);
        return ai::common::Result<app::ModelDiscoveryReport>::ok(std::move(report));
    });
}

// ---- literal expected maps ------------------------------------------------------------------------------------------------------

const QStringList kMapKeys = {QStringLiteral("available"), QStringLiteral("catalogErrorCode"), QStringLiteral("catalogRead"),
    QStringLiteral("completenessKind"), QStringLiteral("completenessReason"), QStringLiteral("listPublished"),
    QStringLiteral("modelCount"), QStringLiteral("requestId"), QStringLiteral("rows"), QStringLiteral("state"),
    QStringLiteral("unavailableReason")};   // sorted

QVariantMap unavailableMap(const QString& state, const QString& requestId, const QString& reason)
{
    QVariantMap map;
    map.insert(QStringLiteral("available"), false);
    map.insert(QStringLiteral("state"), state);
    map.insert(QStringLiteral("requestId"), requestId);
    map.insert(QStringLiteral("unavailableReason"), reason);
    map.insert(QStringLiteral("listPublished"), false);
    map.insert(QStringLiteral("completenessKind"), QString());
    map.insert(QStringLiteral("completenessReason"), QString());
    map.insert(QStringLiteral("modelCount"), qulonglong(0));
    map.insert(QStringLiteral("catalogRead"), false);
    map.insert(QStringLiteral("catalogErrorCode"), QString());
    map.insert(QStringLiteral("rows"), QVariantList());
    return map;
}

QVariantMap rowMap(const QString& display, const QString& ownedBy, bool hasOwnedBy, const QString& membership, bool catalogEnabled)
{
    QVariantMap row;
    row.insert(QStringLiteral("display"), display);
    row.insert(QStringLiteral("ownedBy"), ownedBy);
    row.insert(QStringLiteral("hasOwnedBy"), hasOwnedBy);
    row.insert(QStringLiteral("membership"), membership);
    row.insert(QStringLiteral("catalogEnabled"), catalogEnabled);
    return row;
}

QVariantMap availableMap(const QString& requestId, const QString& kind, const QString& reason, qulonglong modelCount, bool catalogRead,
    const QString& catalogErrorCode, const QVariantList& rows)
{
    QVariantMap map;
    map.insert(QStringLiteral("available"), true);
    map.insert(QStringLiteral("state"), QStringLiteral("report"));
    map.insert(QStringLiteral("requestId"), requestId);
    map.insert(QStringLiteral("unavailableReason"), QString());
    map.insert(QStringLiteral("listPublished"), true);
    map.insert(QStringLiteral("completenessKind"), kind);
    map.insert(QStringLiteral("completenessReason"), reason);
    map.insert(QStringLiteral("modelCount"), modelCount);
    map.insert(QStringLiteral("catalogRead"), catalogRead);
    map.insert(QStringLiteral("catalogErrorCode"), catalogErrorCode);
    map.insert(QStringLiteral("rows"), rows);
    return map;
}

QStringList sortedKeys(const QVariantMap& map)
{
    QStringList keys = map.keys();
    keys.sort();
    return keys;
}

/// browse() with the evidence that it ran no event loop and emitted no signal: a queued event posted BEFORE the call must still be
/// pending after it, and browseChanged must not have fired.
QVariantMap browseGuarded(ProviderModelBrowser& browser, const QString& providerId, const std::string& label)
{
    QObject probe;
    int ran = 0;
    int emitted = 0;
    const QMetaObject::Connection connection =
        QObject::connect(&browser, &ProviderModelBrowser::browseChanged, &probe, [&emitted](const QString&) { ++emitted; });
    QMetaObject::invokeMethod(&probe, [&ran]() { ++ran; }, Qt::QueuedConnection);
    const QVariantMap map = browser.browse(providerId);
    check(ran == 0, label + ": browse() processed no events");
    check(emitted == 0, label + ": browse() emitted no signal");
    QObject::disconnect(connection);
    check(processUntil([&] { return ran == 1; }), label + ": the posted event was still pending and runs afterwards");
    return map;
}

// ---- a log capture (a message of the library must never carry a sentinel) -------------------------------------------------------

QStringList g_logged;

void captureMessage(QtMsgType, const QMessageLogContext&, const QString& message)
{
    g_logged.push_back(message);
}

struct LogCapture {
    QtMessageHandler previous;
    LogCapture()
    {
        g_logged.clear();
        previous = qInstallMessageHandler(captureMessage);
    }
    ~LogCapture() { qInstallMessageHandler(previous); }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;
};

// ---- BR1 --------------------------------------------------------------------------------------------------------------------------

void expectUnavailable(Rig& rig, const std::string& provider, const QString& state, const QString& requestId, const QString& reason, const std::string& label)
{
    rig.resetReads();
    const QVariantMap map = browseGuarded(*rig.browser, q(provider), label);
    check(map == unavailableMap(state, requestId, reason), label + ": the closed unavailable map with every default");
    check(sortedKeys(map) == kMapKeys, label + ": exactly the closed key set");
    check(rig.reads() == 0, label + ": the catalog was NOT read");
}

void br1Unavailable()
{
    {   // not_checked, an empty provider id and an unknown provider id
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        rig.addModel(pid, "alpha");
        expectUnavailable(rig, pid, QStringLiteral("not_checked"), QStringLiteral("0"), QStringLiteral("not_checked"), "BR1 not_checked");
        expectUnavailable(rig, "", QStringLiteral("not_checked"), QStringLiteral("0"), QStringLiteral("not_checked"), "BR1 empty provider id");
        expectUnavailable(rig, "no-such-provider", QStringLiteral("not_checked"), QStringLiteral("0"), QStringLiteral("not_checked"), "BR1 unknown provider id");
    }
    {   // checking, then cancelling (a logical cancel with the worker still inside the port), then cancelled
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        Latch& gate = rig.newGate();
        rig.port.setBehavior([&rig, &gate](int, const app::ModelDiscoveryRequest& request) {
            rig.faults.waited(gate.wait(), "BR1: a port gate was not released");
            return okResult(request, {"alpha"});
        });
        const quint64 id = rig.ctrl->checkConnection(q(pid));
        check(id != 0 && rig.port.waitCalls(1), "BR1 checking: the check is inside the fake port");
        const QString idText = QString::number(id);
        expectUnavailable(rig, pid, QStringLiteral("checking"), idText, QStringLiteral("checking"), "BR1 checking");
        check(rig.ctrl->cancel(), "BR1 cancelling: the latest request was cancelled");
        expectUnavailable(rig, pid, QStringLiteral("cancelling"), idText, QStringLiteral("cancelling"), "BR1 cancelling");
        gate.set();
        check(processUntil([&] { return !rig.ctrl->busy(); }), "BR1 cancelled: the worker drained");
        expectUnavailable(rig, pid, QStringLiteral("cancelled"), idText, QStringLiteral("cancelled"), "BR1 cancelled");
    }
    {   // error
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        rig.port.setBehavior([](int, const app::ModelDiscoveryRequest&) { return errorResult("provider.unexpected_failure", "BR1-ERROR-SENTINEL"); });
        const quint64 id = rig.check1(pid, QStringLiteral("error"));
        expectUnavailable(rig, pid, QStringLiteral("error"), QString::number(id), QStringLiteral("error"), "BR1 error");
    }
    {   // stale (a metadata mutation after the report)
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        useReport(rig, {"alpha"});
        const quint64 id = rig.check1(pid);
        rig.rename(pid, "p2");
        expectUnavailable(rig, pid, QStringLiteral("stale"), QString::number(id), QStringLiteral("stale"), "BR1 stale");
    }
    {   // busy (a mutation is open NOW)
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        useReport(rig, {"alpha"});
        const quint64 id = rig.check1(pid);
        std::optional<app::MutationScope> scope;
        check(!rig.service.openMutationScope(scope, pid).has_value(), "BR1 busy: a mutation scope was opened");
        expectUnavailable(rig, pid, QStringLiteral("busy"), QString::number(id), QStringLiteral("busy"), "BR1 busy");
        scope.reset();
    }
    {   // a Report without a published list: no_list (state stays "report", available is false)
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        useReport(rig, {}, [](app::ModelDiscoveryReport& report) {
            report.list.listPublished = false;
            report.list.completeness = {app::CompletenessKind::Unknown, app::CompletenessReason::NoList};
        });
        const quint64 id = rig.check1(pid);
        expectUnavailable(rig, pid, QStringLiteral("report"), QString::number(id), QStringLiteral("no_list"), "BR1 no_list");
    }
}

/// The successful Report branch with a published list: literal positive cases, one catalog read each.
void br1PositiveReports()
{
    {   // an empty Complete list is a successful, available, empty answer
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        rig.addModel(pid, "alpha");
        useReport(rig, {});
        const quint64 id = rig.check1(pid);
        rig.resetReads();
        const QVariantMap map = browseGuarded(*rig.browser, q(pid), "BR1 empty complete");
        check(map == availableMap(QString::number(id), QStringLiteral("complete"), QStringLiteral("none"), 0, true, QString(), QVariantList()),
            "BR1 empty Complete list: available, no rows, complete/none, the catalog was read");
        check(rig.reads() == 1, "BR1 empty Complete list: exactly one catalog read");
    }
    {   // an Incomplete list keeps its exact tokens; the rows are the part of the list that was published
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        rig.addModel(pid, "alpha");
        useReport(rig, {"alpha", "zeta"}, [](app::ModelDiscoveryReport& report) {
            report.list.completeness = {app::CompletenessKind::Incomplete, app::CompletenessReason::EntryCap};
        });
        const quint64 id = rig.check1(pid);
        rig.resetReads();
        const QVariantMap map = browseGuarded(*rig.browser, q(pid), "BR1 incomplete");
        QVariantList rows;
        rows.push_back(rowMap(QStringLiteral("alpha"), QString(), false, QStringLiteral("in_catalog"), true));
        rows.push_back(rowMap(QStringLiteral("zeta"), QString(), false, QStringLiteral("not_in_catalog"), false));
        check(map == availableMap(QString::number(id), QStringLiteral("incomplete"), QStringLiteral("entry-cap"), 2, true, QString(), rows),
            "BR1 Incomplete list: incomplete/entry-cap tokens, both rows, exact membership");
        check(rig.reads() == 1, "BR1 Incomplete list: exactly one catalog read");
    }
}

// ---- BR2 --------------------------------------------------------------------------------------------------------------------------

void br2Membership()
{
    const std::uint64_t big = 9007199254740993ULL;   // 2^53 + 1: not representable as a double
    Rig rig(big);
    const app::ProviderId pid = rig.addProvider("p");
    const app::ProviderId other = rig.addProvider("q");

    const std::string control = bytes({'a', 0x01, 'b'});                       // shown as a U+FFFD b
    const std::string replacement = bytes({'a', 0xEF, 0xBF, 0xBD, 'b'});       // really U+FFFD: the same display
    const std::string invalid = bytes({'a', 0xFF, 'b'});                       // not UTF-8: the same display again
    const std::string prefix(130, 'x');
    const std::string longA = prefix + "A";
    const std::string longB = prefix + "B";   // both are shown as 125 x + "..."

    rig.addModel(pid, "alpha", true);
    rig.addModel(pid, "beta", false);   // disabled: still "in catalog"
    rig.addModel(pid, replacement, true);
    rig.addModel(pid, longB, true);
    rig.addModel(other, "gamma", true);   // another provider: never counts
    rig.addModel(other, longA, true);

    const std::vector<std::string> ids = {"alpha", "beta", "gamma", control, replacement, invalid, longA, longB};
    useReport(rig, ids, [](app::ModelDiscoveryReport& report) { report.list.models[0].ownedBy = "vendor"; });
    const quint64 id = rig.check1(pid);
    check(id == big && QString::number(id) == QStringLiteral("9007199254740993"), "BR2: the first request id is 2^53+1");

    rig.resetReads();
    const QVariantMap map = browseGuarded(*rig.browser, q(pid), "BR2");
    const QString sameDisplay = QStringLiteral("a") + kFffd + QStringLiteral("b");
    const QString longDisplay = QString(125, QLatin1Char('x')) + QStringLiteral("...");
    QVariantList rows;
    rows.push_back(rowMap(QStringLiteral("alpha"), QStringLiteral("vendor"), true, QStringLiteral("in_catalog"), true));
    rows.push_back(rowMap(QStringLiteral("beta"), QString(), false, QStringLiteral("in_catalog"), false));
    rows.push_back(rowMap(QStringLiteral("gamma"), QString(), false, QStringLiteral("not_in_catalog"), false));
    rows.push_back(rowMap(sameDisplay, QString(), false, QStringLiteral("not_in_catalog"), false));
    rows.push_back(rowMap(sameDisplay, QString(), false, QStringLiteral("in_catalog"), true));
    rows.push_back(rowMap(sameDisplay, QString(), false, QStringLiteral("not_in_catalog"), false));
    rows.push_back(rowMap(longDisplay, QString(), false, QStringLiteral("not_in_catalog"), false));
    rows.push_back(rowMap(longDisplay, QString(), false, QStringLiteral("in_catalog"), true));
    check(map == availableMap(QStringLiteral("9007199254740993"), QStringLiteral("complete"), QStringLiteral("none"), 8, true, QString(), rows),
        "BR2: exact membership per RAW id although several displays coincide; decimal requestId above 2^53");
    check(sortedKeys(map) == kMapKeys, "BR2: exactly the closed key set");
    for (const QVariant& row : map.value(QStringLiteral("rows")).toList()) {
        check(sortedKeys(row.toMap()) == QStringList({QStringLiteral("catalogEnabled"), QStringLiteral("display"), QStringLiteral("hasOwnedBy"),
                                                       QStringLiteral("membership"), QStringLiteral("ownedBy")}),
            "BR2: every row has exactly the five closed keys");
    }
    const QString flat = flatten(map);
    check(!flat.contains(QChar(0x01)) && !flat.contains(QStringLiteral("rawModelIds")), "BR2: no raw control byte and no raw-id key in the map");
    check(map.value(QStringLiteral("requestId")).typeId() == QMetaType::QString, "BR2: requestId is a string, never a number");
    check(rig.reads() == 1, "BR2: exactly one catalog read");
}

// ---- BR3 --------------------------------------------------------------------------------------------------------------------------

void br3FreshnessAfterTheRead()
{
    {   // a COMPLETED mutation inside the single catalog read: Stale, no old rows
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        rig.addModel(pid, "alpha");
        useReport(rig, {"alpha", "beta"});
        const quint64 id = rig.check1(pid);
        const QVariantMap before = browseGuarded(*rig.browser, q(pid), "BR3 stale (before)");
        check(before.value(QStringLiteral("available")).toBool() && before.value(QStringLiteral("rows")).toList().size() == 2,
            "BR3 stale: before the mutation the list is available with two rows");

        bool hookOnOwner = false;
        int hookRuns = 0;
        rig.models.beforeRead = [&] {
            ++hookRuns;
            hookOnOwner = onOwnerThread();
            rig.rename(pid, "renamed-inside-the-read");   // B1 already passed; this changes the gate before B6
        };
        rig.resetReads();
        const QVariantMap map = browseGuarded(*rig.browser, q(pid), "BR3 stale");
        rig.models.beforeRead = nullptr;
        check(hookRuns == 1 && hookOnOwner, "BR3 stale: the hook ran once, inside the catalog read, on the owner thread");
        check(map == unavailableMap(QStringLiteral("stale"), QString::number(id), QStringLiteral("stale")),
            "BR3 stale: the freshness check AFTER the read returned the stale state with no rows");
        check(rig.reads() == 1, "BR3 stale: one catalog read, no retry");
        const QVariantMap again = browseGuarded(*rig.browser, q(pid), "BR3 stale (again)");
        check(again == unavailableMap(QStringLiteral("stale"), QString::number(id), QStringLiteral("stale")) && rig.reads() == 1,
            "BR3 stale: the next call stays stale and reads nothing");
    }
    {   // an OPEN mutation inside the read: Busy, then (closed) Stale
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        rig.addModel(pid, "alpha");
        useReport(rig, {"alpha"});
        const quint64 id = rig.check1(pid);
        std::optional<app::MutationScope> scope;
        rig.models.beforeRead = [&] {
            check(!rig.service.openMutationScope(scope, pid).has_value(), "BR3 busy: the scope was opened inside the read");
        };
        rig.resetReads();
        const QVariantMap map = browseGuarded(*rig.browser, q(pid), "BR3 busy");
        rig.models.beforeRead = nullptr;
        check(map == unavailableMap(QStringLiteral("busy"), QString::number(id), QStringLiteral("busy")),
            "BR3 busy: a mutation that is open at the final check gives Busy and no rows");
        scope.reset();
        const QVariantMap closed = browseGuarded(*rig.browser, q(pid), "BR3 busy closed");
        check(closed == unavailableMap(QStringLiteral("stale"), QString::number(id), QStringLiteral("stale")),
            "BR3 busy: once the scope is closed the report reads as stale");
    }
    {   // a model-only change AFTER the read returned (inside the call): the map keeps the snapshot, the next call shows the change
        Rig rig;
        const app::ProviderId pid = rig.addProvider("p");
        const app::ModelId model = rig.addModel(pid, "alpha");
        useReport(rig, {"alpha"});
        const quint64 id = rig.check1(pid);
        bool armed = true;
        rig.models.afterRead = [&] {
            if (!armed) return;
            armed = false;
            // No repository lock is held here: this write takes the very same mutex the read just released.
            check(rig.service.setModelEnabled(model, false).success(), "BR3 model-only: the model was disabled right after the read");
        };
        const QVariantMap first = browseGuarded(*rig.browser, q(pid), "BR3 model-only");
        QVariantList snapshotRows;
        snapshotRows.push_back(rowMap(QStringLiteral("alpha"), QString(), false, QStringLiteral("in_catalog"), true));
        check(first == availableMap(QString::number(id), QStringLiteral("complete"), QStringLiteral("none"), 1, true, QString(), snapshotRows),
            "BR3 model-only: the map is one consistent snapshot of the read (enabled=true); P does not see a model-only change");
        const QVariantMap next = browseGuarded(*rig.browser, q(pid), "BR3 model-only (next)");
        QVariantList changedRows;
        changedRows.push_back(rowMap(QStringLiteral("alpha"), QString(), false, QStringLiteral("in_catalog"), false));
        check(next == availableMap(QString::number(id), QStringLiteral("complete"), QStringLiteral("none"), 1, true, QString(), changedRows),
            "BR3 model-only: the next call shows the new membership with the same report and no false Stale");
        rig.models.afterRead = nullptr;
    }
}

// ---- BR4 --------------------------------------------------------------------------------------------------------------------------

void br4CatalogReadErrors()
{
    LogCapture log;
    Rig rig;
    const app::ProviderId pid = rig.addProvider("p");
    rig.addModel(pid, "alpha");
    useReport(rig, {"alpha", "beta"});
    const quint64 id = rig.check1(pid);

    auto expectUnknown = [&](const QString& code, const std::string& label) {
        rig.resetReads();
        const QVariantMap map = browseGuarded(*rig.browser, q(pid), label);
        QVariantList rows;
        rows.push_back(rowMap(QStringLiteral("alpha"), QString(), false, QStringLiteral("unknown"), false));
        rows.push_back(rowMap(QStringLiteral("beta"), QString(), false, QStringLiteral("unknown"), false));
        check(map == availableMap(QString::number(id), QStringLiteral("complete"), QStringLiteral("none"), 2, false, code, rows),
            label + ": a fresh report stays available, catalogRead=false, the fixed code, every row Unknown (never not_in_catalog)");
        const QString flat = flatten(map);
        check(!flat.contains(QLatin1String(DecoratedModelRepository::kFailSentinel)) && !flat.contains(QLatin1String(DecoratedModelRepository::kThrowSentinel)) &&
                  !flat.contains(QStringLiteral("persistence.read_failed")),
            label + ": no error text and no sentinel in the map");
        check(rig.reads() == 1, label + ": one catalog read");
    };

    rig.models.setMode(DecoratedModelRepository::ReadMode::Fail);
    expectUnknown(QStringLiteral("catalog.read_failed"), "BR4 Result failure");
    rig.models.setMode(DecoratedModelRepository::ReadMode::ThrowRuntime);
    expectUnknown(QStringLiteral("catalog.read_exception"), "BR4 std::runtime_error");
    rig.models.setMode(DecoratedModelRepository::ReadMode::ThrowInt);
    expectUnknown(QStringLiteral("catalog.read_exception"), "BR4 non-std exception");

    // A synthetic bad_alloc thrown by the decorated repository (NOT an exhausted process): it must reach the caller, never become Unknown.
    rig.models.setMode(DecoratedModelRepository::ReadMode::ThrowBadAlloc);
    bool propagated = false;
    try {
        (void)rig.browser->browse(q(pid));
    } catch (const std::bad_alloc&) {
        propagated = true;
    }
    check(propagated, "BR4 (synthetic bad_alloc from the decorated repository): propagated, not disguised as an unknown membership");

    // A stale report has priority over a catalog error.
    rig.models.setMode(DecoratedModelRepository::ReadMode::Fail);
    rig.models.beforeRead = [&] { rig.rename(pid, "renamed-during-a-failing-read"); };
    rig.resetReads();
    const QVariantMap staleFirst = browseGuarded(*rig.browser, q(pid), "BR4 stale priority");
    rig.models.beforeRead = nullptr;
    check(staleFirst == unavailableMap(QStringLiteral("stale"), QString::number(id), QStringLiteral("stale")),
        "BR4: when the report is no longer fresh the unavailable state wins over the catalog error");
    rig.models.setMode(DecoratedModelRepository::ReadMode::Pass);

    bool leaked = false;
    for (const QString& message : g_logged) {
        if (message.contains(QLatin1String(DecoratedModelRepository::kFailSentinel)) || message.contains(QLatin1String(DecoratedModelRepository::kThrowSentinel))) leaked = true;
    }
    check(!leaked, "BR4: no sentinel text reached the Qt log");
}

// ---- BR5 --------------------------------------------------------------------------------------------------------------------------

/// A browser over the TEST_ONLY outcome reader: every call is counted and passed through `tweak(callNumber, liveView)`.
struct SeamBrowser {
    int calls = 0;
    std::unique_ptr<ProviderModelBrowser> browser;
    SeamBrowser(Rig& rig, std::function<app::ConnectionOutcomeView(int, app::ConnectionOutcomeView)> tweak)
    {
        PCC* ctrl = rig.ctrl.get();
        browser = std::make_unique<ProviderModelBrowser>(
            ProviderModelBrowser::OutcomeReader([this, ctrl, tweak = std::move(tweak)](const QString& providerId) {
                const int number = ++calls;
                app::ConnectionOutcomeView live = ctrl->outcomeFor(providerId);
                return tweak ? tweak(number, std::move(live)) : live;
            }),
            rig.service, nullptr);
    }
};

void br5SeamBranches()
{
    Rig rig;
    const app::ProviderId pid = rig.addProvider("p");
    rig.addModel(pid, "alpha");
    const app::ProviderId unchecked = rig.addProvider("unchecked");
    useReport(rig, {"alpha", "beta"});
    const quint64 id = rig.check1(pid);
    const QString idText = QString::number(id);

    {   // the pass-through: success reads the outcome TWICE and the catalog ONCE
        SeamBrowser seam(rig, nullptr);
        rig.resetReads();
        const QVariantMap map = seam.browser->browse(q(pid));
        check(map.value(QStringLiteral("available")).toBool(), "BR5 pass-through: available");
        check(seam.calls == 2 && rig.reads() == 1, "BR5 pass-through: two outcome reads and one catalog read");
    }
    {   // an early branch: ONE outcome read, no catalog read
        SeamBrowser seam(rig, nullptr);
        rig.resetReads();
        const QVariantMap map = seam.browser->browse(q(unchecked));
        check(map == unavailableMap(QStringLiteral("not_checked"), QStringLiteral("0"), QStringLiteral("not_checked")), "BR5 early: not_checked");
        check(seam.calls == 1 && rig.reads() == 0, "BR5 early: one outcome read and no catalog read");
    }
    // SYNTHETIC inconsistent: the rows and the raw ids are misaligned (three ways). No indexing, no I/O.
    const std::vector<std::pair<std::string, std::function<void(app::ConnectionOutcomeView&)>>> misaligned = {
        {"one raw id too few", [](app::ConnectionOutcomeView& view) { view.rawModelIds.pop_back(); }},
        {"no raw ids", [](app::ConnectionOutcomeView& view) { view.rawModelIds.clear(); }},
        {"one raw id too many", [](app::ConnectionOutcomeView& view) { view.rawModelIds.push_back("extra"); }},
    };
    for (const auto& entry : misaligned) {
        const std::string& name = entry.first;
        const auto& damage = entry.second;
        SeamBrowser seam(rig, [&damage](int, app::ConnectionOutcomeView live) {
            damage(live);
            return live;
        });
        rig.resetReads();
        const QVariantMap map = seam.browser->browse(q(pid));
        check(map == unavailableMap(QStringLiteral("report"), idText, QStringLiteral("inconsistent")), "BR5 inconsistent (" + name + "): unavailable, every default, no rows");
        check(seam.calls == 1 && rig.reads() == 0, "BR5 inconsistent (" + name + "): one outcome read and no catalog I/O");
    }
    {   // SYNTHETIC replaced: the second read answers with another request of the same Report state
        SeamBrowser seam(rig, [](int number, app::ConnectionOutcomeView live) {
            if (number == 2) live.requestId += 1;
            return live;
        });
        rig.resetReads();
        const QVariantMap map = seam.browser->browse(q(pid));
        check(map == unavailableMap(QStringLiteral("report"), QString::number(id + 1), QStringLiteral("replaced")),
            "BR5 replaced (synthetic): unavailable, the NEW request id, no rows of the old report");
        check(seam.calls == 2 && rig.reads() == 1, "BR5 replaced: two outcome reads and one catalog read, no retry");
    }
    {   // SYNTHETIC: the second read is no longer a Report at all (the reason of that state wins)
        SeamBrowser seam(rig, [](int number, app::ConnectionOutcomeView live) {
            if (number == 2) live.state = app::ConnectionState::Checking;
            return live;
        });
        const QVariantMap map = seam.browser->browse(q(pid));
        check(map == unavailableMap(QStringLiteral("checking"), idText, QStringLiteral("checking")), "BR5 second read in another state: that state's unavailable map");
    }
    check(rig.browser->browse(q(pid)).value(QStringLiteral("available")).toBool(), "BR5: the product browser (real controller) is unaffected by the seam browsers");
}

// ---- BR6 / BR7 --------------------------------------------------------------------------------------------------------------------

struct Wired {
    Rig rig;
    ProviderCatalogController catalog;
    app::ProviderId pid;
    app::ModelId model;
    quint64 requestId = 0;
    QStringList notified;   // every browseChanged id
    std::vector<QVariantMap> seenAtNotification;   // browse() as the receiver saw it AT each notification

    Wired()
        : catalog(rig.service, nullptr)
    {
        pid = rig.addProvider("p");
        model = rig.addModel(pid, "alpha");
        useReport(rig, {"alpha"});
        requestId = rig.check1(pid);
        QObject::connect(rig.browser.get(), &ProviderModelBrowser::browseChanged, &catalog, [this](const QString& providerId) {
            notified.push_back(providerId);
            seenAtNotification.push_back(rig.browser->browse(q(pid)));
        });
    }
    /// The bridge's wiring, in the requested order of the two catalog slots.
    void connectAll(bool browserSlotFirst)
    {
        PCC* ctrl = rig.ctrl.get();
        ProviderModelBrowser* browser = rig.browser.get();
        QObject::connect(ctrl, &PCC::viewChanged, browser, &ProviderModelBrowser::onViewChanged);
        if (browserSlotFirst) QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, browser, &ProviderModelBrowser::onCatalogChanged);
        QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, ctrl, &PCC::onConfigurationSignal);
        if (!browserSlotFirst) QObject::connect(&catalog, &ProviderCatalogController::catalogChanged, browser, &ProviderModelBrowser::onCatalogChanged);
    }
    QVariantList rowsOf(bool enabled) const
    {
        QVariantList rows;
        rows.push_back(rowMap(QStringLiteral("alpha"), QString(), false, QStringLiteral("in_catalog"), enabled));
        return rows;
    }
};

void br6ModelOnlyAndMetadata()
{
    Wired w;
    w.connectAll(true);
    const int callsBefore = w.rig.port.calls();

    // A model-only change: no provider scope, so the report is intact; the label changes without a new discovery.
    check(w.catalog.setModelEnabled(q(w.model), false), "BR6 model-only: the model was disabled through the real catalog controller");
    check(w.notified.contains(QString()), "BR6 model-only: browseChanged(\"\") was delivered");
    check(w.rig.stateOf(w.pid) == QStringLiteral("report"), "BR6 model-only: no false Stale, the report is intact");
    check(w.rig.port.calls() == callsBefore, "BR6 model-only: no new discovery was sent");
    const QVariantMap model = browseGuarded(*w.rig.browser, q(w.pid), "BR6 model-only");
    check(model == availableMap(QString::number(w.requestId), QStringLiteral("complete"), QStringLiteral("none"), 1, true, QString(), w.rowsOf(false)),
        "BR6 model-only: the new membership label (enabled=false), the same report");

    // A metadata mutation: the gate moves, the list is hidden.
    w.notified.clear();
    check(w.catalog.updateProvider(q(w.pid), QStringLiteral("p-renamed"), QStringLiteral("local"), QString::fromLatin1(kBase)), "BR6 metadata: the real metadata command succeeded");
    check(!w.notified.isEmpty(), "BR6 metadata: browseChanged was delivered");
    const QVariantMap hidden = browseGuarded(*w.rig.browser, q(w.pid), "BR6 metadata");
    check(hidden == unavailableMap(QStringLiteral("stale"), QString::number(w.requestId), QStringLiteral("stale")), "BR6 metadata: the list is hidden (stale), no rows");
    check(w.rig.port.calls() == callsBefore, "BR6 metadata: still no new discovery");
}

void br7SlotOrder()
{
    for (const bool browserFirst : {true, false}) {
        const std::string label = browserFirst ? "BR7 browser slot first" : "BR7 browser slot last";
        Wired w;
        w.connectAll(browserFirst);

        w.catalog.setModelEnabled(q(w.model), false);
        check(!w.seenAtNotification.empty(), label + ": a notification arrived for the model-only change");
        bool allNew = !w.seenAtNotification.empty();
        for (const QVariantMap& seen : w.seenAtNotification) {
            allNew = allNew && seen == availableMap(QString::number(w.requestId), QStringLiteral("complete"), QStringLiteral("none"), 1, true, QString(), w.rowsOf(false));
        }
        check(allNew, label + ": at EVERY notification browse() already shows the new membership (it reads live)");

        w.notified.clear();
        w.seenAtNotification.clear();
        check(w.catalog.updateProvider(q(w.pid), QStringLiteral("p-renamed"), QStringLiteral("local"), QString::fromLatin1(kBase)), label + ": metadata command");
        check(!w.seenAtNotification.empty(), label + ": a notification arrived for the metadata change");
        bool allStale = !w.seenAtNotification.empty();
        for (const QVariantMap& seen : w.seenAtNotification) {
            allStale = allStale && seen == unavailableMap(QStringLiteral("stale"), QString::number(w.requestId), QStringLiteral("stale"));
        }
        check(allStale, label + ": at EVERY notification browse() is already unavailable/stale, whatever the slot order");
        check(w.rig.browser->browse(q(w.pid)) == unavailableMap(QStringLiteral("stale"), QString::number(w.requestId), QStringLiteral("stale")), label + ": and so is the final browse()");
    }
}

// ---- BR8 --------------------------------------------------------------------------------------------------------------------------

struct Workspace {
    fs::path root;
    explicit Workspace(const std::string& tag)
    {
        root = fs::temp_directory_path() / ("aio-l16b-" + tag + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root);
    }
    ~Workspace()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
    [[nodiscard]] QString databasePath() const { return QString::fromStdWString((root / "state" / "orchestrator.sqlite3").wstring()); }
};

void br8Bridge()
{
    {   // a real heap bridge over its own temporary SQLite database; the Workspace outlives every owner
        Workspace work("bridge");
        ControllablePort port;   // outlives the bridge
        auto bridge = std::make_unique<BackendBridge>(work.databasePath(), port, nullptr);
        check(bridge->storageAvailable(), "BR8: the disposable database opened");

        ProviderModelBrowser& browser = bridge->providerModelBrowser();
        check(bridge->providerModels() == &browser && bridge->providerModels() == bridge->providerModels(), "BR8: the QObject* getter and the typed accessor are the same stable object");
        check(bridge->property("providerModels").value<QObject*>() == &browser, "BR8: the Q_PROPERTY reads the same object through the meta object");
        check(browser.parent() == bridge.get(), "BR8: the browser is a child of the bridge (heap member, not a stack member)");

        QObject listener;
        QStringList notified;
        QObject::connect(&browser, &ProviderModelBrowser::browseChanged, &listener, [&notified](const QString& id) { notified.push_back(id); });

        PCC& ctrl = bridge->providerConnectionController();
        ProviderCatalogController& catalog = bridge->providerCatalogController();
        const QString pid = catalog.createProvider(QStringLiteral("p"), QStringLiteral("local"), QString::fromLatin1(kBase));
        check(!pid.isEmpty(), "BR8: a local provider through the real catalog controller");
        check(notified.contains(QString()), "BR8: catalogChanged reached the browser (browseChanged(\"\"))");
        const QString model = catalog.createModel(pid, QStringLiteral("alpha"), QStringLiteral("Alpha"), 1000, 100, 0, 0);
        check(!model.isEmpty(), "BR8: a catalog model through the real catalog controller");

        notified.clear();
        const quint64 id = ctrl.checkConnection(pid);
        check(id == 1, "BR8: the check was accepted");
        check(processUntil([&] { return !ctrl.busy(); }), "BR8: the check ended");
        check(notified.contains(pid), "BR8: viewChanged(provider) reached the browser (browseChanged(provider))");

        QVariantList rows;
        rows.push_back(rowMap(QStringLiteral("alpha"), QString(), false, QStringLiteral("in_catalog"), true));
        rows.push_back(rowMap(QStringLiteral("beta"), QString(), false, QStringLiteral("not_in_catalog"), false));
        check(browseGuarded(browser, pid, "BR8 report") == availableMap(QStringLiteral("1"), QStringLiteral("complete"), QStringLiteral("none"), 2, true, QString(), rows),
            "BR8: the bridge browser reads the real controller and the real catalog (exact membership)");

        notified.clear();
        check(catalog.setModelEnabled(model, false), "BR8: model-only change");
        check(notified.contains(QString()), "BR8: model-only change delivered browseChanged(\"\")");
        rows[0] = rowMap(QStringLiteral("alpha"), QString(), false, QStringLiteral("in_catalog"), false);
        check(browseGuarded(browser, pid, "BR8 model-only") == availableMap(QStringLiteral("1"), QStringLiteral("complete"), QStringLiteral("none"), 2, true, QString(), rows),
            "BR8: the new label, no false Stale");

        check(catalog.updateProvider(pid, QStringLiteral("p-renamed"), QStringLiteral("local"), QString::fromLatin1(kBase)), "BR8: metadata change");
        check(browseGuarded(browser, pid, "BR8 metadata") == unavailableMap(QStringLiteral("stale"), QStringLiteral("1"), QStringLiteral("stale")), "BR8: the list is hidden after a metadata change");
        bridge.reset();   // the browser goes before the controller, the catalog and the runtime
    }
    {   // storage down: the browser still exists and answers with a controlled unavailable map
        Workspace work("down");
        const fs::path blocker = work.root / "blocker";
        {
            std::ofstream file(blocker, std::ios::binary);
            file << "x";
        }
        auto bridge = std::make_unique<BackendBridge>(QString::fromStdWString((blocker / "sub" / "orchestrator.sqlite3").wstring()), nullptr);
        check(!bridge->storageAvailable(), "BR8 storage-down: the storage is unavailable");
        ProviderModelBrowser* browser = &bridge->providerModelBrowser();
        check(browser != nullptr && bridge->providerModels() == browser, "BR8 storage-down: the browser exists (never nullptr)");
        check(browseGuarded(*browser, QStringLiteral("x"), "BR8 storage-down") == unavailableMap(QStringLiteral("not_checked"), QStringLiteral("0"), QStringLiteral("not_checked")),
            "BR8 storage-down: a controlled unavailable map, never an empty successful list");
        bridge.reset();
    }
}

}  // namespace

void runBrowserTests()
{
    br1Unavailable();
    br1PositiveReports();
    br2Membership();
    br3FreshnessAfterTheRead();
    br4CatalogReadErrors();
    br5SeamBranches();
    br6ModelOnlyAndMetadata();
    br7SlotOrder();
    br8Bridge();
}
