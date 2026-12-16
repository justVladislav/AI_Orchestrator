// L1-5c: ProviderConnectionController (the Qt adapter over the accepted ConnectionCheckCoordinator), headless. QCoreApplication and the
// event loop only. Scenarios 1, 2, 3, 5 of the task live here (API/maps/selection, queued Post and the real QTimer, ordering and
// re-entrancy, the service -> controller V12 sequences over the accepted RealModelDiscovery with a FAKE http client); scenarios 4 and 6
// (the four bridge connects; composition and teardown on a real BackendBridge) are in ProviderConnectionBridgeTests.cpp.
//
// No network, no socket, no OS credential store, no user key, no Ollama. Every wait is finite. A fixture wait that runs out is a
// fixture FAULT recorded thread-safely and audited after the worker is joined; it is never mistaken for a stop.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ProviderConnectionTestSupport.hpp"

#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/application/providers/CredentialManagementService.hpp>
#include <ai/backend/RealModelDiscovery.hpp>
#include <ai/http/IHttpClient.hpp>

#include <QSignalBlocker>

#include <cctype>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>

using namespace pct;
namespace app = ai::application;

namespace {

struct ReleaseGuard {
    std::vector<Latch*> latches;
    ~ReleaseGuard()
    {
        for (Latch* latch : latches) latch->set();
    }
};

const QString kFffd = QString(QChar(0xFFFD));

QVariantMap richReportExpectation(const QString& requestId)
{
    QVariantMap map = defaultMap(QStringLiteral("report"), requestId);
    map.insert(QStringLiteral("reachability"), QStringLiteral("reachable"));
    map.insert(QStringLiteral("verdict"), QStringLiteral("model-list-ok"));
    map.insert(QStringLiteral("transportCause"), QStringLiteral("none"));
    map.insert(QStringLiteral("hasTransportCause"), true);
    map.insert(QStringLiteral("httpStatus"), int(200));
    map.insert(QStringLiteral("safeMessage"), QStringLiteral("The server returned a list of models."));
    map.insert(QStringLiteral("listPublished"), true);
    map.insert(QStringLiteral("completenessKind"), QStringLiteral("complete"));
    map.insert(QStringLiteral("completenessReason"), QStringLiteral("none"));
    map.insert(QStringLiteral("modelCount"), qulonglong(2));
    QVariantList models;
    models.push_back(modelRow(QStringLiteral("alpha"), QString(), false));
    models.push_back(modelRow(QStringLiteral("be") + kFffd + QStringLiteral("ta"), QStringLiteral("vendor"), true));
    map.insert(QStringLiteral("models"), models);
    map.insert(QStringLiteral("checkedUrl"), QStringLiteral("http://127.0.0.1:9/v1/models"));
    map.insert(QStringLiteral("hasCheckedUrl"), true);
    map.insert(QStringLiteral("requestsSubmitted"), int(1));
    return map;
}

ai::common::Result<app::ModelDiscoveryReport> richReport(const app::ModelDiscoveryRequest& request)
{
    app::ModelDiscoveryReport report = makeReport(request.config, {"alpha", std::string("be") + '\x01' + "ta"});
    report.list.models[1].ownedBy = std::string("vendor");
    return ai::common::Result<app::ModelDiscoveryReport>::ok(std::move(report));
}

// ---- 1. API, maps, selection ---------------------------------------------------------------------------------------------

void apiAndMaps()
{
    Latch gate;
    Fixture f;
    ReleaseGuard release {{&gate}};
    f.port.setBehavior([&](int call, const app::ModelDiscoveryRequest& request) -> ai::common::Result<app::ModelDiscoveryReport> {
        if (call == 1) return richReport(request);
        if (call == 2) return errorResult("credential.missing", "SECRET-MESSAGE-Q");
        if (call == 4) static_cast<void>(f.hold(gate, "gate (api)"));
        return okResult(request);
    });
    const std::string p1s = f.catalog.add("p1");
    const QString p1 = q(p1s);

    check(f.ctrl->providerId().isEmpty() && f.ctrl->state() == QStringLiteral("not_checked") && !f.ctrl->busy() && f.ctrl->checkingProviderId().isEmpty(),
        "api: the defaults");
    check(f.ctrl->report() == defaultMap(), "api: the default report map has every key at its default");
    check(f.ctrl->viewFor(QStringLiteral("never-seen")) == defaultMap(), "api: an unknown provider reads as the default map");
    check(f.ctrl->property("state").toString() == QStringLiteral("not_checked") && f.ctrl->property("busy").toBool() == false &&
              f.ctrl->property("providerId").toString().isEmpty() && f.ctrl->property("checkingProviderId").toString().isEmpty() &&
              f.ctrl->property("report").toMap() == defaultMap(),
        "api: the five Q_PROPERTYs are readable through the meta object");

    // a report with server strings
    check(f.ctrl->checkConnection(p1) == 1, "api: request 1 accepted");
    check(processUntil([&] { return !f.ctrl->busy(); }), "api: request 1 finishes through the event loop");
    check(f.rec->countWithPrefix("F:") == 1 && f.rec->indexOf("F:1:" + p1s + ":report") >= 0, "api: one checkFinished(1, p1, report)");
    const QVariantMap expected1 = richReportExpectation(QStringLiteral("1"));
    check(f.ctrl->viewFor(p1) == expected1, "api: the full report map equals the literal expectation (sanitised display, no raw id)");
    check(f.ctrl->report() == defaultMap(), "api: report() is the SELECTED provider's view, and nothing is selected yet");
    f.ctrl->selectProvider(p1);
    check(f.ctrl->providerId() == p1 && f.ctrl->state() == QStringLiteral("report") && f.ctrl->report() == expected1 && f.rec->indexOf("P") >= 0,
        "api: selecting the provider shows its view and notifies providerChanged");
    check(!expected1.contains(QStringLiteral("rawModelIds")) && !f.ctrl->viewFor(p1).contains(QStringLiteral("rawModelIds")), "api: no rawModelIds key");
    check(!flatten(f.ctrl->viewFor(p1)).contains(QChar(1)), "api: the raw control byte of the server id is nowhere in the map");

    // an operational error
    check(f.ctrl->checkConnection(p1) == 2 && processUntil([&] { return !f.ctrl->busy(); }), "api: request 2");
    QVariantMap errorExpectation = defaultMap(QStringLiteral("error"), QStringLiteral("2"));
    errorExpectation.insert(QStringLiteral("errorCode"), QStringLiteral("credential.missing"));
    errorExpectation.insert(QStringLiteral("errorText"), QStringLiteral("No credential is stored for this provider."));
    check(f.ctrl->viewFor(p1) == errorExpectation, "api: the error map: closed code and fixed sentence, no report fields");
    check(!flatten(f.ctrl->viewFor(p1)).contains(QStringLiteral("SECRET-MESSAGE-Q")) && !f.rec->logContains("SECRET-MESSAGE-Q"),
        "api: the message of the failure is in no map and in no signal");

    // a stale record
    check(f.ctrl->checkConnection(p1) == 3 && processUntil([&] { return !f.ctrl->busy(); }), "api: request 3");
    check(f.ctrl->viewFor(p1).value(QStringLiteral("state")).toString() == QStringLiteral("report"), "api: request 3 is a fresh report");
    f.catalog.rename(p1s, "p1b");
    check(f.ctrl->viewFor(p1) == defaultMap(QStringLiteral("stale"), QStringLiteral("3")), "api: after a mutation the map is Stale and holds no old list");

    // a busy overlay and a refusal
    {
        std::optional<app::MutationScope> scope;
        check(!f.catalog.service.openMutationScope(scope, p1s).has_value(), "api: a mutation scope is open");
        check(f.ctrl->checkConnection(p1) == 0, "api: a refused request returns 0");
        check(f.rec->indexOf("X:" + p1s + ":provider.config_busy") >= 0, "api: checkRefused(p1, provider.config_busy)");
        QVariantMap busy = defaultMap(QStringLiteral("busy"), QStringLiteral("3"));
        busy.insert(QStringLiteral("refusal"), refusalMap(QStringLiteral("provider.config_busy"), false));
        check(f.ctrl->viewFor(p1) == busy, "api: while the mutation is open the view is Busy with a refusal that is not retryable");
        scope.reset();
        QVariantMap stale = defaultMap(QStringLiteral("stale"), QStringLiteral("3"));
        stale.insert(QStringLiteral("refusal"), refusalMap(QStringLiteral("provider.config_busy"), true));
        check(f.ctrl->viewFor(p1) == stale, "api: after the scope closed the view is Stale and the refusal retryable");
    }

    // cancelling, then cancelled
    check(f.ctrl->checkConnection(p1) == 4, "api: request 4 accepted");
    check(f.port.waitCalls(4), "api: worker 4 entered");
    check(f.ctrl->viewFor(p1) == defaultMap(QStringLiteral("checking"), QStringLiteral("4")), "api: a running check reads as checking (the refusal was cleared by the accepted request)");
    check(f.ctrl->cancel(), "api: cancel");
    check(f.ctrl->viewFor(p1) == defaultMap(QStringLiteral("cancelling"), QStringLiteral("4")), "api: a draining cancelled check reads as cancelling");
    gate.set();
    check(processUntil([&] { return !f.ctrl->busy(); }), "api: the drain ends");
    check(f.ctrl->viewFor(p1) == defaultMap(QStringLiteral("cancelled"), QStringLiteral("4")) && f.rec->indexOf("F:4:" + p1s + ":cancelled") >= 0,
        "api: cancelled map and checkFinished(4, cancelled)");
    check(f.rec->allOnOwnerThread, "api: every signal ran on the owner thread");
    check(f.audit("api") == 0, "api: the final audit found no fixture fault");
}

void exactRequestIdText()
{
    const std::uint64_t big = 9007199254740993ULL;   // 2^53 + 1: not representable as a JavaScript number
    Fixture f([big](PCC::TestOptions& options, Fixture&) { options.coordinator.firstRequestId = big; });
    const std::string p = f.catalog.add("p");
    check(f.ctrl->checkConnection(q(p)) == big, "request id: the C++ command returns the exact quint64");
    check(processUntil([&] { return !f.ctrl->busy(); }), "request id: finishes");
    check(f.rec->indexOf("F:9007199254740993:" + p + ":report") >= 0, "request id: the signal carries the exact quint64");
    check(f.ctrl->viewFor(q(p)).value(QStringLiteral("requestId")).toString() == QStringLiteral("9007199254740993"), "request id: the map carries the exact decimal STRING");
    check(f.audit("request id") == 0, "request id: no fixture fault");
}

// ---- 2. selection and the handoff Checking(A) -> Checking(B) -------------------------------------------------------------

void selectionAndHandoff()
{
    Latch gate;
    Fixture f;
    ReleaseGuard release {{&gate}};
    f.port.setBehavior([&](int call, const app::ModelDiscoveryRequest& request) {
        if (call == 1) static_cast<void>(f.hold(gate, "gate (selection)"));
        return okResult(request);
    });
    const std::string as = f.catalog.add("A");
    const std::string bs = f.catalog.add("B");
    const QString a = q(as);
    const QString b = q(bs);

    check(f.ctrl->checkConnection(a) == 1 && f.port.waitCalls(1), "selection: A is checked and running");
    f.ctrl->selectProvider(b);
    check(f.ctrl->providerId() == b && f.ctrl->state() == QStringLiteral("not_checked") && f.ctrl->busy() && f.ctrl->checkingProviderId() == a,
        "selection: choosing B does not cancel A; B shows not_checked, busy stays true, the checking provider is A");
    check(f.ctrl->report() == f.ctrl->viewFor(b) && f.ctrl->report() == defaultMap(), "selection: report() is B's view only");
    check(f.ctrl->viewFor(a) == defaultMap(QStringLiteral("checking"), QStringLiteral("1")), "selection: viewFor(A) is checking with A's request id and B's view is untouched");
    check(f.port.calls() == 1, "selection: no second request was started");

    // Checking(A) -> Checking(B): the core phase and busy do not change, the observable state does.
    const std::size_t mark = f.rec->log.size();
    const std::size_t stateMark = f.rec->busyAtState.size();
    check(f.ctrl->checkConnection(b) == 2, "selection: B is requested while A runs");
    check(f.rec->indexOf("F:1:" + as + ":superseded", static_cast<int>(mark)) >= 0, "selection: A ended as superseded");
    check(f.rec->indexOf("S", static_cast<int>(mark)) >= 0, "selection: stateChanged was notified although the phase and busy did not change");
    bool alwaysBusy = f.rec->busyAtState.size() > stateMark;
    for (std::size_t i = stateMark; i < f.rec->busyAtState.size(); ++i) alwaysBusy = alwaysBusy && f.rec->busyAtState[i];
    check(alwaysBusy, "selection: busy never read false at a state notification of the handoff");
    check(f.ctrl->checkingProviderId() == b && f.ctrl->busy() && f.ctrl->state() == QStringLiteral("checking"), "selection: the checking provider is now B");
    check(f.ctrl->viewFor(a) == defaultMap(), "selection: the superseded A left no record");

    gate.set();
    check(processUntil([&] { return !f.ctrl->busy(); }), "selection: the chain ends");
    check(f.rec->indexOf("F:2:" + bs + ":report") >= 0 && f.rec->countWithPrefix("F:") == 2, "selection: exactly one terminal per accepted id (1 superseded, 2 report)");
    check(f.ctrl->viewFor(b).value(QStringLiteral("state")).toString() == QStringLiteral("report") && f.ctrl->viewFor(b).value(QStringLiteral("requestId")).toString() == QStringLiteral("2") &&
              f.ctrl->viewFor(a) == defaultMap(),
        "selection: identities are not mixed (B has the report of request 2, A none)");
    check(f.ctrl->state() == QStringLiteral("report"), "selection: the selected provider B now reads report");
    check(f.port.maxConcurrent() == 1, "selection: never two discover calls at once");
    check(f.audit("selection") == 0, "selection: no fixture fault");
}

// ---- 3. the queued Post, the delivery failures and the real QTimer -------------------------------------------------------

void queuedPostAndTimer()
{
    // (a) the product constructor: a real worker thread, the queued Qt Post.
    {
        std::mutex mutex;
        std::thread::id workerThread;
        Fixture f;
        f.port.setBehavior([&](int, const app::ModelDiscoveryRequest& request) {
            std::lock_guard<std::mutex> lock(mutex);
            workerThread = std::this_thread::get_id();
            return okResult(request);
        });
        const std::string p = f.catalog.add("p");
        check(f.ctrl->checkConnection(q(p)) == 1, "queued: request accepted");
        check(processUntil([&] { return !f.ctrl->busy(); }), "queued: finished through the event loop");
        {
            std::lock_guard<std::mutex> lock(mutex);
            check(workerThread != std::this_thread::get_id(), "queued: discover ran on a worker thread, not the owner thread");
        }
        check(f.rec->countWithPrefix("F:") == 1 && f.rec->indexOf("F:1:" + p + ":report") >= 0, "queued: exactly one terminal for the accepted id");
        check(f.rec->allOnOwnerThread, "queued: every signal ran on the owner thread");
        check(f.audit("queued") == 0, "queued: no fixture fault");
    }

    // (b) a delivery that fails: only the event loop and the REAL timer finish the request.
    struct Mode {
        ManualPost::Mode mode;
        const char* name;
    };
    for (const Mode& m : {Mode {ManualPost::Mode::Reject, "reject"}, Mode {ManualPost::Mode::Throw, "throw"}, Mode {ManualPost::Mode::Inline, "inline"}}) {
        const std::string name = std::string("post ") + m.name;
        std::unique_ptr<Fixture> f = Fixture::withPost(m.mode);
        const std::string p = f->catalog.add("p");
        check(f->ctrl->checkConnection(q(p)) == 1, name + ": request accepted");
        // No manual pump and no further command: ONLY the event loop (and with it the real 50 ms timer) runs.
        check(processUntil([&] { return !f->ctrl->busy(); }), name + ": the request finished without any new command");
        check(f->post.calls() >= 1, name + ": Post really was called by the worker");
        check(f->ticks.load() >= 1 && f->busyTicks.load() >= 1, name + ": the timer path ran (a busy tick reached the pump)");
        check(f->rec->countWithPrefix("F:") == 1 && f->rec->indexOf("F:1:" + p + ":report") >= 0, name + ": exactly one terminal, a report");
        check(f->ctrl->viewFor(q(p)).value(QStringLiteral("state")).toString() == QStringLiteral("report"), name + ": the report is published");
        check(f->rec->allOnOwnerThread, name + ": no signal from the worker thread");
        if (m.mode == ManualPost::Mode::Reject) check(f->post.queued() == 0, name + ": nothing was delivered by Post");
        if (m.mode == ManualPost::Mode::Throw) {
            check(!f->rec->logContains(ManualPost::kThrowSentinel) && !flatten(f->ctrl->viewFor(q(p))).contains(QString::fromLatin1(ManualPost::kThrowSentinel)),
                name + ": the exception text of Post is nowhere");
        }
        check(f->audit(name) == 0, name + ": no fixture fault");
    }

    // (c) CONTROL: the same rejected Post without the timer makes no progress, so the timer is what provides it.
    {
        std::unique_ptr<Fixture> f = Fixture::withPost(ManualPost::Mode::Reject, /*timer=*/false);
        const std::string p = f->catalog.add("p");
        check(f->ctrl->checkConnection(q(p)) == 1, "control: request accepted");
        check(processUntil([&] { return f->post.calls() >= 1; }), "control: the worker published and its Post was rejected");
        processFor(300ms);
        check(f->ctrl->busy() && f->ticks.load() == 0 && f->rec->countWithPrefix("F:") == 0, "control: without the timer nothing finishes the request");
        check(!f->ctrl->cancel(), "control: an owner entry (cancel) collects the finished worker instead of cancelling it");
        check(!f->ctrl->busy() && f->rec->indexOf("F:1:" + p + ":report") >= 0, "control: and the report is then published");
        check(f->audit("control") == 0, "control: no fixture fault");
    }

    // (d) an idle timer calls nothing.
    {
        Fixture f([](PCC::TestOptions&, Fixture&) {});
        const std::string p = f.catalog.add("p");
        static_cast<void>(p);
        check(processUntil([&] { return f.ticks.load() >= 4; }, 5000ms), "idle timer: ticks happen");
        check(f.idleTicks.load() >= 4 && f.busyTicks.load() == 0, "idle timer: every tick saw an idle controller");
        check(f.port.calls() == 0 && f.rec->log.empty() && !f.ctrl->busy(), "idle timer: the port was not called and no signal was emitted");
        check(f.audit("idle timer") == 0, "idle timer: no fixture fault");
    }
}

// ---- 4. order and re-entrancy --------------------------------------------------------------------------------------------

void orderAndReentrancy()
{
    // (a) a terminal collected by the entry comes BEFORE the entry's own refusal.
    {
        std::unique_ptr<Fixture> f = Fixture::withPost(ManualPost::Mode::Reject, /*timer=*/false);
        const std::string p1 = f->catalog.add("p1");
        const std::string p2 = f->catalog.add("p2");
        check(f->ctrl->checkConnection(q(p1)) == 1, "order: request 1");
        check(processUntil([&] { return f->post.calls() >= 1; }), "order: worker 1 published, its Post was rejected");
        std::optional<app::MutationScope> scope;
        check(!f->catalog.service.openMutationScope(scope, p2).has_value(), "order: a scope of p2 is open");
        check(f->ctrl->checkConnection(q(p2)) == 0, "order: request 2 is refused");
        const int finished = f->rec->indexOf("F:1:" + p1 + ":report");
        const int refused = f->rec->indexOf("X:" + p2 + ":provider.config_busy");
        check(finished >= 0 && refused == finished + 1, "order: checkFinished(1) is immediately followed by checkRefused(p2): one ordered stream");
        scope.reset();
        check(f->audit("order a") == 0, "order a: no fixture fault");
    }

    // (b) a slot of checkFinished calls back (request, select, cancel): the batches stay in order.
    {
        Latch gate2;
        Fixture f;
        ReleaseGuard release {{&gate2}};
        f.port.setBehavior([&](int call, const app::ModelDiscoveryRequest& request) {
            if (call == 2) static_cast<void>(f.hold(gate2, "gate2 (reentrancy)"));
            return okResult(request);
        });
        const std::string p1 = f.catalog.add("p1");
        const std::string p2 = f.catalog.add("p2");
        QObject holder;
        bool reentered = false;
        quint64 nested = 0;
        QObject::connect(f.ctrl.get(), &PCC::checkFinished, &holder, [&](quint64 id, const QString&, const QString&) {
            if (id != 1 || reentered) return;
            reentered = true;
            nested = f.ctrl->checkConnection(q(p2));
            f.ctrl->selectProvider(q(p1));
            f.ctrl->cancel();
        });
        check(f.ctrl->checkConnection(q(p1)) == 1, "reentrancy: request 1");
        check(processUntil([&] { return reentered; }), "reentrancy: the slot ran");
        gate2.set();
        check(processUntil([&] { return !f.ctrl->busy(); }), "reentrancy: everything drains");
        check(nested == 2, "reentrancy: the nested request was accepted from inside the slot");
        const int f1 = f.rec->indexOf("F:1:" + p1 + ":report");
        const int v1 = f.rec->indexOf("V:" + p1, f1);
        const int v2 = f.rec->indexOf("V:" + p2, f1);
        const int f2 = f.rec->indexOf("F:2:" + p2 + ":cancelled");
        check(f1 >= 0 && v1 > f1 && v2 > v1 && f2 > v2, "reentrancy: the rest of the first batch is emitted BEFORE anything of the nested batches, in call order");
        check(f.rec->countWithPrefix("F:") == 2, "reentrancy: exactly one terminal per accepted id");
        check(f.ctrl->viewFor(q(p2)).value(QStringLiteral("state")).toString() == QStringLiteral("cancelled") && f.ctrl->providerId() == q(p1),
            "reentrancy: the final state is consistent");
        check(f.port.maxConcurrent() == 1 && f.rec->allOnOwnerThread, "reentrancy: at most one discover call, all signals on the owner thread");
        check(f.audit("reentrancy") == 0, "reentrancy: no fixture fault");
    }

    // (c) the controller is destroyed from inside a checkFinished slot.
    {
        Fixture f;
        const std::string p = f.catalog.add("p");
        QObject holder;
        bool destroyed = false;
        QObject::connect(f.ctrl.get(), &PCC::checkFinished, &holder, [&](quint64, const QString&, const QString&) {
            if (destroyed) return;
            destroyed = true;
            f.ctrl.reset();   // destroyed while its own batch is being emitted
        });
        check(f.ctrl->checkConnection(q(p)) == 1, "destroy in checkFinished: request");
        check(processUntil([&] { return destroyed; }), "destroy in checkFinished: the slot ran");
        const std::size_t size = f.rec->log.size();
        check(f.rec->indexOf("F:1:" + p + ":report") >= 0 && f.rec->indexOf("V:" + p, f.rec->indexOf("F:1:" + p + ":report")) < 0,
            "destroy in checkFinished: nothing of the batch after the terminal was emitted");
        processFor(200ms);
        check(f.rec->log.size() == size, "destroy in checkFinished: no further signal after the event queue was processed");
        check(f.port.concurrent() == 0 && f.port.finished() == 1, "destroy in checkFinished: the worker is gone");
        check(f.audit("destroy in checkFinished") == 0, "destroy in checkFinished: no fixture fault");
    }

    // (d) the controller is destroyed from inside a stateChanged / viewChanged slot while its worker is still in the port.
    for (int variant = 0; variant < 2; ++variant) {
        const std::string name = variant == 0 ? "destroy in stateChanged" : "destroy in viewChanged";
        Latch never;
        std::atomic<int> seen {-1};
        Fixture f;
        ReleaseGuard release {{&never}};
        f.port.setBehavior([&](int, const app::ModelDiscoveryRequest& request) {
            seen.store(static_cast<int>(f.holdOrStop(never, request.stop, "never (" + name + ")")));
            return okResult(request);
        });
        const std::string p = f.catalog.add("p");
        QObject holder;
        bool destroyed = false;
        auto destroyIfBusy = [&]() {
            if (destroyed || !f.ctrl || !f.ctrl->busy()) return;
            destroyed = true;
            f.ctrl.reset();
        };
        if (variant == 0) QObject::connect(f.ctrl.get(), &PCC::stateChanged, &holder, destroyIfBusy);
        else QObject::connect(f.ctrl.get(), &PCC::viewChanged, &holder, [&](const QString&) { destroyIfBusy(); });
        check(f.ctrl->checkConnection(q(p)) == 1 || destroyed, name + ": request accepted (or the controller is already gone)");
        check(destroyed, name + ": the slot destroyed the controller");
        const std::size_t size = f.rec->log.size();
        check(seen.load() == static_cast<int>(WaitResult::Stopped), name + ": the worker saw stop_requested and ended by Stopped (not by a release, not by the budget)");
        check(f.port.concurrent() == 0 && f.port.finished() == 1, name + ": the worker was joined");
        processFor(200ms);
        check(f.rec->log.size() == size, name + ": no signal after the destruction");
        check(f.audit(name) == 0, name + ": no fixture fault");
    }
}

// ---- 5. V12: service -> controller, no network ---------------------------------------------------------------------------

class SyncStore final : public app::ICredentialStore {
public:
    explicit SyncStore(FaultLog* faults) : faults_(faults) {}

