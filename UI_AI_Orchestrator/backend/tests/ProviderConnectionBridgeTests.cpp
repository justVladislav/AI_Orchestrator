// L1-5c: the ProviderConnectionController on a REAL BackendBridge over a disposable SQLite database (a unique directory, removed after
// the bridge is gone). Scenario 4: each of the four bridge connects really acts (isolated with a QSignalBlocker and a synthetic
// signal), a model-only refresh cancels nothing, a report already queued or already published meets a mutation. Scenario 6: the
// property and typed accessor are the same stable object; the default bridge uses the runtime's own adapter; a storage-down bridge
// still has a controller and a controlled refusal; a bridge with a TEST_ONLY fake port is destroyed while a worker is in the port.
//
// No network (the only provider addresses are loopback-looking metadata that nothing ever connects to), no socket, no mock or paid Run,
// no OS credential store: the credential controller is only ever driven by a SYNTHETIC signal, never by set/remove of a key.

#include "ProviderConnectionTestSupport.hpp"

#include <ai/ui/BackendBridge.hpp>

#include <QSignalBlocker>

#include <deque>
#include <filesystem>
#include <fstream>
#include <optional>

namespace pct {

namespace {

namespace fs = std::filesystem;
namespace app = ai::application;

struct ReleaseGuard {
    std::vector<Latch*> latches;
    ~ReleaseGuard()
    {
        for (Latch* latch : latches) latch->set();
    }
};

// A unique directory outside every owner profile; removed (best effort) AFTER the bridge of the scenario is gone: the Workspace is
// declared before the bridge, so it is destroyed after it.
struct Workspace {
    fs::path root;
    explicit Workspace(const std::string& tag)
    {
        root = fs::temp_directory_path() / ("aio-l15c-" + tag + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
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

constexpr const char* kLoopbackLooking = "http://127.0.0.1:9/v1";

// ---- scenario 4: the four connects, model-only refresh, queued/published reports -----------------------------------------------

void bridgeSignalScenarios()
{
    Workspace work("sig");
    FaultLog faults;
    std::atomic<Latch*> currentGate {nullptr};
    std::deque<Latch> gates;
    ControllablePort port;
    port.setBehavior([&](int, const app::ModelDiscoveryRequest& request) {
        if (Latch* gate = currentGate.load()) faults.waited(gate->wait(), "bridge scenario: a port gate was not released");
        return okResult(request);
    });
    ReleaseGuard release;   // sets every gate before the bridge (and so the worker) is destroyed

    auto bridge = std::make_unique<BackendBridge>(work.databasePath(), port, nullptr);
    check(bridge->storageAvailable(), "bridge signals: the disposable database opened");
    PCC& ctrl = bridge->providerConnectionController();
    ProviderCatalogController& catalog = bridge->providerCatalogController();
    CredentialController& credentials = bridge->credentialController();
    Recorder rec(&ctrl);
    const QString pid = catalog.createProvider(QStringLiteral("p"), QStringLiteral("local"), QString::fromLatin1(kLoopbackLooking));
    check(!pid.isEmpty(), "bridge signals: a local provider was created through the real catalog controller");
    const std::string provider = str(pid);

    auto startBlocked = [&]() -> std::pair<quint64, Latch*> {
        gates.emplace_back();
        Latch* gate = &gates.back();
        release.latches.push_back(gate);
        currentGate.store(gate);
        const int before = port.calls();
        const quint64 id = ctrl.checkConnection(pid);
        check(id != 0 && port.waitCalls(before + 1), "bridge signals: a check is running inside the fake port");
        return {id, gate};
    };
    auto finish = [&](Latch* gate) {
        gate->set();
        check(processUntil([&] { return !ctrl.busy(); }), "bridge signals: the check chain ends");
        currentGate.store(nullptr);
    };

    // The four connects, one at a time. Without the signal, a mutation alone must NOT end the check (only the gate would tell later);
    // with the synthetic signal the check ends as Stale. No sentinel of the other controller's error is copied anywhere.
    struct Case {
        std::string name;
        std::function<void()> emitIt;
    };
    const std::vector<Case> cases = {
        {"catalogChanged", [&] { catalog.catalogChanged(); }},
        {"catalog operationFailed", [&] { catalog.operationFailed(QStringLiteral("x.code"), QStringLiteral("SENTINEL-MESSAGE-CAT")); }},
        {"credentialChanged", [&] { credentials.credentialChanged(pid, true); }},
        {"credential operationFailed", [&] { credentials.operationFailed(QStringLiteral("x.code"), QStringLiteral("SENTINEL-MESSAGE-CRED")); }},
    };
    for (const Case& c : cases) {
        const auto [id, gate] = startBlocked();
        const std::string finishedEntry = "F:" + std::to_string(id) + ":" + provider + ":stale";
        {
            QSignalBlocker blocker(&catalog);   // the metadata command still runs (the epoch moves) but announces nothing
            check(catalog.updateProvider(pid, QStringLiteral("p-") + QString::fromStdString(c.name), QStringLiteral("local"), QString::fromLatin1(kLoopbackLooking)),
                "bridge signals (" + c.name + "): the real metadata command succeeded");
        }
        check(ctrl.busy() && ctrl.viewFor(pid).value(QStringLiteral("state")).toString() == QStringLiteral("checking") && rec.indexOf(finishedEntry) < 0,
            "bridge signals (" + c.name + "): the mutation alone ended nothing: the signals are the only trigger");
        c.emitIt();
        check(rec.indexOf(finishedEntry) >= 0, "bridge signals (" + c.name + "): the connect reached the controller and the check ended as stale");
        check(ctrl.busy(), "bridge signals (" + c.name + "): the cancelled worker is still draining");
        finish(gate);
        check(ctrl.viewFor(pid).value(QStringLiteral("state")).toString() == QStringLiteral("stale"), "bridge signals (" + c.name + "): the view is stale");
        check(!rec.logContains("SENTINEL-MESSAGE") && !flatten(ctrl.viewFor(pid)).contains(QStringLiteral("SENTINEL-MESSAGE")),
            "bridge signals (" + c.name + "): the other controller's error text was copied nowhere");
    }

    // A model-only refresh: catalogChanged arrives, no provider scope was opened, so nothing is cancelled.
    {
        const auto [id, gate] = startBlocked();
        const QString model = catalog.createModel(pid, QStringLiteral("m-api"), QStringLiteral("M"), 1000, 100, 0, 0);
        check(!model.isEmpty(), "bridge signals (model-only): a model was created through the real controller (it refreshes and announces catalogChanged)");
        check(ctrl.busy() && ctrl.viewFor(pid).value(QStringLiteral("state")).toString() == QStringLiteral("checking") &&
                  rec.indexOf("F:" + std::to_string(id) + ":" + provider + ":stale") < 0,
            "bridge signals (model-only): the check was NOT cancelled");
        finish(gate);
        check(rec.indexOf("F:" + std::to_string(id) + ":" + provider + ":report") >= 0 && ctrl.viewFor(pid).value(QStringLiteral("state")).toString() == QStringLiteral("report"),
            "bridge signals (model-only): the check ended as a fresh report");
    }

    // A report that is already in the queue (the worker finished, the event loop has not run) meets a mutation.
    {
        currentGate.store(nullptr);
        const int finishedBefore = port.finished();
        const quint64 id = ctrl.checkConnection(pid);
        check(id != 0, "bridge signals (queued): request accepted");
        const auto deadline = std::chrono::steady_clock::now() + kBound;
        while (port.finished() <= finishedBefore && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
        check(port.finished() > finishedBefore, "bridge signals (queued): the request was sent and the worker is done (its poke is queued, not processed)");
        check(catalog.updateProvider(pid, QStringLiteral("p-queued"), QStringLiteral("local"), QString::fromLatin1(kLoopbackLooking)), "bridge signals (queued): a real mutation");
        check(rec.indexOf("F:" + std::to_string(id) + ":" + provider + ":stale") >= 0 && rec.indexOf("F:" + std::to_string(id) + ":" + provider + ":report") < 0,
            "bridge signals (queued): the finished request is judged by rule P: stale, not a report");
        check(processUntil([&] { return !ctrl.busy(); }) && ctrl.viewFor(pid).value(QStringLiteral("state")).toString() == QStringLiteral("stale"), "bridge signals (queued): and the view is stale");
    }

    // A report that is already published meets a mutation: the view reads it as stale and every view is announced as possibly different.
    {
        const quint64 id = ctrl.checkConnection(pid);
        check(id != 0 && processUntil([&] { return !ctrl.busy(); }) && ctrl.viewFor(pid).value(QStringLiteral("state")).toString() == QStringLiteral("report"),
            "bridge signals (published): a fresh report");
        const std::size_t mark = rec.log.size();
        check(catalog.updateProvider(pid, QStringLiteral("p-published"), QStringLiteral("local"), QString::fromLatin1(kLoopbackLooking)), "bridge signals (published): a real mutation");
        check(ctrl.viewFor(pid).value(QStringLiteral("state")).toString() == QStringLiteral("stale"), "bridge signals (published): the published report now reads as stale");
        check(rec.indexOf("V:", static_cast<int>(mark)) >= 0, "bridge signals (published): the controller announced that views may differ");
    }

    check(rec.allOnOwnerThread, "bridge signals: every signal ran on the owner thread");
    bridge.reset();
    check(faults.count() == 0, "bridge signals: no fixture fault (a gate budget that ran out would be recorded here)");
    for (const std::string& fault : faults.take()) fixtureFaults().record("bridge signals: " + fault);
}

// ---- scenario 6: composition and teardown --------------------------------------------------------------------------------------

void bridgeComposition()
{
    // The default bridge: the runtime's own discovery adapter. A cloud kind is rejected by the adapter before any credential or network
    // use, so this never touches a key store or the network.
    {
        Workspace work("default");
        auto bridge = std::make_unique<BackendBridge>(work.databasePath(), nullptr);
        PCC& ctrl = bridge->providerConnectionController();
        check(bridge->providerConnection() == &ctrl && bridge->providerConnection() == bridge->providerConnection(), "bridge composition: the property and the typed accessor are the same stable object");
        check(bridge->property("providerConnection").value<QObject*>() == &ctrl, "bridge composition: the Q_PROPERTY reads the same object through the meta object");
        Recorder rec(&ctrl);
        const QString id = bridge->providerCatalogController().createProvider(QStringLiteral("cloud"), QStringLiteral("openai"), QStringLiteral("https://api.openai.com/v1"));
        check(!id.isEmpty(), "bridge composition: an existing cloud kind provider");
        check(ctrl.checkConnection(id) == 1, "bridge composition: the check is accepted");
        check(processUntil([&] { return !ctrl.busy(); }), "bridge composition: it ends through the queued Post / timer");
        const QVariantMap view = ctrl.viewFor(id);
        check(view.value(QStringLiteral("state")).toString() == QStringLiteral("error") && view.value(QStringLiteral("errorCode")).toString() == QStringLiteral("provider.unsupported_kind"),
            "bridge composition: the runtime adapter refused the kind (provider.unsupported_kind), no key and no network");
        check(rec.indexOf("F:1:" + str(id) + ":error") >= 0 && rec.allOnOwnerThread, "bridge composition: one terminal, on the owner thread");
        bridge.reset();
    }

    // Storage down: a database path BELOW an ordinary file. The controller exists and refuses in a controlled way; it never reports success.
    {
        Workspace work("down");
        const fs::path blocker = work.root / "blocker";
        {
            std::ofstream file(blocker, std::ios::binary);
            file << "x";
        }
        auto bridge = std::make_unique<BackendBridge>(QString::fromStdWString((blocker / "sub" / "orchestrator.sqlite3").wstring()), nullptr);
        check(!bridge->storageAvailable(), "bridge storage-down: the storage is unavailable");
        PCC* ctrl = &bridge->providerConnectionController();
        check(ctrl != nullptr && bridge->providerConnection() == ctrl, "bridge storage-down: the controller exists (never nullptr)");
        Recorder rec(ctrl);
        check(ctrl->checkConnection(QStringLiteral("x")) == 0, "bridge storage-down: a check is refused");
        const QVariantMap view = ctrl->viewFor(QStringLiteral("x"));
        check(view.value(QStringLiteral("state")).toString() == QStringLiteral("not_checked") &&
                  view.value(QStringLiteral("refusal")).toMap().value(QStringLiteral("code")).toString() == QStringLiteral("provider.storage_error") &&
                  view.value(QStringLiteral("listPublished")).toBool() == false && view.value(QStringLiteral("modelCount")).toULongLong() == 0,
            "bridge storage-down: the view is not_checked with the storage refusal, never an empty successful list");
        check(rec.indexOf("X:x:provider.storage_error") >= 0 && rec.countWithPrefix("F:") == 0, "bridge storage-down: checkRefused and no terminal");
        bridge.reset();
    }

    // A TEST_ONLY fake port over the bridge: destroyed while a worker is inside the port.
    {
        Workspace work("down-port");
        Latch never;
        FaultLog faults;
        std::atomic<int> seen {-1};
        ControllablePort port;   // outlives the bridge
        ReleaseGuard release {{&never}};
        port.setBehavior([&](int, const app::ModelDiscoveryRequest& request) {
            seen.store(static_cast<int>(faults.waited(never.waitOrStop(request.stop), "bridge teardown: neither a release nor a stop reached the fake port")));
            return okResult(request);
        });
        auto bridge = std::make_unique<BackendBridge>(work.databasePath(), port, nullptr);
        PCC& ctrl = bridge->providerConnectionController();
        const QString id = bridge->providerCatalogController().createProvider(QStringLiteral("p"), QStringLiteral("local"), QString::fromLatin1(kLoopbackLooking));
        check(!id.isEmpty() && ctrl.checkConnection(id) == 1, "bridge teardown: a check on loopback-looking metadata is accepted");
        check(port.waitCalls(1), "bridge teardown: the worker is inside the fake port");
        bridge.reset();   // controller timer stopped, worker stopped and joined, then the controllers and the runtime go
        check(seen.load() == static_cast<int>(WaitResult::Stopped), "bridge teardown: the fake saw stop_requested and ended by Stopped (not by a release, not by the budget)");
        check(port.concurrent() == 0 && port.finished() == 1, "bridge teardown: the worker was joined before the dependencies went");
        processFor(150ms);
        check(port.calls() == 1, "bridge teardown: no callback or request after the destruction");
        check(faults.count() == 0, "bridge teardown: no fixture fault");
        for (const std::string& fault : faults.take()) fixtureFaults().record("bridge teardown: " + fault);
    }
}

}  // namespace

void runBridgeTests()
{
    bridgeSignalScenarios();
    bridgeComposition();
}

}  // namespace pct
