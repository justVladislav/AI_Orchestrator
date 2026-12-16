// L1-5d: the product chain Qt -> coordinator -> RealModelDiscovery -> HttpClient against this test's OWN slow loopback server, to MEASURE
// (once per scenario, in milliseconds, no averaging, no percentile) the latency of a logical cancel, of the physical worker's drain and of
// the synchronous destruction of a controller / a bridge while a real HTTP response is held open. It closes V12(i) only in the measured area.
//
// Scenarios: S1 full reply through a default BackendBridge (a control of the composition); S2 held-open reply WITHOUT cancel (the natural
// transport timeout, a control for reading S3-S5); S3 held-open + cancel(); S4 held-open + destruction of a heap controller over a runtime of
// its own; S5 held-open + destruction of the whole bridge.
//
// Not measured here and not claimed: OS credential load, concurrent SQLite writers / RunManager, TLS, a loaded UI, Release, other OSes, QML.
// The stand listens on the literal 127.0.0.1 with an OS-chosen port only; no Ollama/11434, no DNS, no external address, no key, no Mock Run.
//
// Exit codes: 0 all passed, 1 a check failed / a fixture fault, 3 an exception escaped.

#include "ProviderConnectionRuntimeLoopbackServer.hpp"
#include "ProviderConnectionTestSupport.hpp"

#include <ai/backend/BackendRuntime.hpp>
#include <ai/ui/BackendBridge.hpp>

#include <QAbstractItemModel>
#include <QPointer>

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32

using namespace pct;
namespace slow = ai::testing::slow;
namespace fs = std::filesystem;

namespace {

constexpr std::chrono::milliseconds kHttpGuard {20000};   // a guard of the stand against a hang, NOT a service level of the product
const std::string kBody = R"json({"object":"list","data":[{"id":"alpha"},{"id":"beta"}]})json";

// A unique profile directory outside every owner profile; removed ONLY after every owner of the scenario is gone.
struct Profile {
    fs::path root;
    explicit Profile(const std::string& tag)
    {
        root = fs::temp_directory_path() / ("aio-l15d-" + tag + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root);
    }
    ~Profile()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    Profile(const Profile&) = delete;
    Profile& operator=(const Profile&) = delete;
    [[nodiscard]] fs::path dbPath() const { return root / "state" / "orchestrator.sqlite3"; }
    [[nodiscard]] QString dbQ() const { return QString::fromStdWString(dbPath().wstring()); }
};

struct Measure {
    std::string scenario;
    std::vector<std::pair<std::string, long long>> values;
    void add(const std::string& key, long long value) { values.emplace_back(key, value); }
    [[nodiscard]] long long get(const std::string& key) const
    {
        for (const auto& [k, v] : values) {
            if (k == key) return v;
        }
        return -1;
    }
    void print() const
    {
        std::cout << "MEASURE " << scenario;
        for (const auto& [k, v] : values) std::cout << ' ' << k << '=' << v;
        std::cout << " (steady-clock ms on the stand's time base; durations are differences)\n";
    }
};

/// Records the terminal signal and the first time busy was seen false after it was armed (all on the owner thread).
struct Probe {
    QObject holder;
    long long terminalAtMs = -1;
    QString terminalToken;
    int finishedCount = 0;
    long long busyFalseAtMs = -1;
    bool armed = false;
    explicit Probe(PCC* controller)
    {
        QObject::connect(controller, &PCC::checkFinished, &holder, [this](quint64, const QString&, const QString& terminal) {
            if (terminalAtMs < 0) {
                terminalAtMs = slow::steadyMs();
                terminalToken = terminal;
            }
            ++finishedCount;
        });
        QObject::connect(controller, &PCC::stateChanged, &holder, [this, controller]() {
            if (armed && busyFalseAtMs < 0 && !controller->busy()) busyFalseAtMs = slow::steadyMs();
        });
    }
};

/// Owns the stand of ONE scenario and its GUARANTEED audit. It is created immediately after the options, BEFORE any early return, so a
/// return or an exception at any later point still ends with stop + join of the worker and the recording of the final fault counters.
/// finish() is idempotent: the first call stops (joins) the worker, reads the final faults and reports them ONCE to the sink; every later
/// call (and the destructor) returns the same result and reports nothing more. Declared before the product objects of a scenario, it is
/// destroyed AFTER them: the product is drained/destroyed first, then the stand stops.
class ServerRig {
public:
    ServerRig(const slow::ServerOptions& options, std::string name, FaultLog& sink = fixtureFaults())
        : server_(options), name_(std::move(name)), sink_(&sink)
    {
    }
    ~ServerRig() { static_cast<void>(finish()); }
    ServerRig(const ServerRig&) = delete;
    ServerRig& operator=(const ServerRig&) = delete;