    std::atomic<bool> armStore {false};
    Latch storeEntered;
    Latch storeRelease;
    mutable std::atomic<bool> armLoad {false};
    mutable Latch loadEntered;
    mutable Latch loadRelease;

    ai::common::Result<void> store(const std::string& reference, const std::string& secret) override
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            secrets_[reference] = secret;
        }
        ++stores_;
        if (armStore.exchange(false)) {   // the barrier is OUTSIDE the store mutex: the value is already new, the mutation is not over
            storeEntered.set();
            faults_->waited(storeRelease.wait(), "SyncStore: the store barrier was not released");
        }
        return ai::common::Result<void>::ok();
    }
    [[nodiscard]] ai::common::Result<std::optional<std::string>> load(const std::string& reference) const override
    {
        std::optional<std::string> value;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto found = secrets_.find(reference);
            if (found != secrets_.end()) value = found->second;
        }
        ++loads_;
        if (armLoad.exchange(false)) {   // the value was read BEFORE the barrier: the worker holds the OLD secret
            loadEntered.set();
            faults_->waited(loadRelease.wait(), "SyncStore: the load barrier was not released");
        }
        return ai::common::Result<std::optional<std::string>>::ok(value);
    }
    ai::common::Result<void> remove(const std::string& reference) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        secrets_.erase(reference);
        return ai::common::Result<void>::ok();
    }
    /// An outside write that bypasses every service (and so the gate).
    void setSilently(const std::string& reference, const std::string& secret)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        secrets_[reference] = secret;
    }
    [[nodiscard]] int loads() const { return loads_.load(); }

private:
    FaultLog* faults_;
    mutable std::mutex mutex_;
    std::map<std::string, std::string> secrets_;
    std::atomic<int> stores_ {0};
    mutable std::atomic<int> loads_ {0};
};

class BarrierRepo final : public app::IProviderRepository {
public:
    explicit BarrierRepo(FaultLog* faults) : faults_(faults) {}

    std::optional<std::chrono::system_clock::time_point> fixedUpdatedAt;   // set before any thread starts
    std::atomic<bool> armUpdate {false};
    std::atomic<bool> failNextUpdate {false};
    std::atomic<bool> throwNextUpdate {false};
    Latch updateEntered;
    Latch updateRelease;

    ai::common::Result<app::Provider> insert(app::Provider provider) override
    {
        if (fixedUpdatedAt) provider.updatedAt = *fixedUpdatedAt;
        return inner_.insert(std::move(provider));
    }
    ai::common::Result<app::Provider> update(app::Provider provider) override
    {
        if (armUpdate.exchange(false)) {
            updateEntered.set();
            faults_->waited(updateRelease.wait(), "BarrierRepo: the update barrier was not released");
        }
        if (throwNextUpdate.exchange(false)) throw std::runtime_error("SENTINEL-REPO-EXC");
        if (failNextUpdate.exchange(false)) {
            return ai::common::Result<app::Provider>::failure({"persistence.write_failed", "SENTINEL-REPO-TEXT"});
        }
        if (fixedUpdatedAt) provider.updatedAt = *fixedUpdatedAt;   // the persisted timestamp does not change: only the gate can tell
        return inner_.update(std::move(provider));
    }
    [[nodiscard]] ai::common::Result<std::optional<app::Provider>> findById(const app::ProviderId& id) const override { return inner_.findById(id); }
    [[nodiscard]] ai::common::Result<std::vector<app::Provider>> listAll() const override { return inner_.listAll(); }

private:
    FaultLog* faults_;
    app::InMemoryProviderRepository inner_;
};