    [[nodiscard]] slow::SlowLoopbackServer& server() { return server_; }

    slow::ServerFaults finish()
    {
        if (finished_) return faults_;
        finished_ = true;
        server_.stop();   // only now: the measured step is over (or the scenario ended early)
        faults_ = server_.faults();
        if (faults_.total() != 0) {
            sink_->record(name_ + ": stand faults total=" + std::to_string(faults_.total()) + " first=" + server_.faultLabel());
        }
        return faults_;
    }

private:
    slow::SlowLoopbackServer server_;
    std::string name_;
    FaultLog* sink_;
    bool finished_ = false;
    slow::ServerFaults faults_;
};

void auditServer(ServerRig& rig, const std::string& name)
{
    const slow::ServerFaults faults = rig.finish();
    check(faults.total() == 0, name + ": the stand recorded no fault (total=" + std::to_string(faults.total()) + ")");
}

/// A duration between two marks. A missing mark (-1) is never turned into a valid timestamp: it is an explicit failure and the span is -1.
void addSpan(Measure& m, const std::string& key, long long from, long long to)
{
    const bool valid = from >= 0 && to >= 0;
    check(valid, m.scenario + ": " + key + ": a mark is missing (from=" + std::to_string(from) + ", to=" + std::to_string(to) + ")");
    m.add(key, valid ? to - from : -1);
}

bool waitPrefix(slow::SlowLoopbackServer& server, long long& observedAtMs)
{
    const bool ok = processUntil([&] { return server.responsePrefixSentAtMs() >= 0; }, kHttpGuard);
    observedAtMs = slow::steadyMs();
    return ok;
}

bool waitPeerClosed(slow::SlowLoopbackServer& server)
{
    return processUntil([&] { return server.peerClosedAtMs() >= 0; }, 5000ms);
}

void checkSingleGet(slow::SlowLoopbackServer& server, const std::string& name)
{
    check(server.accepts() == 1 && server.requests() == 1, name + ": exactly one connection and one request (accepts=" + std::to_string(server.accepts()) +
                                                                  ", requests=" + std::to_string(server.requests()) + ")");
    check(server.requestLines() == std::vector<std::string> {"GET /v1/models HTTP/1.1"}, name + ": the request line is GET /v1/models HTTP/1.1");
    check(!server.sawAuthorization() && server.requestBodyBytes() == 0, name + ": no Authorization and no request body");
}

QString createProviderViaBridge(BackendBridge& bridge, const slow::SlowLoopbackServer& server)
{
    return bridge.providerCatalogController().createProvider(QStringLiteral("slow"), QStringLiteral("local"), QString::fromStdString(server.base()));
}

// ---- S1 ------------------------------------------------------------------------------------------------------------------

void s1FullReply()
{
    Profile profile("s1");
    slow::ServerOptions options;
    options.mode = slow::ServerMode::FullReply;
    options.body = kBody;
    ServerRig rig(options, "S1");
    slow::SlowLoopbackServer& server = rig.server();
    check(server.ready(), "S1: the stand started");
    if (!server.ready()) return;
    Measure m {"S1"};

    auto bridge = std::make_unique<BackendBridge>(profile.dbQ(), nullptr);   // the ordinary bridge: the runtime's own adapter, no override
    PCC& ctrl = bridge->providerConnectionController();
    Recorder rec(&ctrl);
    Probe probe(&ctrl);
    const QString id = createProviderViaBridge(*bridge, server);
    check(!id.isEmpty(), "S1: a local provider on the stand's base URL");

    const long long t0 = slow::steadyMs();
    const quint64 requestId = ctrl.checkConnection(id);
    const long long t1 = slow::steadyMs();
    check(requestId == 1, "S1: the request is accepted with a non-zero id");
    check(processUntil([&] { return !ctrl.busy(); }, kHttpGuard), "S1: the check ends");
    const long long tEnd = slow::steadyMs();
    m.add("request_call_start", t0);
    m.add("request_call_return", t1);
    m.add("terminal_signal", probe.terminalAtMs);
    m.add("busy_false_observed", tEnd);
    m.add("total_ms", tEnd - t0);

    checkSingleGet(server, "S1");
    check(rec.countWithPrefix("F:") == 1 && rec.indexOf("F:1:" + str(id) + ":report") >= 0, "S1: exactly one terminal, a report");
    QVariantMap view = ctrl.viewFor(id);
    const qlonglong elapsed = view.value(QStringLiteral("elapsedMs")).toLongLong();
    check(elapsed >= 0 && elapsed < 20000, "S1: the reported elapsedMs is plausible (" + std::to_string(elapsed) + " ms)");
    view.remove(QStringLiteral("elapsedMs"));
    QVariantMap expected = defaultMap(QStringLiteral("report"), QStringLiteral("1"));
    expected.insert(QStringLiteral("reachability"), QStringLiteral("reachable"));
    expected.insert(QStringLiteral("verdict"), QStringLiteral("model-list-ok"));
    expected.insert(QStringLiteral("transportCause"), QStringLiteral("none"));
    expected.insert(QStringLiteral("hasTransportCause"), true);
    expected.insert(QStringLiteral("httpStatus"), int(200));
    expected.insert(QStringLiteral("safeMessage"), QStringLiteral("The server returned a list of models."));
    expected.insert(QStringLiteral("listPublished"), true);
    expected.insert(QStringLiteral("completenessKind"), QStringLiteral("complete"));
    expected.insert(QStringLiteral("completenessReason"), QStringLiteral("none"));
    expected.insert(QStringLiteral("modelCount"), qulonglong(2));
    QVariantList models;
    models.push_back(modelRow(QStringLiteral("alpha"), QString(), false));
    models.push_back(modelRow(QStringLiteral("beta"), QString(), false));
    expected.insert(QStringLiteral("models"), models);
    expected.insert(QStringLiteral("checkedUrl"), QString::fromStdString(server.url()));
    expected.insert(QStringLiteral("hasCheckedUrl"), true);
    expected.insert(QStringLiteral("requestsSubmitted"), int(1));
    expected.remove(QStringLiteral("elapsedMs"));
    check(view == expected, "S1: the safe view equals the literal expectation (two models, decimal requestId, no raw ids)");
    check(!view.contains(QStringLiteral("rawModelIds")), "S1: no rawModelIds key");
    check(!ctrl.busy() && bridge->providerCatalogController().models()->rowCount() == 0, "S1: busy=false and the model catalog was not populated");
    check(rec.allOnOwnerThread, "S1: every signal on the owner thread");
    bridge.reset();               // the product is gone first ...
    auditServer(rig, "S1");       // ... then the stand stops and is audited
    m.print();
}

// ---- S2 ------------------------------------------------------------------------------------------------------------------

slow::ServerOptions holdOptions()
{
    slow::ServerOptions options;
    options.mode = slow::ServerMode::PrefixThenHold;
    options.body = kBody;
    options.prefixBodyBytes = 20;   // the JSON is incomplete and the headers declare the full length
    options.holdDeadlineMs = 30000;
    return options;
}

void s2NoCancel()
{
    Profile profile("s2");
    ServerRig rig(holdOptions(), "S2");
    slow::SlowLoopbackServer& server = rig.server();
    check(server.ready(), "S2: the stand started");
    if (!server.ready()) return;
    Measure m {"S2"};

    auto bridge = std::make_unique<BackendBridge>(profile.dbQ(), nullptr);
    PCC& ctrl = bridge->providerConnectionController();
    Recorder rec(&ctrl);
    Probe probe(&ctrl);
    const QString id = createProviderViaBridge(*bridge, server);
    check(!id.isEmpty(), "S2: a local provider");

    const long long t0 = slow::steadyMs();
    const quint64 requestId = ctrl.checkConnection(id);
    const long long t1 = slow::steadyMs();
    check(requestId == 1, "S2: accepted");
    long long observed = -1;
    check(waitPrefix(server, observed), "S2: the response prefix barrier was published (headers + prefix really sent)");
    // NOTHING is cancelled, destroyed or stopped now: the natural outcome is awaited.
    check(processUntil([&] { return !ctrl.busy(); }, 25000ms), "S2: the check ended by itself");
    const long long tEnd = slow::steadyMs();
    const bool peer = waitPeerClosed(server);

    m.add("request_call_start", t0);
    m.add("request_call_return", t1);
    m.add("request_received_by_stand", server.requestReceivedAtMs());
    m.add("prefix_sent", server.responsePrefixSentAtMs());
    m.add("prefix_observed_by_owner", observed);
    m.add("terminal_signal", probe.terminalAtMs);
    m.add("busy_false_observed", tEnd);
    m.add("peer_closed", server.peerClosedAtMs());
    addSpan(m, "terminal_after_request_ms", t0, probe.terminalAtMs);
    addSpan(m, "terminal_after_prefix_ms", server.responsePrefixSentAtMs(), probe.terminalAtMs);

    checkSingleGet(server, "S2");
    check(rec.countWithPrefix("F:") == 1 && rec.indexOf("F:1:" + str(id) + ":report") >= 0 && probe.terminalToken == QStringLiteral("report"), "S2: exactly one terminal, a report");
    const QVariantMap view = ctrl.viewFor(id);
    check(view.value(QStringLiteral("state")).toString() == QStringLiteral("report") && view.value(QStringLiteral("refusal")).toMap().value(QStringLiteral("present")).toBool() == false,
        "S2: a report, not an admission or storage error");
    check(view.value(QStringLiteral("reachability")).toString() == QStringLiteral("timed-out") && view.value(QStringLiteral("verdict")).toString() == QStringLiteral("not-checked"),
        "S2: the report says timed-out (reachability=" + str(view.value(QStringLiteral("reachability")).toString()) + ", verdict=" + str(view.value(QStringLiteral("verdict")).toString()) + ")");
    check(peer, "S2: the client closed the connection after its own timeout");
    check(!server.stoppedWhileHolding() && server.faults().holdDeadline == 0, "S2: the stand's 30 s hold did not expire and it was not stopped before the client gave up");
    check(rec.allOnOwnerThread, "S2: every signal on the owner thread");
    bridge.reset();
    auditServer(rig, "S2");
    m.print();
}

// ---- S3 ------------------------------------------------------------------------------------------------------------------

void s3Cancel()
{
    Profile profile("s3");
    ServerRig rig(holdOptions(), "S3");
    slow::SlowLoopbackServer& server = rig.server();
    check(server.ready(), "S3: the stand started");
    if (!server.ready()) return;
    Measure m {"S3"};

    auto bridge = std::make_unique<BackendBridge>(profile.dbQ(), nullptr);
    PCC& ctrl = bridge->providerConnectionController();
    Recorder rec(&ctrl);
    Probe probe(&ctrl);
    const QString id = createProviderViaBridge(*bridge, server);
    check(!id.isEmpty(), "S3: a local provider");

    const long long t0 = slow::steadyMs();
    check(ctrl.checkConnection(id) == 1, "S3: accepted");
    long long observed = -1;
    check(waitPrefix(server, observed), "S3: the response prefix barrier was published");

    probe.armed = true;
    const long long c0 = slow::steadyMs();
    const bool cancelled = ctrl.cancel();
    const long long c1 = slow::steadyMs();
    check(cancelled, "S3: cancel() was accepted");
    const bool drained = processUntil([&] { return !ctrl.busy(); }, kHttpGuard);
    const long long drainedAt = slow::steadyMs();
    check(drained, "S3: the physical worker drained (busy=false) before the guard");
    const bool peer = waitPeerClosed(server);
    processFor(300ms);   // anything late (a second GET, a report of the old id) would show here

    m.add("request_call_start", t0);
    m.add("prefix_sent", server.responsePrefixSentAtMs());
    m.add("prefix_observed_by_owner", observed);
    m.add("cancel_call_start", c0);
    m.add("cancel_call_return", c1);
    m.add("terminal_signal", probe.terminalAtMs);
    m.add("busy_false_signal", probe.busyFalseAtMs);
    m.add("busy_false_observed", drainedAt);
    m.add("peer_closed", server.peerClosedAtMs());
    m.add("cancel_command_ms", c1 - c0);
    addSpan(m, "terminal_after_cancel_start_ms", c0, probe.terminalAtMs);
    addSpan(m, "drain_after_cancel_start_ms", c0, drainedAt);
    addSpan(m, "peer_close_after_cancel_start_ms", c0, server.peerClosedAtMs());

    checkSingleGet(server, "S3");
    check(probe.terminalAtMs >= c0 && probe.terminalAtMs <= c1 && probe.terminalToken == QStringLiteral("cancelled"),
        "S3: the logical Cancelled terminal came INSIDE the cancel() call (terminal=" + std::to_string(probe.terminalAtMs - c0) + " ms after its start)");
    check(rec.countWithPrefix("F:") == 1 && rec.indexOf("F:1:" + str(id) + ":cancelled") >= 0, "S3: exactly one terminal for the id, Cancelled; the drain published no report/error");
    check(ctrl.viewFor(id).value(QStringLiteral("state")).toString() == QStringLiteral("cancelled"), "S3: the view reads cancelled after the drain");
    check(peer, "S3: the stand saw the client close the connection");
    check(!server.stoppedWhileHolding() && server.faults().holdDeadline == 0, "S3: the stand held the connection until the client closed it (no hold expiry, no early stop)");
    check(rec.allOnOwnerThread, "S3: every signal on the owner thread");
    bridge.reset();
    auditServer(rig, "S3");
    m.print();
}

// ---- S4 ------------------------------------------------------------------------------------------------------------------

void s4ControllerDestroyed()
{
    Profile profile("s4");
    ServerRig rig(holdOptions(), "S4");
    slow::SlowLoopbackServer& server = rig.server();
    check(server.ready(), "S4: the stand started");
    if (!server.ready()) return;
    Measure m {"S4"};

    ai::backend::BackendRuntimeConfig config;
    config.databasePath = profile.dbPath();
    auto runtime = std::make_unique<ai::backend::BackendRuntime>(std::move(config));
    check(runtime->storageAvailable(), "S4: the runtime opened its disposable database");
    const auto created = runtime->providerCatalogService().createProvider(
        ai::application::CreateProviderRequest {"slow", "local", server.base(), true, std::nullopt});
    check(created.success(), "S4: a local provider through the runtime's own catalog");
    if (!created.success()) return;
    const QString id = QString::fromStdString(created.value());

    auto ctrl = std::make_unique<PCC>(runtime->modelDiscovery(), runtime->providerCatalogService(), nullptr);
    Recorder rec(ctrl.get());
    QPointer<PCC> guard(ctrl.get());
    const long long t0 = slow::steadyMs();
    check(ctrl->checkConnection(id) == 1, "S4: accepted");
    long long observed = -1;
    check(waitPrefix(server, observed), "S4: the response prefix barrier was published");
    const std::size_t logBefore = rec.log.size();

    const long long d0 = slow::steadyMs();   // measured: no event pump, no reentrant pump
    ctrl.reset();
    const long long d1 = slow::steadyMs();

    check(guard.isNull(), "S4: the QPointer to the controller is empty after the reset");
    check(runtime->storageAvailable() && runtime->providerCatalogService().listProviders().success(), "S4: the runtime, its port and catalog outlived the controller and its worker");
    const bool peer = waitPeerClosed(server);   // after the reset returned; this may process events
    processFor(500ms);                           // the tail of the Qt queue is handled only AFTER the destructor returned
    check(rec.log.size() == logBefore, "S4: no connection-semantic signal after the destruction (log size " + std::to_string(rec.log.size()) + " vs " + std::to_string(logBefore) + ")");

    m.add("request_call_start", t0);
    m.add("prefix_sent", server.responsePrefixSentAtMs());
    m.add("prefix_observed_by_owner", observed);
    m.add("destructor_start", d0);
    m.add("destructor_return", d1);
    m.add("peer_closed", server.peerClosedAtMs());
    addSpan(m, "destructor_ms", d0, d1);
    addSpan(m, "peer_close_after_destructor_start_ms", d0, server.peerClosedAtMs());

    checkSingleGet(server, "S4");
    check(peer, "S4: the stand saw the client close the connection");
    check(!server.stoppedWhileHolding() && server.faults().holdDeadline == 0, "S4: the stand held the connection while the controller was destroyed (no early stop)");
    check(rec.allOnOwnerThread, "S4: every signal on the owner thread");
    runtime.reset();   // the runtime goes first, then the stand stops; the profile goes last (declared first)
    auditServer(rig, "S4");
    m.print();
}

// ---- S5 ------------------------------------------------------------------------------------------------------------------

void s5BridgeDestroyed()
{
    Profile profile("s5");
    ServerRig rig(holdOptions(), "S5");
    slow::SlowLoopbackServer& server = rig.server();
    check(server.ready(), "S5: the stand started");
    if (!server.ready()) return;
    Measure m {"S5"};

    auto bridge = std::make_unique<BackendBridge>(profile.dbQ(), nullptr);   // no discovery override, no prior cancel, no manual controller removal
    QPointer<BackendBridge> bridgeGuard(bridge.get());
    QPointer<PCC> ctrlGuard(&bridge->providerConnectionController());
    Recorder rec(&bridge->providerConnectionController());
    const QString id = createProviderViaBridge(*bridge, server);
    check(!id.isEmpty(), "S5: a local provider");

    const long long t0 = slow::steadyMs();
    check(bridge->providerConnectionController().checkConnection(id) == 1, "S5: accepted");
    long long observed = -1;
    check(waitPrefix(server, observed), "S5: the response prefix barrier was published");
    const std::size_t logBefore = rec.log.size();

    const long long d0 = slow::steadyMs();   // the whole bridge (controllers, runtime, storage), synchronously, no event pump
    bridge.reset();
    const long long d1 = slow::steadyMs();

    check(bridgeGuard.isNull() && ctrlGuard.isNull(), "S5: the QPointers to the bridge and to the controller are empty after the reset");
    const bool peer = waitPeerClosed(server);
    processFor(500ms);
    check(rec.log.size() == logBefore, "S5: no connection-semantic signal after the destruction (log size " + std::to_string(rec.log.size()) + " vs " + std::to_string(logBefore) + ")");

    m.add("request_call_start", t0);
    m.add("prefix_sent", server.responsePrefixSentAtMs());
    m.add("prefix_observed_by_owner", observed);
    m.add("bridge_destructor_start", d0);
    m.add("bridge_destructor_return", d1);
    m.add("peer_closed", server.peerClosedAtMs());
    addSpan(m, "bridge_destructor_ms", d0, d1);
    addSpan(m, "peer_close_after_destructor_start_ms", d0, server.peerClosedAtMs());

    checkSingleGet(server, "S5");
    check(peer, "S5: the stand saw the client close the connection");
    check(!server.stoppedWhileHolding() && server.faults().holdDeadline == 0, "S5: the stand was alive and holding while the bridge was destroyed (no early stop)");
    check(rec.allOnOwnerThread, "S5: every signal on the owner thread");
    auditServer(rig, "S5");
    m.print();
}

// ---- controls of the stand's own fault logic ----------------------------------------------------------------------------------

bool startsWith(const std::string& text, const std::string& prefix)
{
    return text.compare(0, prefix.size(), prefix) == 0;
}

void faultControls()
{
    const std::size_t globalBefore = fixtureFaults().count();

    // Control A: the send deadline is ALREADY expired before the first send step, while the socket is ready to be written to. Nothing may be
    // sent, no barrier may be published and exactly one send-deadline fault must be audited. The scope is left through an EXCEPTION without an
    // explicit finish(): the destructor of the rig must perform the audit. (The previous code checked the deadline only when the socket would
    // block, so it would have sent the whole answer here.)
    FaultLog sinkA;
    try {
        slow::ServerOptions options = holdOptions();
        options.sendDeadlineMs = 0;
        ServerRig rig(options, "control A", sinkA);
        check(rig.server().ready(), "control A: the stand started");
        if (rig.server().ready()) {
            const slow::ProbeResult probe = slow::runProbeClient(rig.server().port(), 5000);
            check(probe.connected && probe.requestSent, "control A: the probe connected and sent its GET");
            check(probe.closeObserved && !probe.timedOut && probe.bytesReceived == 0,
                "control A: the stand closed the connection itself and sent nothing (bytes=" + std::to_string(probe.bytesReceived) + ")");
            check(rig.server().requests() == 1 && rig.server().responsePrefixSentAtMs() < 0 && rig.server().fullReplySentAtMs() < 0,
                "control A: the request arrived and NO response barrier was published");
        }
        throw std::runtime_error("control A: leaving the scope through an exception");
    } catch (const std::runtime_error&) {
        // expected: the destructor of the rig has run during the unwinding
    }
    check(sinkA.count() == 1 && startsWith(sinkA.snapshot()[0], "control A: stand faults total=1 first=send deadline"),
        "control A: the audit ran at scope exit and reported exactly one send-deadline fault (got " + std::to_string(sinkA.count()) + " record(s))");

    // Control B: a worker exception while the accepted connection is active (after the prefix barrier). The worker itself must close the
    // accepted socket (the client sees the close while the stand is NOT stopped), and the audit after join must show exactly one worker
    // exception. finish() is called explicitly, then again, and the scope exit follows: nothing may be reported twice.
    FaultLog sinkB;
    {
        slow::ServerOptions options = holdOptions();
        options.throwAfterPrefix = true;
        ServerRig rig(options, "control B", sinkB);
        check(rig.server().ready(), "control B: the stand started");
        if (rig.server().ready()) {
            const slow::ProbeResult probe = slow::runProbeClient(rig.server().port(), 5000);
            check(probe.connected && probe.requestSent && probe.bytesReceived > 0, "control B: the prefix reached the probe before the exception (bytes=" + std::to_string(probe.bytesReceived) + ")");
            check(probe.closeObserved && !probe.timedOut, "control B: the WORKER closed the accepted socket (the stand was still running)");
            check(rig.server().responsePrefixSentAtMs() >= 0 && !rig.server().stoppedWhileHolding(), "control B: the prefix barrier was published and the stand was not stopped");
            const slow::ServerFaults first = rig.finish();
            check(first.workerException == 1 && first.total() == 1, "control B: after join exactly one worker exception (total=" + std::to_string(first.total()) + ")");
            const slow::ServerFaults second = rig.finish();
            check(second.workerException == 1 && second.total() == 1 && sinkB.count() == 1, "control B: a repeated finish() returns the same result and reports nothing more");
        }
    }
    check(sinkB.count() == 1 && startsWith(sinkB.snapshot()[0], "control B: stand faults total=1 first=worker exception"),
        "control B: the scope exit did not duplicate the fault (got " + std::to_string(sinkB.count()) + " record(s))");

    check(fixtureFaults().count() == globalBefore, "controls: the expected faults stayed in their local sinks; the process-wide aggregate was not touched");
}

}  // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    static_cast<void>(slow::steadyMs());   // fixes the common time base
    int code = 0;
    try {
        s1FullReply();
        s2NoCancel();
        s3Cancel();
        s4ControllerDestroyed();
        s5BridgeDestroyed();
        faultControls();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        code = 3;
    }
    const std::vector<std::string> faults = fixtureFaults().take();
    for (const std::string& fault : faults) check(false, "fixture fault: " + fault);
    std::cout << "fixture-faults=" << faults.size() << '\n';
    std::cout << "checks=" << checks << " failures=" << failures << '\n';
    if (code != 0) return code;
    return failures == 0 ? 0 : 1;
}

#else

int main()
{
    return 0;   // never built: the CMake target is registered on Windows only
}

#endif