class SyncHttp final : public ai::http::IHttpClient {
public:
    ai::http::HttpResponse send(const ai::http::HttpRequest& request) override
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requests_.push_back(request);
        }
        ++sends_;
        ai::http::HttpResponse reply;
        reply.statusCode = 200;
        reply.body = R"json({"object":"list","data":[{"id":"alpha"}]})json";
        reply.transportAttempts = 1;
        reply.connectAttempts = 1;
        reply.nativeCurlCode = 0;
        return reply;
    }
    [[nodiscard]] int sends() const { return sends_.load(); }
    [[nodiscard]] std::string lastAuthorization() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (requests_.empty()) return {};
        for (const auto& [name, value] : requests_.back().headers) {
            std::string lower = name;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower == "authorization") return value;
        }
        return {};
    }

private:
    mutable std::mutex mutex_;
    std::vector<ai::http::HttpRequest> requests_;
    std::atomic<int> sends_ {0};
};

struct V12Rig {
    FaultLog faults;
    BarrierRepo repo {&faults};
    app::InMemoryModelRepository models;
    app::ProviderCatalogService catalog {repo, models};
    SyncStore store {&faults};
    app::CredentialManagementService credentials {store, catalog};
    SyncHttp http;
    ai::backend::RealModelDiscovery discovery {catalog, store, http};
    std::unique_ptr<PCC> ctrl;
    std::unique_ptr<Recorder> rec;
    std::string provider;
    QString providerQ;
    bool audited = false;

    V12Rig()
    {
        repo.fixedUpdatedAt = std::chrono::system_clock::time_point(std::chrono::milliseconds(1700000000000LL));
        auto created = catalog.createProvider(app::CreateProviderRequest {"v12", "local", "http://127.0.0.1:9/v1", true, std::nullopt});
        if (!created.success()) throw std::runtime_error("V12 fixture: createProvider failed");
        provider = created.value();
        providerQ = q(provider);
        ctrl = std::make_unique<PCC>(discovery, catalog, nullptr);
        rec = std::make_unique<Recorder>(ctrl.get());
    }
    V12Rig(const V12Rig&) = delete;
    V12Rig& operator=(const V12Rig&) = delete;
    ~V12Rig()
    {
        // A failed check must never leave a worker or a helper blocked: every barrier is released before the audit.
        store.storeRelease.set();
        store.loadRelease.set();
        repo.updateRelease.set();
        audit("v12 teardown");
    }
    std::size_t audit(const std::string& what, FaultLog& sink = fixtureFaults())
    {
        if (audited) return 0;
        audited = true;
        rec.reset();
        ctrl.reset();
        const std::vector<std::string> found = faults.take();
        for (const std::string& fault : found) sink.record(what + ": " + fault);
        return found.size();
    }

    bool setKey(const std::string& secret) { return credentials.setCredential(provider, secret).success(); }
    /// One check to the end; returns the request id.
    quint64 runCheck()
    {
        const quint64 id = ctrl->checkConnection(providerQ);
        if (id != 0) processUntil([&] { return !ctrl->busy(); });
        return id;
    }
    [[nodiscard]] std::string state() const { return str(ctrl->viewFor(providerQ).value(QStringLiteral("state")).toString()); }
    [[nodiscard]] std::string reference() const { return "provider:" + provider; }
};

void v12KeyReplacementSameReference()
{
    V12Rig r;
    check(r.setKey("SYNTH-KEY-1"), "v12 key: the first key is stored through the real service");
    const auto before = r.catalog.findProvider(r.provider);
    check(r.runCheck() == 1 && r.state() == "report" && r.http.sends() == 1, "v12 key: a fresh report, one fake send");
    check(r.http.lastAuthorization() == "Bearer SYNTH-KEY-1", "v12 key: the request carried the stored synthetic key");

    check(r.setKey("SYNTH-KEY-2"), "v12 key: the key is REPLACED with the same credential reference");
    const auto after = r.catalog.findProvider(r.provider);
    check(before.success() && after.success() && before.value()->updatedAt == after.value()->updatedAt &&
              before.value()->credentialReference == after.value()->credentialReference,
        "v12 key: the persisted timestamp and the reference are identical before and after");
    const QVariantMap stale = r.ctrl->viewFor(r.providerQ);
    check(stale.value(QStringLiteral("state")).toString() == QStringLiteral("stale") && stale.value(QStringLiteral("models")).toList().isEmpty(),
        "v12 key: only the gate epoch tells: the old report is hidden as Stale");
    check(r.http.sends() == 1, "v12 key: nothing was sent");
    check(r.audit("v12 key") == 0, "v12 key: no fixture fault");
}

void v12BarrierInsideStore()
{
    V12Rig r;
    check(r.setKey("SYNTH-KEY-1") && r.runCheck() == 1 && r.state() == "report", "v12 store barrier: a first report");
    r.store.armStore = true;
    std::thread helper([&] { static_cast<void>(r.credentials.setCredential(r.provider, "SYNTH-KEY-3")); });
    check(released(r.store.storeEntered.wait()), "v12 store barrier: the value is written and the mutation is still open");
    // Window: the secret is new, the scope is open.
    check(r.ctrl->checkConnection(r.providerQ) == 0, "v12 store barrier: a new capture is REFUSED while the mutation is open");
    check(r.rec->indexOf("X:" + r.provider + ":provider.config_busy") >= 0, "v12 store barrier: the refusal is config_busy (not config_changed)");
    const QVariantMap during = r.ctrl->viewFor(r.providerQ);
    check(during.value(QStringLiteral("state")).toString() == QStringLiteral("busy") && during.value(QStringLiteral("refusal")).toMap().value(QStringLiteral("retryable")).toBool() == false,
        "v12 store barrier: the view is Busy and the refusal is not retryable");
    check(r.http.sends() == 1, "v12 store barrier: nothing was sent in the window");
    r.store.storeRelease.set();
    helper.join();
    r.ctrl->onConfigurationSignal();   // what the bridge's connect does
    check(r.state() == "stale", "v12 store barrier: after the mutation the old report is Stale");
    check(r.runCheck() == 2 && r.state() == "report", "v12 store barrier: after the scope closed a new capture is admitted and reports");
    check(r.http.sends() == 2 && r.http.lastAuthorization() == "Bearer SYNTH-KEY-3", "v12 store barrier: exactly one new send, with the new synthetic key");
    check(r.audit("v12 store barrier") == 0, "v12 store barrier: no fixture fault");
}

void v12OldAdmissionDoesNotSend()
{
    V12Rig r;
    check(r.setKey("SYNTH-KEY-1"), "v12 admission: key stored");
    r.store.armLoad = true;
    const quint64 id = r.ctrl->checkConnection(r.providerQ);
    check(id == 1, "v12 admission: request accepted (snapshot taken before any mutation)");
    check(released(r.store.loadEntered.wait()), "v12 admission: the worker is INSIDE the key load, holding the old secret");
    std::thread helper([&] { static_cast<void>(r.credentials.setCredential(r.provider, "SYNTH-KEY-2")); });
    helper.join();   // the mutation completes while the admission is half done
    r.store.loadRelease.set();
    check(processUntil([&] { return !r.ctrl->busy(); }), "v12 admission: the request ends");
    check(r.rec->indexOf("F:1:" + r.provider + ":stale") >= 0, "v12 admission: terminal is Stale (the adapter saw the gate move)");
    check(r.http.sends() == 0, "v12 admission: the old admission did NOT send");
    check(r.state() == "stale", "v12 admission: the view is Stale, not a report");
    check(r.audit("v12 admission") == 0, "v12 admission: no fixture fault");
}

void v12MetadataFailureRollback()
{
    V12Rig r;
    check(r.setKey("SYNTH-KEY-1") && r.runCheck() == 1 && r.state() == "report", "v12 rollback: a first report");
    r.repo.armUpdate = true;
    r.repo.failNextUpdate = true;
    bool failed = false;
    std::string failedCode;
    std::thread helper([&] {
        const auto result = r.credentials.setCredential(r.provider, "SYNTH-KEY-5");
        failed = !result.success();
        if (!result.success()) failedCode = result.error()->code;
    });
    check(released(r.repo.updateEntered.wait()), "v12 rollback: the secret is written, the metadata update is held");
    check(r.ctrl->checkConnection(r.providerQ) == 0 && r.rec->indexOf("X:" + r.provider + ":provider.config_busy") >= 0,
        "v12 rollback: capture is refused as busy until the LAST effect");
    check(r.http.sends() == 1, "v12 rollback: nothing was sent in the window");
    r.repo.updateRelease.set();
    helper.join();
    check(failed && failedCode == "persistence.write_failed", "v12 rollback: the metadata update failed and the service rolled the secret back");
    r.ctrl->onConfigurationSignal();
    check(r.state() == "stale", "v12 rollback: the old outcome is not published as current after the failed mutation");
    check(r.runCheck() == 2, "v12 rollback: after the scope exit (new epoch, idle) a capture is admitted");
    const QVariantMap view = r.ctrl->viewFor(r.providerQ);
    check(view.value(QStringLiteral("state")).toString() == QStringLiteral("error") && view.value(QStringLiteral("errorCode")).toString() == QStringLiteral("credential.missing"),
        "v12 rollback: the rolled-back secret is gone, so the outcome is credential.missing");
    check(r.http.sends() == 1, "v12 rollback: no send happened for it");
    check(!r.rec->logContains("SENTINEL-REPO-TEXT") && !flatten(view).contains(QStringLiteral("SENTINEL-REPO-TEXT")), "v12 rollback: the repository text is nowhere");
    check(r.audit("v12 rollback") == 0, "v12 rollback: no fixture fault");
}

void v12RepositoryException()
{
    V12Rig r;
    check(r.setKey("SYNTH-KEY-1") && r.runCheck() == 1 && r.state() == "report", "v12 exception: a first report");
    r.repo.throwNextUpdate = true;
    bool caught = false;
    std::thread helper([&] {
        try {
            static_cast<void>(r.credentials.setCredential(r.provider, "SYNTH-KEY-7"));
        } catch (const std::exception&) {
            caught = true;
        }
    });
    helper.join();
    check(caught, "v12 exception: the repository exception left the service");
    const quint64 id = r.ctrl->checkConnection(r.providerQ);
    check(id == 2, "v12 exception: the gate is idle again (the scope was unwound), so a capture is admitted, not refused as busy");
    check(processUntil([&] { return !r.ctrl->busy(); }) && r.state() == "report", "v12 exception: and it reports");
    check(!r.rec->logContains("SENTINEL-REPO-EXC") && !flatten(r.ctrl->viewFor(r.providerQ)).contains(QStringLiteral("SENTINEL-REPO-EXC")), "v12 exception: the exception text is nowhere");
    check(r.audit("v12 exception") == 0, "v12 exception: no fixture fault");
}

void v12ExternalWriteIsAnUndetectedLimit()
{
    V12Rig r;
    check(r.setKey("SYNTH-KEY-1") && r.runCheck() == 1 && r.state() == "report", "v12 external: a first report");
    r.store.setSilently(r.reference(), "SYNTH-EXTERNAL");   // bypasses every service: the gate does not move
    check(r.state() == "report", "v12 external: documented limit - an outside write alone does NOT make the report stale");
    check(r.runCheck() == 2 && r.state() == "report", "v12 external: the next admission reads the new secret as it is");
    check(r.http.lastAuthorization() == "Bearer SYNTH-EXTERNAL", "v12 external: and sends it");
    check(r.audit("v12 external") == 0, "v12 external: no fixture fault");
}

}  // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    int code = 0;
    try {
        apiAndMaps();
        exactRequestIdText();
        selectionAndHandoff();
        queuedPostAndTimer();
        orderAndReentrancy();
        v12KeyReplacementSameReference();
        v12BarrierInsideStore();
        v12OldAdmissionDoesNotSend();
        v12MetadataFailureRollback();
        v12RepositoryException();
        v12ExternalWriteIsAnUndetectedLimit();
        runBridgeTests();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        code = 3;
    }
    // Every fixture fault recorded by an audit (every Fixture / V12Rig teardown included) is a failure.
    const std::vector<std::string> faults = fixtureFaults().take();
    for (const std::string& fault : faults) check(false, "fixture fault: " + fault);
    std::cout << "fixture-faults=" << faults.size() << '\n';
    std::cout << "checks=" << checks << " failures=" << failures << '\n';
    if (code != 0) return code;
    return failures == 0 ? 0 : 1;
}
