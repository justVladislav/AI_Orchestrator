// L1-7b (design sections 95 rev2 and 98): tests of the audit / evidence component (V16RunAudit.*).
//
// Headless: QCoreApplication and the event loop only. The audit observes the REAL ProviderConnectionController (the product class) over the
// accepted core fakes (controllable discovery port, real catalog service over in-memory repositories) used UNCHANGED. No BackendBridge,
// BackendRuntime, SQLite, QGuiApplication, QML, network, credential store or product EXE; files only inside this test's own temporary directory.
// Expected values are literals or come from an INDEPENDENT oracle (the id returned by checkConnection, a second observer of the controller's
// signals), never from the audit itself. Own counters (exported at the end); a failure prints its label and never aborts.

#include "V16QtMessageClassifier.hpp"
#include "V16RunAudit.hpp"

#include "ConnectionCheckTestSupport.hpp"

#include <ai/ui/ProviderConnectionController.hpp>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QTemporaryDir>
#include <QThread>
#include <QTimeZone>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <cstdio>
#endif

namespace {

using namespace ai::testing::cc;
using PCC = ::ProviderConnectionController;
namespace app = ai::application;

int g_checks = 0;
int g_failures = 0;
int g_faults = 0;

void check(bool condition, const std::string& what)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

std::string str(const QString& text)
{
    return text.toStdString();
}

template <typename Done>
bool processUntil(Done done, std::chrono::milliseconds limit = kBound)
{
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() >= limit.count()) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    return true;
}

void processFor(std::chrono::milliseconds span)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < span.count()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
}

/// Keeps every line in memory; can be told to fail (return false) or throw from a given append call on. Counts every attempt.
class MemorySink final : public v16::EvidenceSink {
public:
    int failFrom = 0;    // 1-based: from this append call on, append returns false
    int throwAt = 0;     // 1-based: this append call throws
    int attempts = 0;
    std::vector<QByteArray> lines;

    bool append(const QByteArray& line) override
    {
        ++attempts;
        if (throwAt != 0 && attempts == throwAt) throw std::runtime_error("sink exploded");
        if (failFrom != 0 && attempts >= failFrom) return false;
        lines.push_back(line);
        return true;
    }

    [[nodiscard]] std::vector<QJsonObject> records() const
    {
        std::vector<QJsonObject> out;
        for (const QByteArray& line : lines) out.push_back(QJsonDocument::fromJson(line).object());
        return out;
    }
    [[nodiscard]] QStringList kinds() const
    {
        QStringList out;
        for (const QJsonObject& record : records()) out.push_back(record.value(QStringLiteral("kind")).toString());
        return out;
    }
    [[nodiscard]] std::vector<QJsonObject> ofKind(const QString& kind) const
    {
        std::vector<QJsonObject> out;
        for (const QJsonObject& record : records()) {
            if (record.value(QStringLiteral("kind")).toString() == kind) out.push_back(record);
        }
        return out;
    }
    [[nodiscard]] bool anyLineContains(const QByteArray& needle) const
    {
        for (const QByteArray& line : lines) {
            if (line.contains(needle)) return true;
        }
        return false;
    }
};

/// The fixed clock: every record gets this exact instant.
QDateTime fixedClock()
{
    return QDateTime(QDate(2026, 11, 15), QTime(12, 0, 0, 0), QTimeZone::UTC);
}

/// A second, independent observer of the controller's signals (the oracle the audit is compared with).
class Observer final : public QObject {
public:
    explicit Observer(PCC& controller)
    {
        connect(&controller, &PCC::checkFinished, this, [this](quint64 id, const QString& provider, const QString& terminal) {
            finishedIds.push_back(id);
            providers.push_back(provider);
            terminals.push_back(terminal);
        });
        connect(&controller, &PCC::checkRefused, this, [this](const QString&, const QString& code) { refusals.push_back(code); });
    }
    std::vector<quint64> finishedIds;
    std::vector<QString> providers;
    std::vector<QString> terminals;
    std::vector<QString> refusals;
};

struct Rig {
    Catalog catalog;
    ControllablePort port;
    FaultLog faults;
    Latch gate;                 // outlives the controller (destroyed after it): a blocked fake call can always be released
    MemorySink sink;
    std::shared_ptr<v16::FaultMailbox> mailbox;
    int lockCalls = 0;
    bool hookThrows = false;    // the lock hook throws (it must never escape from the audit)
    std::string provider;
    QString providerQ;
    std::unique_ptr<PCC> ctrl;
    std::unique_ptr<Observer> observer;
    std::unique_ptr<v16::RunAudit> audit;

    explicit Rig(int limit = 4, bool withMailbox = false, const std::function<void(PCC::TestOptions&)>& tweak = {}, std::shared_ptr<v16::FaultMailbox> existingMailbox = {})
    {
        provider = catalog.add("p");
        providerQ = QString::fromStdString(provider);
        PCC::TestOptions options;
        if (tweak) tweak(options);
        ctrl = std::make_unique<PCC>(port, catalog.service, std::move(options), nullptr);
        ctrl->selectProvider(providerQ);
        observer = std::make_unique<Observer>(*ctrl);
        if (existingMailbox) mailbox = std::move(existingMailbox);   // L1-7k: a mailbox that already holds events before the audit exists
        else if (withMailbox) mailbox = std::make_shared<v16::FaultMailbox>();
        makeAudit(limit);
    }

    void makeAudit(int limit)
    {
        v16::AuditOptions options;
        options.runId = QStringLiteral("RUN-TEST");
        options.profileRoot = QStringLiteral("X:/profile-under-test");
        options.limit = limit;
        options.clock = fixedClock;
        options.lockHook = [this] {
            ++lockCalls;
            if (hookThrows) throw std::runtime_error("lock hook exploded");
        };
        options.faults = mailbox;
        audit = std::make_unique<v16::RunAudit>(*ctrl, sink, std::move(options));
    }

    /// A port that answers with a report of ids that must never reach the evidence.
    void answerWithModels()
    {
        port.setBehavior([](int, const app::ModelDiscoveryRequest& request) { return okResult(request, {"SENTINEL-MODEL-ONE", "SENTINEL-MODEL-TWO"}); });
    }
    /// A port whose call waits on `gate` (stop-aware), then answers with a report.
    void holdOnGate()
    {
        port.setBehavior([this](int, const app::ModelDiscoveryRequest& request) {
            static_cast<void>(faults.waited(gate.waitOrStop(request.stop, kBound), "timed out waiting for the gate"));
            return okResult(request, {"alpha"});
        });
    }

    /// One accepted check, then waits (bounded) for ITS terminal as seen by the independent observer. Returns the accepted id.
    quint64 checkAndWait()
    {
        const std::size_t before = observer->finishedIds.size();
        const quint64 id = ctrl->checkConnection(providerQ);
        check(id != 0, "rig: the check was accepted");
        check(processUntil([&] { return observer->finishedIds.size() > before; }), "rig: the check reached a terminal event");
        return id;
    }

    /// Destroys everything in the safe order (audit, observer, controller with its worker) and reports the fixture faults.
    void teardown(const std::string& what)
    {
        gate.set();
        audit.reset();
        observer.reset();
        ctrl.reset();
        for (const std::string& fault : faults.take()) {
            ++g_faults;
            std::cerr << "FAULT (" << what << "): " << fault << '\n';
        }
    }
};

QString decimal(quint64 value)
{
    return QString::number(value);
}

// ---- A1 complete audit ---------------------------------------------------------------------------------------------------

void completeAudit()
{
    Rig rig;
    rig.answerWithModels();
    std::vector<quint64> ids;
    for (int i = 0; i < 3; ++i) ids.push_back(rig.checkAndWait());
    check(!rig.audit->locked() && rig.lockCalls == 0, "complete: after 3 of 4 the input is NOT locked");
    check(rig.audit->acceptedCount() == 3 && rig.audit->reportsMatched() == 3, "complete: 3 accepted, 3 matching reports");
    ids.push_back(rig.checkAndWait());

    check(ids == (std::vector<quint64> {1, 2, 3, 4}), "complete: the accepted ids are 1..4 (independent oracle: the return values)");
    check(rig.observer->finishedIds == ids, "complete: the observer saw exactly those terminal ids, in order");
    check(rig.audit->acceptedCount() == 4 && rig.audit->reportsMatched() == 4 && rig.audit->terminalCount(QStringLiteral("report")) == 4, "complete: 4 accepted, 4 matching reports, 4 report terminals");
    check(rig.audit->refusalCount() == 0 && rig.audit->stopCodes().isEmpty() && !rig.audit->writerFailed(), "complete: no refusal, no stop, no writer failure");
    check(rig.audit->locked() && rig.audit->lockReason() == QStringLiteral("limit") && rig.lockCalls == 1, "complete: locked ONCE with reason 'limit' at the fourth accepted id");
    check(rig.port.calls() == 4, "complete: the port saw exactly 4 calls");
    check(rig.audit->exitCode() == 0, "complete: before finalize the live code is already 0 (4 accepted, 4 matching reports, nothing else)");

    const int exitCode = rig.audit->finalize(QStringLiteral("closed"));
    check(exitCode == 0 && rig.audit->exitCode() == 0 && rig.audit->finalized(), "complete: finalize returns 0 and the code stays 0");
    check(rig.audit->finalize(QStringLiteral("again")) == 0, "complete: finalize is idempotent");

    const QStringList kinds = rig.sink.kinds();
    check(!kinds.isEmpty() && kinds.first() == QStringLiteral("run-start") && kinds.last() == QStringLiteral("run-end"), "complete: the first record is run-start and the last is run-end");
    check(kinds.count(QStringLiteral("run-end")) == 1 && kinds.count(QStringLiteral("run-start")) == 1, "complete: exactly one run-start and one run-end");
    check(kinds.count(QStringLiteral("intent")) == 4 && kinds.count(QStringLiteral("terminal")) == 4, "complete: 4 intent and 4 terminal records");
    check(kinds.count(QStringLiteral("stop")) == 0 && kinds.count(QStringLiteral("refusal")) == 0, "complete: no stop and no refusal record");

    // every line: valid JSON, one line, versioned, contiguous sequence, the run id and the fixed clock
    int expectedSeq = 1;
    bool linesOk = true;
    for (const QByteArray& line : rig.sink.lines) {
        const QJsonObject record = QJsonDocument::fromJson(line).object();
        linesOk = linesOk && line.endsWith('\n') && line.count('\n') == 1 && !record.isEmpty() && record.value(QStringLiteral("v")).toInt() == 1
            && record.value(QStringLiteral("seq")).toInt() == expectedSeq && record.value(QStringLiteral("runId")).toString() == QStringLiteral("RUN-TEST")
            && record.value(QStringLiteral("utc")).toString() == QStringLiteral("2026-11-15T12:00:00.000Z");
        ++expectedSeq;
    }
    check(linesOk, "complete: every line is one compact JSON object with v=1, a contiguous seq, the run id and the clock value");

    const QJsonObject start = rig.sink.ofKind(QStringLiteral("run-start")).front();
    check(start.value(QStringLiteral("profileRoot")).toString() == QStringLiteral("X:/profile-under-test") && start.value(QStringLiteral("limit")).toInt() == 4
            && start.value(QStringLiteral("hostIdentity")).toString() == QStringLiteral("AIOrchestratorV16Host"),
        "complete: run-start carries the profile root, the limit and the host identity");

    // intent precedes the terminal of the same id; ids are decimal strings; the snapshot belongs to that id
    const std::vector<QJsonObject> intents = rig.sink.ofKind(QStringLiteral("intent"));
    const std::vector<QJsonObject> terminals = rig.sink.ofKind(QStringLiteral("terminal"));
    bool pairing = intents.size() == 4 && terminals.size() == 4;
    for (std::size_t i = 0; pairing && i < 4; ++i) {
        pairing = intents[i].value(QStringLiteral("requestId")).toString() == decimal(ids[i]) && terminals[i].value(QStringLiteral("requestId")).toString() == decimal(ids[i])
            && intents[i].value(QStringLiteral("seq")).toInt() < terminals[i].value(QStringLiteral("seq")).toInt()
            && terminals[i].value(QStringLiteral("terminal")).toString() == QStringLiteral("report") && terminals[i].value(QStringLiteral("snapshotMatches")).toBool()
            && intents[i].value(QStringLiteral("providerId")).toString() == rig.providerQ;
    }
    check(pairing, "complete: per id an intent record (decimal string id) precedes its matching report terminal");
    const QJsonObject snapshot = terminals.front().value(QStringLiteral("snapshot")).toObject();
    check(snapshot.value(QStringLiteral("state")).toString() == QStringLiteral("report") && snapshot.value(QStringLiteral("reachability")).toString() == QStringLiteral("reachable")
            && snapshot.value(QStringLiteral("httpStatus")).toInt() == 200 && snapshot.value(QStringLiteral("listPublished")).toBool() && snapshot.value(QStringLiteral("modelCount")).toInt() == 2
            && snapshot.value(QStringLiteral("requestsSubmitted")).toInt() == 1,
        "complete: the snapshot is the whitelisted summary of the report (state, reachability, status 200, 2 models, 1 request)");
    check(snapshot.keys().size() == 13, "complete: the snapshot has exactly the 13 whitelisted keys");
    check(!rig.sink.anyLineContains("SENTINEL-MODEL"), "complete: no model id appears anywhere in the evidence");

    const QJsonObject end = rig.sink.ofKind(QStringLiteral("run-end")).front();
    check(end.value(QStringLiteral("complete")).toBool() && end.value(QStringLiteral("exitCode")).toInt() == 0 && end.value(QStringLiteral("reason")).toString() == QStringLiteral("closed")
            && end.value(QStringLiteral("acceptedIds")).toInt() == 4 && end.value(QStringLiteral("reportsMatched")).toInt() == 4 && end.value(QStringLiteral("stopCodes")).toArray().isEmpty(),
        "complete: run-end says complete, exit 0, reason closed, 4 accepted, 4 matched, no stop codes");
    rig.teardown("complete");
}

// ---- A2 the fifth accepted id --------------------------------------------------------------------------------------------

void overLimit()
{
    Rig rig;
    for (int i = 0; i < 4; ++i) rig.checkAndWait();
    check(rig.audit->locked() && rig.lockCalls == 1, "over limit: locked after the fourth");
    // the host input is locked, but a bypass (not the UI) can still reach the controller: the audit must see it, not prevent it
    const quint64 fifth = rig.checkAndWait();
    check(fifth == 5 && rig.audit->acceptedCount() == 5, "over limit: a fifth accepted id is COUNTED, not hidden");
    check(rig.audit->stopCodes() == QStringList {QStringLiteral("accepted.over_limit")}, "over limit: the stop code is accepted.over_limit");
    check(rig.lockCalls == 1, "over limit: the lock hook ran exactly once overall");
    check(rig.audit->finalize(QStringLiteral("closed")) == 11, "over limit: exit code 11 (stop)");
    check(rig.sink.ofKind(QStringLiteral("stop")).size() == 1 && rig.sink.ofKind(QStringLiteral("stop")).front().value(QStringLiteral("code")).toString() == QStringLiteral("accepted.over_limit"),
        "over limit: exactly one stop record with the literal code");
    const QJsonObject end = rig.sink.ofKind(QStringLiteral("run-end")).front();
    check(!end.value(QStringLiteral("complete")).toBool() && end.value(QStringLiteral("exitCode")).toInt() == 11, "over limit: run-end says not complete, 11");
    rig.teardown("over limit");
}

// ---- A3 an accepted request that ends at once (spawn failure): the id is not missed ------------------------------------------

void immediateSpawnFailure()
{
    Rig rig(4, false, [](PCC::TestOptions& options) { options.coordinator.spawn = [](std::function<void(std::stop_token)>) { return std::jthread(); }; });
    const quint64 id = rig.ctrl->checkConnection(rig.providerQ);
    check(id == 1, "spawn failure: the request was accepted with id 1 (independent oracle)");
    check(rig.ctrl->checkingProviderId().isEmpty(), "spawn failure: when the signals arrived nothing was 'checking' any more (the case a live-intent-only counter misses)");
    check(rig.observer->finishedIds == std::vector<quint64> {1} && rig.observer->terminals == std::vector<QString> {QStringLiteral("error")}, "spawn failure: the observer saw one terminal 'error' for id 1");
    check(rig.audit->acceptedCount() == 1, "spawn failure: the audit counted the accepted id from the TERMINAL event");
    check(rig.audit->terminalCount(QStringLiteral("error")) == 1 && rig.audit->reportsMatched() == 0, "spawn failure: one error terminal, no report");
    check(rig.audit->stopCodes() == QStringList {QStringLiteral("terminal.unexpected")}, "spawn failure: an error terminal is outside the V16 protocol: stop terminal.unexpected");
    check(rig.audit->locked() && rig.lockCalls == 1, "spawn failure: the stop locked the input once");
    const std::vector<QJsonObject> terminals = rig.sink.ofKind(QStringLiteral("terminal"));
    check(terminals.size() == 1 && terminals.front().value(QStringLiteral("requestId")).toString() == QStringLiteral("1") && terminals.front().value(QStringLiteral("terminal")).toString() == QStringLiteral("error")
            && terminals.front().value(QStringLiteral("snapshotMatches")).toBool()
            && terminals.front().value(QStringLiteral("snapshot")).toObject().value(QStringLiteral("state")).toString() == QStringLiteral("error"),
        "spawn failure: the terminal record carries id 1, 'error' and its own matching error snapshot");
    check(rig.sink.ofKind(QStringLiteral("intent")).empty(), "spawn failure: there was no live intent to record");
    check(rig.audit->finalize(QStringLiteral("closed")) == 11, "spawn failure: exit code 11");
    check(rig.port.calls() == 0, "spawn failure: nothing reached the port");
    rig.teardown("spawn failure");
}

// ---- A4 intent while the request runs, deduplicated with its terminal --------------------------------------------------------

void liveIntent()
{
    Rig rig;
    rig.holdOnGate();
    const quint64 id = rig.ctrl->checkConnection(rig.providerQ);
    check(id == 1, "intent: accepted with id 1");
    check(rig.audit->acceptedCount() == 1 && rig.audit->terminalCount(QStringLiteral("report")) == 0, "intent: the id is counted while the request still runs, before any terminal");
    const std::vector<QJsonObject> intents = rig.sink.ofKind(QStringLiteral("intent"));
    check(intents.size() == 1 && intents.front().value(QStringLiteral("requestId")).toString() == QStringLiteral("1") && intents.front().value(QStringLiteral("providerId")).toString() == rig.providerQ,
        "intent: one intent record with the decimal id and the provider");
    check(rig.sink.ofKind(QStringLiteral("terminal")).empty(), "intent: no terminal record yet");
    check(rig.port.waitCalls(1), "intent: the worker entered the port");
    rig.gate.set();
    check(processUntil([&] { return !rig.observer->finishedIds.empty(); }), "intent: the report arrived after the gate was released");
    check(rig.audit->acceptedCount() == 1, "intent: the terminal of the same id does not count it twice");
    check(rig.audit->reportsMatched() == 1 && rig.sink.ofKind(QStringLiteral("intent")).size() == 1 && rig.sink.ofKind(QStringLiteral("terminal")).size() == 1,
        "intent: still one intent and one terminal record");
    check(rig.audit->finalize(QStringLiteral("closed")) == 10, "intent: one of four accepted ids is an incomplete audit: exit code 10");
    rig.teardown("intent");
}

// ---- A5 a 20-digit id is parsed strictly in C++ -----------------------------------------------------------------------------

void largestId()
{
    Rig rig(4, false, [](PCC::TestOptions& options) { options.coordinator.firstRequestId = std::numeric_limits<std::uint64_t>::max() - 1; });
    rig.holdOnGate();
    const quint64 id = rig.ctrl->checkConnection(rig.providerQ);
    check(id == std::numeric_limits<quint64>::max() - 1 && decimal(id) == QStringLiteral("18446744073709551614"), "large id: accepted as 18446744073709551614");
    const std::vector<QJsonObject> intents = rig.sink.ofKind(QStringLiteral("intent"));
    check(intents.size() == 1 && intents.front().value(QStringLiteral("requestId")).toString() == QStringLiteral("18446744073709551614") && rig.audit->acceptedCount() == 1,
        "large id: the intent record carries the exact 20-digit decimal string (never a JS-style double)");
    rig.gate.set();
    check(processUntil([&] { return !rig.observer->finishedIds.empty(); }), "large id: the report arrived");
    check(rig.audit->reportsMatched() == 1 && rig.audit->acceptedCount() == 1 && rig.audit->stopCodes().isEmpty(), "large id: one matching report, no stop");
    rig.teardown("large id");
}

// ---- A6 an admission refusal ends the run -----------------------------------------------------------------------------------

void admissionRefusal()
{
    Rig rig(4, false, [](PCC::TestOptions& options) { options.coordinator.firstRequestId = std::numeric_limits<std::uint64_t>::max(); });
    const quint64 id = rig.ctrl->checkConnection(rig.providerQ);
    check(id == 0, "refusal: the request was refused (id 0)");
    check(rig.observer->refusals.size() == 1 && !rig.observer->refusals.front().isEmpty(), "refusal: the observer saw one refusal with a code: " + str(rig.observer->refusals.empty() ? QString() : rig.observer->refusals.front()));
    check(rig.audit->refusalCount() == 1 && rig.audit->acceptedCount() == 0, "refusal: counted as a refusal, NOT as an accepted id");
    check(rig.audit->stopCodes() == QStringList {QStringLiteral("refusal")} && rig.audit->locked() && rig.lockCalls == 1, "refusal: it ends the manual run: stop 'refusal', input locked once");
    const std::vector<QJsonObject> refusals = rig.sink.ofKind(QStringLiteral("refusal"));
    check(refusals.size() == 1 && refusals.front().value(QStringLiteral("providerId")).toString() == rig.providerQ
            && (rig.observer->refusals.empty() || refusals.front().value(QStringLiteral("code")).toString() == rig.observer->refusals.front()),
        "refusal: one refusal record with the provider and the code the observer saw");
    check(rig.sink.ofKind(QStringLiteral("terminal")).empty(), "refusal: no terminal record exists for a refusal");
    check(rig.audit->finalize(QStringLiteral("closed")) == 11, "refusal: exit code 11");
    rig.teardown("refusal");

    // an unknown provider is a refusal as well (the second shape of refusal)
    Rig unknown;
    check(unknown.ctrl->checkConnection(QStringLiteral("no-such-provider")) == 0, "refusal: an unknown provider is refused");
    check(unknown.audit->refusalCount() == 1 && unknown.audit->acceptedCount() == 0 && unknown.audit->stopCodes() == QStringList {QStringLiteral("refusal")}, "refusal: an unknown provider is a refusal stop, not an accepted id");
    unknown.teardown("refusal unknown");
}

// ---- A7 cancelled request: not part of the protocol -----------------------------------------------------------------------

void cancelledRequest()
{
    Rig rig;
    rig.holdOnGate();
    const quint64 id = rig.ctrl->checkConnection(rig.providerQ);
    check(id == 1 && rig.port.waitCalls(1), "cancel: request 1 runs");
    check(rig.ctrl->cancel(), "cancel: the running request was cancelled");
    check(processUntil([&] { return !rig.observer->finishedIds.empty(); }), "cancel: a terminal arrived for the cancelled request");
    check(rig.observer->finishedIds == std::vector<quint64> {1}, "cancel: exactly one terminal, for id 1");
    check(!rig.observer->terminals.empty() && rig.observer->terminals.front() != QStringLiteral("report"), "cancel: the terminal is not a report (it was: " + str(rig.observer->terminals.empty() ? QString() : rig.observer->terminals.front()) + ")");
    check(rig.audit->acceptedCount() == 1 && rig.audit->reportsMatched() == 0, "cancel: one accepted id, no matching report");
    check(rig.audit->stopCodes() == QStringList {QStringLiteral("terminal.unexpected")}, "cancel: a non-report terminal is a stop");
    check(rig.audit->finalize(QStringLiteral("closed")) == 11, "cancel: exit code 11");
    rig.teardown("cancel");
}

// ---- A7b a newer request supersedes a running one ------------------------------------------------------------------------

void supersededRequest()
{
    Rig rig;
    rig.holdOnGate();
    const std::string second = rig.catalog.add("p2");
    const QString secondQ = QString::fromStdString(second);
    const quint64 first = rig.ctrl->checkConnection(rig.providerQ);
    check(first == 1 && rig.port.waitCalls(1), "superseded: request 1 runs");
    const quint64 newer = rig.ctrl->checkConnection(secondQ);
    check(newer == 2, "superseded: the newer request for another provider is accepted with id 2");
    check(rig.audit->acceptedCount() == 2, "superseded: both ids are counted at once (1 from its intent, 2 from its intent or the supersede terminal)");
    rig.gate.set();
    check(processUntil([&] { return rig.observer->finishedIds.size() >= 2; }), "superseded: the newer request ended");
    check(rig.observer->finishedIds == (std::vector<quint64> {1, 2}) && rig.observer->terminals == (std::vector<QString> {QStringLiteral("superseded"), QStringLiteral("report")}),
        "superseded: the observer saw 'superseded' for id 1, then 'report' for id 2");
    check(rig.audit->acceptedCount() == 2 && rig.audit->reportsMatched() == 1 && rig.audit->terminalCount(QStringLiteral("report")) == 1 && rig.audit->terminalCount(QStringLiteral("superseded")) == 1,
        "superseded: each id counted once, one 'superseded' terminal, one matching report (of id 2)");
    check(rig.audit->stopCodes() == QStringList {QStringLiteral("terminal.unexpected")}, "superseded: a superseded terminal is outside the V16 protocol: stop terminal.unexpected");
    // the superseded terminal never receives somebody else's snapshot
    bool supersededHasNoSnapshot = false;
    for (const QJsonObject& record : rig.sink.ofKind(QStringLiteral("terminal"))) {
        if (record.value(QStringLiteral("terminal")).toString() == QStringLiteral("superseded"))
            supersededHasNoSnapshot = record.value(QStringLiteral("requestId")).toString() == QStringLiteral("1") && !record.value(QStringLiteral("snapshotMatches")).toBool() && record.value(QStringLiteral("snapshot")).isNull();
    }
    check(supersededHasNoSnapshot, "superseded: the 'superseded' terminal of id 1 carries snapshot null, not the report of id 2");
    check(rig.audit->finalize(QStringLiteral("closed")) == 11, "superseded: exit code 11");
    rig.teardown("superseded");
}

// ---- A7c the fourth accepted id locks while it still runs; its report is still recorded -----------------------------------

void fourthRunningLocksBeforeTerminal()
{
    Rig rig;
    rig.port.setBehavior([&rig](int call, const app::ModelDiscoveryRequest& request) {
        if (call == 4) static_cast<void>(rig.faults.waited(rig.gate.waitOrStop(request.stop, kBound), "timed out waiting for the gate"));
        return okResult(request, {"alpha"});
    });
    for (int i = 0; i < 3; ++i) rig.checkAndWait();
    check(!rig.audit->locked() && rig.lockCalls == 0 && rig.audit->reportsMatched() == 3, "fourth running: three reports, still unlocked");
    const quint64 fourth = rig.ctrl->checkConnection(rig.providerQ);
    check(fourth == 4 && rig.port.waitCalls(4), "fourth running: request 4 is accepted and runs");
    check(rig.observer->finishedIds.size() == 3, "fourth running: its terminal has NOT arrived yet");
    check(rig.audit->acceptedCount() == 4 && rig.audit->locked() && rig.audit->lockReason() == QStringLiteral("limit") && rig.lockCalls == 1,
        "fourth running: the input is locked at the fourth accepted id BEFORE its terminal");
    check(rig.audit->reportsMatched() == 3, "fourth running: only three reports so far");
    rig.gate.set();
    check(processUntil([&] { return rig.observer->finishedIds.size() >= 4; }), "fourth running: the fourth request was NOT cancelled by the lock and its report arrived");
    check(rig.observer->terminals.back() == QStringLiteral("report") && rig.audit->reportsMatched() == 4 && rig.audit->stopCodes().isEmpty(), "fourth running: its matching report is recorded, no stop");
    const std::vector<QJsonObject> terminals = rig.sink.ofKind(QStringLiteral("terminal"));
    check(terminals.size() == 4 && terminals.back().value(QStringLiteral("requestId")).toString() == QStringLiteral("4") && terminals.back().value(QStringLiteral("snapshotMatches")).toBool(),
        "fourth running: the record of id 4 is a matching report");
    check(rig.lockCalls == 1 && rig.audit->finalize(QStringLiteral("closed")) == 0, "fourth running: the hook ran once; the audit is complete (exit 0)");
    rig.teardown("fourth running");
}

// ---- A7d repeated notifications are not repeated intents -----------------------------------------------------------------

void repeatedNotifications()
{
    Rig rig;
    rig.holdOnGate();
    const std::string second = rig.catalog.add("p2");
    const QString secondQ = QString::fromStdString(second);
    int stateSignals = 0;
    QObject counter;
    QObject::connect(rig.ctrl.get(), &PCC::stateChanged, &counter, [&stateSignals] { ++stateSignals; });
    const quint64 id = rig.ctrl->checkConnection(rig.providerQ);
    check(id == 1 && rig.port.waitCalls(1), "repeat: request 1 runs");
    const int afterAccept = stateSignals;
    rig.ctrl->selectProvider(secondQ);
    rig.ctrl->selectProvider(rig.providerQ);
    rig.ctrl->selectProvider(secondQ);
    rig.ctrl->selectProvider(rig.providerQ);
    check(stateSignals >= afterAccept + 2, "repeat: the selections really produced further stateChanged notifications (" + std::to_string(stateSignals - afterAccept) + ")");
    check(rig.audit->acceptedCount() == 1 && rig.sink.ofKind(QStringLiteral("intent")).size() == 1, "repeat: still one accepted id and one intent record");
    rig.gate.set();
    check(processUntil([&] { return !rig.observer->finishedIds.empty(); }), "repeat: the report arrived");
    check(rig.audit->acceptedCount() == 1 && rig.audit->reportsMatched() == 1 && rig.sink.ofKind(QStringLiteral("intent")).size() == 1, "repeat: the terminal and later notifications did not add a second intent or id");
    rig.teardown("repeat");
}

// ---- A7e ARTIFICIAL events: id/snapshot mismatch and id 0 (emitted by the test, NOT a natural scenario) ---------------------

void artificialEvents()
{
    {
        Rig rig;
        rig.checkAndWait();   // a real report with id 1 is the controller's current view of the provider
        // ARTIFICIAL: a terminal for id 2 although the controller's view still belongs to id 1 (the shape of an event/view mix-up)
        emit rig.ctrl->checkFinished(2, rig.providerQ, QStringLiteral("report"));
        check(rig.audit->acceptedCount() == 2 && rig.audit->terminalCount(QStringLiteral("report")) == 2, "artificial: the event's id is counted");
        check(rig.audit->reportsMatched() == 1, "artificial: the mismatching event is NOT counted as a matching report");
        check(rig.audit->stopCodes() == QStringList {QStringLiteral("snapshot.mismatch")}, "artificial: the stop code is snapshot.mismatch");
        const std::vector<QJsonObject> terminals = rig.sink.ofKind(QStringLiteral("terminal"));
        check(terminals.size() == 2 && terminals.back().value(QStringLiteral("requestId")).toString() == QStringLiteral("2") && !terminals.back().value(QStringLiteral("snapshotMatches")).toBool()
                && terminals.back().value(QStringLiteral("snapshot")).isNull(),
            "artificial: the record of id 2 has snapshotMatches=false and snapshot null (never the report of id 1)");
        check(terminals.front().value(QStringLiteral("snapshotMatches")).toBool() && terminals.front().value(QStringLiteral("snapshot")).isObject(), "artificial: the real report of id 1 kept its own snapshot");
        check(rig.audit->locked() && rig.lockCalls == 1 && rig.audit->finalize(QStringLiteral("closed")) == 11, "artificial: locked once, exit code 11");
        rig.teardown("artificial mismatch");
    }
    {
        Rig rig;
        // ARTIFICIAL: a terminal with request id 0
        emit rig.ctrl->checkFinished(0, rig.providerQ, QStringLiteral("report"));
        check(rig.audit->acceptedCount() == 0 && rig.audit->stopCodes() == QStringList {QStringLiteral("id.invalid")}, "artificial: id 0 is never an accepted id; the stop code is id.invalid");
        check(rig.sink.ofKind(QStringLiteral("terminal")).empty() && rig.audit->finalize(QStringLiteral("closed")) == 11, "artificial: no terminal record for id 0, exit code 11");
        rig.teardown("artificial id 0");
    }
    {
        Rig rig;
        // ARTIFICIAL: a terminal for a provider the controller never saw (its view is the default one)
        emit rig.ctrl->checkFinished(5, QStringLiteral("ghost-provider"), QStringLiteral("report"));
        check(rig.audit->acceptedCount() == 1 && rig.audit->reportsMatched() == 0 && rig.audit->stopCodes() == QStringList {QStringLiteral("snapshot.mismatch")}, "artificial: a terminal of an unknown provider is a mismatch");
        rig.teardown("artificial ghost");
    }
    {
        // the lock hook throws: it never escapes, the lock still holds
        Rig rig;
        rig.hookThrows = true;
        rig.audit->stop(QStringLiteral("window.missing"));
        check(rig.audit->locked() && rig.lockCalls == 1 && rig.audit->stopCodes() == QStringList {QStringLiteral("window.missing")}, "hook: a throwing lock hook does not escape; the lock and the stop stand");
        check(rig.audit->finalize(QStringLiteral("host-failure")) == 11, "hook: exit code 11");
        rig.teardown("hook throws");
    }
}

// ---- A8 early close, stop() ----------------------------------------------------------------------------------------------

void incompleteAndStop()
{
    {
        Rig rig;
        rig.checkAndWait();
        rig.checkAndWait();
        check(rig.audit->finalize(QStringLiteral("closed")) == 10, "incomplete: two of four reports then close: exit code 10");
        const QJsonObject end = rig.sink.ofKind(QStringLiteral("run-end")).front();
        check(!end.value(QStringLiteral("complete")).toBool() && end.value(QStringLiteral("exitCode")).toInt() == 10 && end.value(QStringLiteral("acceptedIds")).toInt() == 2, "incomplete: run-end says not complete, 10, 2 accepted");
        check(!rig.audit->locked() && rig.lockCalls == 0, "incomplete: closing early locks nothing");
        rig.teardown("incomplete");
    }
    {
        Rig rig;
        check(rig.audit->finalize(QStringLiteral("closed")) == 10, "incomplete: nothing done at all is exit code 10");
        rig.teardown("nothing");
    }
    {
        Rig rig;
        rig.audit->stop(QStringLiteral("window.missing"));
        rig.audit->stop(QStringLiteral("window.missing"));
        rig.audit->stop(QStringLiteral("engine.failed"));
        check(rig.audit->stopCodes() == (QStringList {QStringLiteral("window.missing"), QStringLiteral("engine.failed")}), "stop: a code is recorded once, in order");
        check(rig.sink.ofKind(QStringLiteral("stop")).size() == 2, "stop: two stop records for two distinct codes");
        check(rig.audit->locked() && rig.audit->lockReason() == QStringLiteral("window.missing") && rig.lockCalls == 1, "stop: locked once, with the FIRST reason");
        check(rig.audit->finalize(QStringLiteral("host-failure")) == 11, "stop: exit code 11");
        rig.teardown("stop");
    }
}

// ---- A9 writer failure ---------------------------------------------------------------------------------------------------

void writerFailure()
{
    {
        // run-start (1) and the first intent (2) are written; the first terminal (3) fails
        Rig rig;
        rig.sink.failFrom = 3;
        for (int i = 0; i < 4; ++i) rig.checkAndWait();
        check(rig.audit->writerFailed(), "writer: a failed append is a writer failure");
        check(rig.audit->acceptedCount() == 4 && rig.audit->reportsMatched() == 4, "writer: the counting itself continues (4 accepted, 4 matching)");
        check(rig.audit->stopCodes() == QStringList {QStringLiteral("writer.failure")}, "writer: the stop code is writer.failure");
        check(rig.audit->locked() && rig.lockCalls == 1 && rig.audit->lockReason() != QStringLiteral("limit"), "writer: the failure locked the input first (before the limit), once");
        check(rig.sink.attempts == 3, "writer: after a failure the sink is NOT used again (3 attempts, not more): " + std::to_string(rig.sink.attempts));
        check(rig.audit->finalize(QStringLiteral("closed")) == 12 && rig.audit->exitCode() == 12, "writer: exit code 12 even though every report matched");
        rig.teardown("writer");
    }
    {
        // the sink THROWS: never an exception out of a slot
        Rig rig;
        rig.sink.throwAt = 2;
        rig.checkAndWait();
        check(rig.audit->writerFailed() && rig.audit->stopCodes() == QStringList {QStringLiteral("writer.failure")}, "writer: a throwing sink is a writer failure, not a crash");
        check(rig.audit->finalize(QStringLiteral("closed")) == 12, "writer: exit code 12 for a throwing sink");
        rig.teardown("writer throw");
    }
    {
        // only run-end fails
        Rig rig;
        for (int i = 0; i < 4; ++i) rig.checkAndWait();
        rig.sink.failFrom = rig.sink.attempts + 1;
        check(rig.audit->finalize(QStringLiteral("closed")) == 12, "writer: a failed run-end write is exit code 12 and finalize reports it");
        check(rig.audit->exitCode() == 12, "writer: exitCode() agrees after the failed run-end");
        rig.teardown("writer run-end");
    }
    {
        // the very first write (run-start) fails
        MemorySink sink;
        sink.failFrom = 1;
        Catalog catalog;
        ControllablePort port;
        std::unique_ptr<PCC> ctrl = std::make_unique<PCC>(port, catalog.service, PCC::TestOptions {}, nullptr);
        int lockCalls = 0;
        v16::AuditOptions options;
        options.runId = QStringLiteral("RUN-TEST");
        options.clock = fixedClock;
        options.lockHook = [&lockCalls] { ++lockCalls; };
        auto audit = std::make_unique<v16::RunAudit>(*ctrl, sink, std::move(options));
        check(audit->writerFailed() && audit->locked() && lockCalls == 1, "writer: a failing run-start already locks");
        check(audit->finalize(QStringLiteral("closed")) == 12, "writer: exit code 12");
        audit.reset();
        ctrl.reset();
    }
}

// ---- A10 mailbox, message guard, Qt warnings from any thread -------------------------------------------------------------

std::vector<QString> g_capturedMessages;
void captureHandler(QtMsgType, const QMessageLogContext&, const QString& message)
{
    g_capturedMessages.push_back(message);
}
void otherHandler(QtMsgType, const QMessageLogContext&, const QString&) {}

void messageGuardTests()
{
    g_capturedMessages.clear();
    const QtMessageHandler original = qInstallMessageHandler(captureHandler);
    auto mailbox = std::make_shared<v16::FaultMailbox>();
    {
        v16::QtMessageFaultGuard guard(mailbox);
        qDebug("a debug line");
        qInfo("an info line");
        check(mailbox->count() == 0, "guard: debug and info do not raise the mailbox");
        qWarning("a warning line");
        check(mailbox->count() == 1, "guard: a warning raises the mailbox once");
        qCritical("a critical line");
        check(mailbox->count() == 2, "guard: a critical message raises it too");
        std::thread worker([] { qWarning("a warning from another thread"); });
        worker.join();
        check(mailbox->count() == 3, "guard: a warning from ANOTHER thread raises it (atomic, no lock-order trouble)");
        // a second guard at the same time is refused, and the first stays intact
        bool refusedSecond = false;
        try {
            v16::QtMessageFaultGuard second(std::make_shared<v16::FaultMailbox>());
        } catch (const std::logic_error&) {
            refusedSecond = true;
        }
        check(refusedSecond, "guard: a second simultaneous guard is refused with std::logic_error");
        qWarning("after the refused second guard");
        check(mailbox->count() == 4, "guard: the first guard still works after the refusal");
    }
    const bool forwarded = g_capturedMessages.size() == 6 && g_capturedMessages[0] == QStringLiteral("a debug line") && g_capturedMessages[1] == QStringLiteral("an info line")
        && g_capturedMessages[2] == QStringLiteral("a warning line") && g_capturedMessages[3] == QStringLiteral("a critical line")
        && g_capturedMessages[4] == QStringLiteral("a warning from another thread") && g_capturedMessages[5] == QStringLiteral("after the refused second guard");
    check(forwarded, "guard: EVERY message reached the previous handler, none was swallowed (got " + std::to_string(g_capturedMessages.size()) + ")");
    // after the guard the previous handler is back (a silent handler is installed now so the next warnings print nothing)
    const QtMessageHandler restored = qInstallMessageHandler(otherHandler);
    check(restored == captureHandler, "guard: the destructor restored the previous handler");
    const int countAfter = mailbox->count();
    qWarning("after the guard is gone");   // the mailbox is no longer fed
    check(mailbox->count() == countAfter, "guard: after destruction nothing raises the mailbox");
    // a guard can be created again after the first one is gone
    {
        v16::QtMessageFaultGuard again(mailbox);
        qWarning("second life");
        check(mailbox->count() == countAfter + 1, "guard: a new guard works after the first one was destroyed");
    }
    const QtMessageHandler afterSecond = qInstallMessageHandler(original);
    check(afterSecond == otherHandler, "guard: the second guard also restored the handler it found");
}

void mailboxAndAudit()
{
    // the guard raises, the audit hears it on the owner thread and the exit code becomes 13
    {
        Rig rig(4, true);
        v16::QtMessageFaultGuard guard(rig.mailbox);
        for (int i = 0; i < 4; ++i) rig.checkAndWait();
        check(rig.audit->exitCode() == 0, "mailbox: complete so far (live code 0)");
        std::thread worker([] { qWarning("MAILBOX-TEST-WARNING-THREAD"); });
        worker.join();
        check(rig.mailbox->count() == 1, "mailbox: raised once");
        check(processUntil([&] { return rig.audit->stopCodes().contains(QStringLiteral("qt.warning")); }), "mailbox: the audit heard the warning through the event queue on the owner thread");
        check(rig.audit->finalize(QStringLiteral("closed")) == 13, "mailbox: exit code 13 (Qt warning) although all four reports matched");
        check(rig.sink.ofKind(QStringLiteral("stop")).size() == 1 && rig.sink.ofKind(QStringLiteral("stop")).front().value(QStringLiteral("code")).toString() == QStringLiteral("qt.warning"), "mailbox: one stop record qt.warning");
        rig.teardown("mailbox");
    }
    // a warning raised BEFORE the audit exists is not lost
    {
        auto mailbox = std::make_shared<v16::FaultMailbox>();
        mailbox->raise();
        Catalog catalog;
        ControllablePort port;
        PCC ctrl(port, catalog.service, PCC::TestOptions {}, nullptr);
        MemorySink sink;
        v16::AuditOptions options;
        options.runId = QStringLiteral("RUN-TEST");
        options.clock = fixedClock;
        options.faults = mailbox;
        {
            v16::RunAudit audit(ctrl, sink, std::move(options));
            check(audit.stopCodes() == QStringList {QStringLiteral("qt.warning")}, "mailbox: a warning that came before the audit is already a stop");
            check(audit.finalize(QStringLiteral("closed")) == 13, "mailbox: ... and exit code 13");
        }
    }
    // a warning raised AFTER finalize still counts in exitCode()
    {
        Rig rig(4, true);
        for (int i = 0; i < 4; ++i) rig.checkAndWait();
        check(rig.audit->finalize(QStringLiteral("closed")) == 0, "mailbox: clean finalize is 0");
        rig.mailbox->raise();
        check(rig.audit->exitCode() == 13, "mailbox: a warning after finalize still changes exitCode() to 13");
        const std::size_t linesAtEnd = rig.sink.lines.size();
        processFor(std::chrono::milliseconds(30));   // the queued kick runs now
        check(rig.sink.lines.size() == linesAtEnd && rig.sink.kinds().last() == QStringLiteral("run-end"),
            "mailbox: ... but the finished JSONL is not rewritten: the same lines, run-end still last");
        rig.teardown("mailbox after finalize");
    }
    // a late raise after the audit is gone only counts; the queued functor must not touch a dead audit
    {
        Rig rig(4, true);
        std::shared_ptr<v16::FaultMailbox> mailbox = rig.mailbox;
        rig.audit.reset();
        mailbox->raise();
        mailbox->raise();
        processFor(std::chrono::milliseconds(30));
        check(mailbox->count() == 2, "mailbox: a raise after the audit is destroyed only counts (no crash)");
        rig.teardown("mailbox late");
    }
    // a raise that is QUEUED while the audit exists, then the audit dies before the queue runs
    {
        Rig rig(4, true);
        std::shared_ptr<v16::FaultMailbox> mailbox = rig.mailbox;
        mailbox->raise();   // queued functor holds the link
        rig.audit.reset();  // the link is cleared on this thread
        processFor(std::chrono::milliseconds(30));
        check(mailbox->count() == 1, "mailbox: a queued raise that outlives its audit is harmless");
        rig.teardown("mailbox queued");
    }
}

// ---- follow-up R3: the guarded handler echoes to stderr itself -----------------------------------------------------------------
//
// The test fixtures below (a replaced Qt handler, a redirected descriptor 2) are RAII objects: they are restored on the normal path, when an
// exception unwinds and in the destructor, and a failed restore is recorded as a fault in a LOCAL receiver (never thrown from a destructor, never
// printed while stderr is still captured). Real, unexpected faults are moved into the group's aggregate (g_faults) and fail the support result; the
// ONE deliberately provoked restore failure is consumed locally.

#if defined(_WIN32)
/// Local receiver of cleanup faults of the fixtures of this section.
struct CleanupFaults {
    std::vector<std::string> items;
    void record(std::string what) noexcept
    {
        try {
            items.push_back(std::move(what));
        } catch (...) {
            // nothing more can be done from a destructor
        }
    }
};

/// Moves unexpected cleanup faults into the group's aggregate (the support result fails) - call it only when stderr is NOT captured.
void absorbCleanupFaults(CleanupFaults& faults, const std::string& what)
{
    for (const std::string& item : faults.items) {
        ++g_faults;
        std::cerr << "FAULT (" << what << "): " << item << '\n';
    }
    faults.items.clear();
}

/// The Qt message handler that is installed RIGHT NOW (read without changing it).
QtMessageHandler currentHandler()
{
    const QtMessageHandler current = qInstallMessageHandler(otherHandler);
    qInstallMessageHandler(current);
    return current;
}

/// Installs `handler` and puts the earlier one back on every exit path. A handler that was replaced by somebody else in between is a fault.
class QtHandlerScope {
public:
    QtHandlerScope(QtMessageHandler handler, CleanupFaults& faults)
        : installed_(handler)
        , faults_(faults)
        , previous_(qInstallMessageHandler(handler))
    {
    }
    ~QtHandlerScope()
    {
        const QtMessageHandler removed = qInstallMessageHandler(previous_);
        if (removed != installed_) faults_.record("qt handler: another handler was installed while the scope was active");
    }
    QtHandlerScope(const QtHandlerScope&) = delete;
    QtHandlerScope& operator=(const QtHandlerScope&) = delete;

private:
    QtMessageHandler installed_;
    CleanupFaults& faults_;
    QtMessageHandler previous_;
};

/// Redirects file descriptor 2 into a file and restores it - on the normal path, when an exception unwinds and in the destructor. Nothing may call
/// check() while it is active (a failure line would land in the file); the test reads the file after finish(). finish() is idempotent. A failed
/// restore is recorded ONCE in `faults`; the descriptor is then put back by a second, direct attempt so that later tests keep a sane stderr.
/// `restoreCall` is a TEST-ONLY seam for the first (primary) restore attempt; empty means the real _dup2.
class StderrCapture {
public:
    using Dup2 = std::function<int(int, int)>;

    StderrCapture(const QString& path, CleanupFaults& faults, Dup2 restoreCall = {})
        : faults_(faults)
        , restoreCall_(std::move(restoreCall))
    {
        std::fflush(stderr);
        saved_ = _dup(2);
        fd_ = _wopen(path.toStdWString().c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
        if (saved_ >= 0 && fd_ >= 0 && _dup2(fd_, 2) == 0) active_ = true;
    }
    ~StderrCapture() { finish(); }
    StderrCapture(const StderrCapture&) = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;
    [[nodiscard]] bool active() const noexcept { return active_; }
    void finish() noexcept
    {
        if (active_) {
            std::fflush(stderr);
            const int primary = restoreCall_ ? restoreCall_(saved_, 2) : _dup2(saved_, 2);
            if (primary != 0) {
                faults_.record("stderr capture: restoring descriptor 2 failed");
                if (_dup2(saved_, 2) != 0) faults_.record("stderr capture: the second, direct restore of descriptor 2 failed as well");
            }
            active_ = false;
        }
        if (saved_ >= 0 && _close(saved_) != 0) faults_.record("stderr capture: closing the saved descriptor failed");
        if (fd_ >= 0 && _close(fd_) != 0) faults_.record("stderr capture: closing the capture file descriptor failed");
        saved_ = -1;
        fd_ = -1;
    }

private:
    CleanupFaults& faults_;
    Dup2 restoreCall_;
    int saved_ = -1;
    int fd_ = -1;
    bool active_ = false;
};

QByteArray readAll(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<unreadable>");
}

/// Writes a probe to the REAL stderr (it is visible in the test log) - used after a restore to show that descriptor 2 left the capture file.
void probeStderr(const char* text)
{
    std::fprintf(stderr, "[v16 test] stderr probe: %s\n", text);
    std::fflush(stderr);
}
#endif

void stderrEchoTests()
{
#if defined(_WIN32)
    QTemporaryDir directory(QDir::tempPath() + QStringLiteral("/v16-stderr-XXXXXX"));
    check(directory.isValid(), "stderr: the temporary test directory exists");
    if (!directory.isValid()) return;
    const QString marker = QStringLiteral("V16-STDERR-MARKER-7f3a91");
    CleanupFaults faults;
    const QtMessageHandler outer = currentHandler();

    // 1. normal path: a SILENT previous handler, the marker from a worker thread, everything restored
    {
        const QString path = directory.path() + QStringLiteral("/normal.txt");
        g_capturedMessages.clear();
        auto mailbox = std::make_shared<v16::FaultMailbox>();
        bool captureWorked = false;
        QtMessageHandler afterGuard = nullptr;
        {
            QtHandlerScope silent(captureHandler, faults);   // the previous handler never writes to stderr
            {
                StderrCapture capture(path, faults);
                captureWorked = capture.active();
                {
                    v16::QtMessageFaultGuard guard(mailbox);
                    std::thread worker([&marker] { qWarning("%s", marker.toLatin1().constData()); });
                    worker.join();
                }
                afterGuard = currentHandler();
                capture.finish();
            }
        }
        check(captureWorked, "stderr: descriptor 2 could be redirected for this test");
        check(afterGuard == captureHandler, "stderr: the guard's destructor restored the previous (silent) handler");
        check(currentHandler() == outer, "stderr: the handler scope put the ORIGINAL handler back on the normal path");
        const QByteArray text = readAll(path);
        check(text.contains(marker.toLatin1()), "stderr: the marker warning of a worker thread reached STDERR through the guard's own echo (previous handler silent): '" + text.toStdString() + "'");
        check(text.count(marker.toLatin1()) == 1, "stderr: the marker line appears exactly once with a silent previous handler");
        check(g_capturedMessages.size() == 1 && g_capturedMessages.front() == marker, "stderr: the previous handler ALSO received the message");
        check(mailbox->count() == 1, "stderr: and the mailbox was raised once");
        check(faults.items.empty(), "stderr: the normal path produced no cleanup fault");
        absorbCleanupFaults(faults, "stderr normal");
        probeStderr("normal path restored");
        check(!readAll(path).contains("normal path restored"), "stderr: after the normal restore, descriptor 2 no longer writes into the capture file");
    }

    // 2. unwind: an exception after the handler is installed and descriptor 2 is redirected reaches the outer catch with BOTH restored
    {
        const QString path = directory.path() + QStringLiteral("/unwind.txt");
        bool caught = false;
        QtMessageHandler insideHandler = nullptr;
        try {
            QtHandlerScope silent(captureHandler, faults);
            StderrCapture capture(path, faults);
            insideHandler = currentHandler();
            throw std::runtime_error("intentional exception of the stderr unwind control");
        } catch (const std::runtime_error&) {
            caught = true;
        }
        check(caught && insideHandler == captureHandler, "stderr unwind: the exception was thrown with the handler replaced and was caught outside");
        check(currentHandler() == outer, "stderr unwind: the ORIGINAL Qt handler is back after the exception");
        check(faults.items.empty(), "stderr unwind: unwinding produced no cleanup fault");
        absorbCleanupFaults(faults, "stderr unwind");
        probeStderr("unwind restored");
        check(!readAll(path).contains("unwind restored"), "stderr unwind: descriptor 2 is back (the probe did not land in the capture file)");
    }

    // 3. a PROVOKED restore failure (test-only seam): exactly one local fault, repeated finish/destructor add none, descriptor 2 is put back anyway
    {
        const QString path = directory.path() + QStringLiteral("/failure.txt");
        int primaryCalls = 0;
        bool active = false;
        {
            QtHandlerScope silent(captureHandler, faults);
            StderrCapture capture(path, faults, [&primaryCalls](int, int) {
                ++primaryCalls;
                return -1;   // the primary restore "fails"; nothing was restored by it
            });
            active = capture.active();
            capture.finish();
            capture.finish();   // idempotent
        }   // the destructor finishes a third time
        check(active, "stderr failure: the capture was active before the provoked failure");
        check(primaryCalls == 1, "stderr failure: the primary restore ran exactly once (repeated finish/destructor did nothing)");
        check(faults.items.size() == 1 && faults.items.front() == "stderr capture: restoring descriptor 2 failed", "stderr failure: exactly ONE local fault was recorded, the primary restore failure (got " + std::to_string(faults.items.size()) + ")");
        faults.items.clear();   // EXPECTED fault: consumed here, it never reaches the group's aggregate
        check(currentHandler() == outer, "stderr failure: the Qt handler is back");
        probeStderr("failure path restored");
        check(!readAll(path).contains("failure path restored"), "stderr failure: the fallback put descriptor 2 back (the probe did not land in the capture file)");
    }
    absorbCleanupFaults(faults, "stderr end");
#else
    check(true, "stderr: not a Windows build, skipped");
#endif
}

// ---- follow-up R1: admission - a lock that precedes the window ---------------------------------------------------------------

void admissionTests()
{
    {
        Rig rig;   // a clean start: an EMPTY audit has exit code 10 and must still be admitted
        check(!rig.audit->inputMustBeLocked(), "admission: a clean start is admitted");
        check(rig.audit->exitCode() == 10 && !rig.audit->locked() && rig.lockCalls == 0, "admission: ... although its exit code is 10: the code is never the admission test");
        rig.teardown("admission clean");
    }
    {
        Rig rig(4, true);   // with a mailbox that holds nothing
        check(!rig.audit->inputMustBeLocked(), "admission: a clean start with a bound mailbox (count 0) is admitted");
        rig.teardown("admission clean mailbox");
    }
    {
        // the run-start write fails: the hook ran with no window to disable, so only the query carries the lock to the host
        MemorySink sink;
        sink.failFrom = 1;
        Catalog catalog;
        ControllablePort port;
        PCC ctrl(port, catalog.service, PCC::TestOptions {}, nullptr);
        int hookCalls = 0;
        v16::AuditOptions options;
        options.runId = QStringLiteral("RUN-TEST");
        options.clock = fixedClock;
        options.lockHook = [&hookCalls] { ++hookCalls; };
        v16::RunAudit audit(ctrl, sink, std::move(options));
        check(audit.inputMustBeLocked() && audit.writerFailed() && hookCalls == 1, "admission: a failed run-start write forbids admission (the hook alone had nothing to disable)");
        check(audit.exitCode() == 12, "admission: ... with the non-zero code 12 for the host to return");
        audit.finalize(QStringLiteral("host-failure"));
    }
    {
        // a fault BEFORE the audit exists (for instance while the bridge was built)
        Rig rig(4, true);
        rig.audit.reset();
        rig.mailbox->raise();
        rig.makeAudit(4);
        check(rig.audit->inputMustBeLocked() && rig.audit->exitCode() == 13, "admission: a fault that came before the audit forbids admission (code 13)");
        rig.teardown("admission fault before audit");
    }
    {
        // a fault AFTER the audit exists, with the queued kick not yet run (the synchronous QML load case): no pump here
        Rig rig(4, true);
        v16::QtMessageFaultGuard guard(rig.mailbox);
        std::thread worker([] { qWarning("V16-ADMISSION-MARKER-3b52"); });
        worker.join();
        check(rig.audit->stopCodes().isEmpty() && rig.lockCalls == 0, "admission: the queued kick has NOT run (no event loop was entered)");
        check(rig.audit->inputMustBeLocked(), "admission: the decision nevertheless sees the fault");
        check(processUntil([&] { return rig.audit->stopCodes().contains(QStringLiteral("qt.warning")); }) && rig.lockCalls == 1, "admission: later the kick arrives, records the stop and runs the hook once");
        rig.teardown("admission fault after audit");
    }
    {
        Rig rig;
        rig.audit->stop(QStringLiteral("window.missing"));
        check(rig.audit->inputMustBeLocked(), "admission: a host stop forbids admission");
        rig.teardown("admission stop");
    }
    {
        Rig rig;
        for (int i = 0; i < 4; ++i) rig.checkAndWait();
        check(rig.audit->inputMustBeLocked() && rig.audit->exitCode() == 0, "admission: the limit locks (and a complete audit is still exit code 0)");
        rig.teardown("admission limit");
    }
}

// ---- follow-up R2: one run-end, after the engine's teardown, consistent with a late fault -------------------------------------

void finalizationBoundaryTests()
{
    Rig rig(4, true);
    rig.answerWithModels();
    v16::QtMessageFaultGuard guard(rig.mailbox);
    for (int i = 0; i < 4; ++i) rig.checkAndWait();
    check(rig.audit->exitCode() == 0 && rig.audit->stopCodes().isEmpty(), "boundary: four matching reports, nothing else yet");
    // the "engine teardown" warning: another thread, joined, and NO pump
    std::thread worker([] { qWarning("V16-TEARDOWN-MARKER-91c4d8"); });
    worker.join();
    check(rig.audit->stopCodes().isEmpty(), "boundary: the queued kick has not run (no event loop)");
    check(rig.audit->finalize(QStringLiteral("closed")) == 13, "boundary: finalize accounts the mailbox itself and returns 13");

    const QStringList kinds = rig.sink.kinds();
    check(kinds.count(QStringLiteral("run-end")) == 1 && kinds.last() == QStringLiteral("run-end"), "boundary: exactly one run-end and it is the LAST record");
    const std::vector<QJsonObject> stops = rig.sink.ofKind(QStringLiteral("stop"));
    check(stops.size() == 1 && stops.front().value(QStringLiteral("code")).toString() == QStringLiteral("qt.warning") && stops.front().value(QStringLiteral("qtWarnings")).toInt() == 1,
        "boundary: ONE fixed stop qt.warning with the count 1 was written");
    check(kinds.indexOf(QStringLiteral("stop")) >= 0 && kinds.indexOf(QStringLiteral("stop")) < kinds.indexOf(QStringLiteral("run-end")), "boundary: the stop precedes run-end");
    const QJsonObject end = rig.sink.ofKind(QStringLiteral("run-end")).front();
    check(!end.value(QStringLiteral("complete")).toBool() && end.value(QStringLiteral("exitCode")).toInt() == 13 && end.value(QStringLiteral("qtWarnings")).toInt() == 1
            && end.value(QStringLiteral("stopCodes")).toArray() == QJsonArray {QStringLiteral("qt.warning")} && end.value(QStringLiteral("acceptedIds")).toInt() == 4
            && end.value(QStringLiteral("reportsMatched")).toInt() == 4,
        "boundary: the run-end itself says complete=false, exit 13, 1 warning, stop codes [qt.warning] (not a successful total)");
    check(!rig.sink.anyLineContains("V16-TEARDOWN-MARKER"), "boundary: the raw Qt message is nowhere in the evidence");

    // the leftovers: the queued kick, a second finalize, later events of every kind - nothing is appended
    const std::size_t finished = rig.sink.lines.size();
    processFor(std::chrono::milliseconds(40));
    check(rig.sink.lines.size() == finished, "boundary: the queued kick after run-end appends nothing");
    check(rig.audit->finalize(QStringLiteral("again")) == 13 && rig.sink.lines.size() == finished, "boundary: a second finalize returns the same code and appends nothing");
    rig.audit->stop(QStringLiteral("late.stop"));
    check(rig.sink.lines.size() == finished, "boundary: a late stop appends nothing");
    rig.checkAndWait();   // a fifth accepted id after the end
    emit rig.ctrl->checkFinished(77, rig.providerQ, QStringLiteral("report"));
    check(rig.sink.lines.size() == finished && rig.sink.kinds().last() == QStringLiteral("run-end"), "boundary: later controller events append nothing; run-end is still the last line");
    check(rig.audit->exitCode() == 11, "boundary: the late anomalies still change the in-memory/process result (11), not the finished JSONL");
    rig.teardown("boundary");
}

// ---- A11 lifetime ---------------------------------------------------------------------------------------------------------

void lifetimeTests()
{
    {
        // the controller dies FIRST: the audit tolerates it
        Rig rig;
        rig.checkAndWait();
        rig.observer.reset();
        rig.gate.set();
        rig.ctrl.reset();
        check(rig.audit->acceptedCount() == 1, "lifetime: the audit keeps its counts after the controller is gone");
        check(rig.audit->finalize(QStringLiteral("controller-gone")) == 10 && rig.sink.ofKind(QStringLiteral("run-end")).size() == 1, "lifetime: finalize after the controller is gone writes run-end (exit 10)");
        rig.teardown("lifetime controller first");
    }
    {
        // the audit dies FIRST without finalize: a best-effort run-end 'destroyed'
        Rig rig;
        rig.checkAndWait();
        rig.audit.reset();
        const std::vector<QJsonObject> ends = rig.sink.ofKind(QStringLiteral("run-end"));
        check(ends.size() == 1 && ends.front().value(QStringLiteral("reason")).toString() == QStringLiteral("destroyed"), "lifetime: an audit destroyed without finalize writes run-end with reason 'destroyed'");
        // the controller keeps working and emits; nothing observes any more
        rig.checkAndWait();
        check(rig.sink.ofKind(QStringLiteral("run-end")).size() == 1 && rig.sink.ofKind(QStringLiteral("terminal")).size() == 1, "lifetime: events after the audit is gone write nothing");
        rig.teardown("lifetime audit first");
    }
    {
        // the order the host uses: engine-equivalent first, audit, then the controller (bridge)
        Rig rig;
        for (int i = 0; i < 4; ++i) rig.checkAndWait();
        rig.audit->finalize(QStringLiteral("closed"));
        rig.audit.reset();
        rig.observer.reset();
        rig.ctrl.reset();
        check(rig.sink.ofKind(QStringLiteral("run-end")).size() == 1, "lifetime: the host order leaves exactly one run-end");
        rig.teardown("lifetime host order");
    }
}

// ---- A12 the file sink -----------------------------------------------------------------------------------------------------

void fileSinkTests()
{
    QTemporaryDir directory(QDir::tempPath() + QStringLiteral("/v16-audit-XXXXXX"));
    check(directory.isValid(), "file sink: the temporary test directory exists");
    if (!directory.isValid()) return;
    const QString path = directory.path() + QStringLiteral("/evidence.jsonl");
    QString code;
    std::unique_ptr<v16::FileEvidenceSink> sink = v16::FileEvidenceSink::create(path, &code);
    check(sink != nullptr && code.isEmpty() && QFileInfo(path).isFile(), "file sink: the file is created");
    if (!sink) return;
    check(sink->append("{\"a\":1}\n") && sink->append("{\"b\":2}\n"), "file sink: two lines are appended");
    // FLUSHED per line: a second reader sees the bytes while the sink is still open
    QFile reader(path);
    check(reader.open(QIODevice::ReadOnly) && reader.readAll() == QByteArray("{\"a\":1}\n{\"b\":2}\n"), "file sink: every line is flushed at once (read back through another handle)");
    reader.close();
    // exclusive: a second sink on the same path is refused and the content is untouched
    QString secondCode;
    std::unique_ptr<v16::FileEvidenceSink> second = v16::FileEvidenceSink::create(path, &secondCode);
    check(second == nullptr && secondCode == QStringLiteral("evidence.open_failed"), "file sink: an existing file is never overwritten: " + str(secondCode));
    QFile again(path);
    check(again.open(QIODevice::ReadOnly) && again.readAll() == QByteArray("{\"a\":1}\n{\"b\":2}\n"), "file sink: the refused create left the content unchanged");
    again.close();
    QString missingCode;
    check(v16::FileEvidenceSink::create(directory.path() + QStringLiteral("/no-such-dir/e.jsonl"), &missingCode) == nullptr && missingCode == QStringLiteral("evidence.open_failed"), "file sink: a missing directory is refused");

    // the audit over the real file sink: lines are valid, ordered and complete
    Catalog catalog;
    ControllablePort port;
    PCC ctrl(port, catalog.service, PCC::TestOptions {}, nullptr);
    QString auditCode;
    std::unique_ptr<v16::FileEvidenceSink> auditSink = v16::FileEvidenceSink::create(directory.path() + QStringLiteral("/audit.jsonl"), &auditCode);
    check(auditSink != nullptr, "file sink: the audit file is created");
    if (!auditSink) return;
    v16::AuditOptions options;
    options.runId = QStringLiteral("RUN-FILE");
    options.clock = fixedClock;
    {
        v16::RunAudit audit(ctrl, *auditSink, std::move(options));
        audit.finalize(QStringLiteral("closed"));
    }
    QFile written(directory.path() + QStringLiteral("/audit.jsonl"));
    check(written.open(QIODevice::ReadOnly), "file sink: the audit file can be read back");
    const QList<QByteArray> lines = written.readAll().split('\n');
    check(lines.size() == 3 && lines[2].isEmpty(), "file sink: two lines (run-start, run-end) and a final newline");
    check(QJsonDocument::fromJson(lines[0]).object().value(QStringLiteral("kind")).toString() == QStringLiteral("run-start")
            && QJsonDocument::fromJson(lines[1]).object().value(QStringLiteral("kind")).toString() == QStringLiteral("run-end"),
        "file sink: the file holds run-start then run-end");
}

} // namespace

// ---- L1-7k (design sections 136 and 137.4): the host-local clipboard-retry DIAGNOSTIC -----------------------------------------------------------
//
// Expected values are literals (the table, the counts 1/2/200/201, the exit codes), never the classifier's own output reused as an oracle. The exact
// message is emitted through QMessageLogger with a CONTROLLED category - no QClipboard and no OS clipboard is touched, qFatal is never called (the
// Fatal row is checked by the pure function only). The expected messages go to a LOCAL previous-handler receiver (atomics) and their stderr echo is
// captured into a file, so they are not part of the group's aggregate faults; the checks run after the capture is finished.

namespace {

constexpr const char* kRetryText = "Retrying to obtain clipboard.";
constexpr const char* kUnableText = "Unable to obtain clipboard.";

std::atomic<int> g_previousTotal {0};
std::atomic<int> g_previousExact {0};

/// The thread-safe previous-handler receiver of this section (two worker threads write to it at the same time).
void countingHandler(QtMsgType, const QMessageLogContext&, const QString& message)
{
    g_previousTotal.fetch_add(1);
    if (message == QLatin1String(kRetryText)) g_previousExact.fetch_add(1);
}

void resetReceiver()
{
    g_previousTotal.store(0);
    g_previousExact.store(0);
}

void emitMessage(QtMsgType type, const char* category, const char* text)
{
    QMessageLogger logger("qwindowsclipboard.cpp", 90, "controlled", category);
    switch (type) {
    case QtWarningMsg: logger.warning("%s", text); break;
    case QtCriticalMsg: logger.critical("%s", text); break;
    case QtInfoMsg: logger.info("%s", text); break;
    default: logger.debug("%s", text); break;   // never QtFatalMsg: a fatal message would abort the test process
    }
}

void emitRetry() { emitMessage(QtWarningMsg, "qt.qpa.mime", kRetryText); }

QJsonObject lastOfKind(const Rig& rig, const QString& kind)
{
    const std::vector<QJsonObject> all = rig.sink.ofKind(kind);
    return all.empty() ? QJsonObject() : all.back();
}

int diagnosticOf(const QJsonObject& record)
{
    return record.value(QStringLiteral("qtDiagnostics")).toObject().value(QStringLiteral("clipboardRetry")).toInt(-1);
}

// ---- 1. the literal classifier table ---------------------------------------------------------------------------------------------

void classifierTableTests()
{
    using v16::QtMessageClass;
    const QString exact = QString::fromLatin1(kRetryText);
    struct Row {
        QtMsgType type;
        const char* category;
        QString text;
        QtMessageClass expected;
        const char* label;
    };
    const QtMessageClass diagnostic = QtMessageClass::ClipboardRetryDiagnostic;
    const QtMessageClass stop = QtMessageClass::StopClass;
    const QtMessageClass ordinary = QtMessageClass::OrdinaryLog;
    const std::vector<Row> table {
        {QtWarningMsg, "qt.qpa.mime", exact, diagnostic, "exact warning/category/text"},
        {QtWarningMsg, nullptr, exact, stop, "null category"},
        {QtWarningMsg, "", exact, stop, "empty category"},
        {QtWarningMsg, "default", exact, stop, "default category"},
        {QtWarningMsg, "qt.qpa.xyz", exact, stop, "another category"},
        {QtWarningMsg, "qt.qpa.mime.extra", exact, stop, "category with a suffix"},
        {QtWarningMsg, "qt.qpa", exact, stop, "category that is only a prefix"},
        {QtWarningMsg, "Qt.Qpa.Mime", exact, stop, "category in another case"},
        {QtWarningMsg, "qt.qpa.mime", QString::fromLatin1(kUnableText), stop, "Unable to obtain clipboard."},
        {QtWarningMsg, "qt.qpa.mime", QStringLiteral("Retrying to obtain clipboard"), stop, "no final dot"},
        {QtWarningMsg, "qt.qpa.mime", QStringLiteral(" ") + exact, stop, "leading space"},
        {QtWarningMsg, "qt.qpa.mime", exact + QStringLiteral(" "), stop, "trailing space"},
        {QtWarningMsg, "qt.qpa.mime", exact + QStringLiteral("\n"), stop, "trailing newline"},
        {QtWarningMsg, "qt.qpa.mime", QStringLiteral("x") + exact, stop, "prefix"},
        {QtWarningMsg, "qt.qpa.mime", exact + QStringLiteral("x"), stop, "suffix"},
        {QtWarningMsg, "qt.qpa.mime", QStringLiteral("retrying to obtain clipboard."), stop, "lower case"},
        {QtWarningMsg, "qt.qpa.mime", QStringLiteral("RETRYING TO OBTAIN CLIPBOARD."), stop, "upper case"},
        {QtWarningMsg, "qt.qpa.mime", QString(), stop, "empty text"},
        {QtWarningMsg, "qt.qpa.mime", exact + QChar(0), stop, "exact text plus a NUL"},
        {QtWarningMsg, "qt.qpa.mime", exact + QChar(0) + QStringLiteral("tail"), stop, "exact text, NUL, tail"},
        {QtWarningMsg, "qt.qpa.mime", QStringLiteral("Retrying to obtain") + QChar(0) + QStringLiteral(" clipboard."), stop, "NUL inside the text"},
        {QtWarningMsg, "qt.qpa.mime", QStringLiteral("some other warning"), stop, "another warning"},
        {QtCriticalMsg, "qt.qpa.mime", exact, stop, "critical with the exact text"},
        {QtFatalMsg, "qt.qpa.mime", exact, stop, "fatal with the exact text (pure function only)"},
        {QtCriticalMsg, "default", QStringLiteral("a critical"), stop, "another critical"},
        {QtFatalMsg, "default", QStringLiteral("a fatal"), stop, "another fatal (pure function only)"},
        {QtDebugMsg, "qt.qpa.mime", exact, ordinary, "debug with the exact text"},
        {QtInfoMsg, "qt.qpa.mime", exact, ordinary, "info with the exact text"},
        {QtDebugMsg, "default", QStringLiteral("a debug line"), ordinary, "debug line"},
        {QtInfoMsg, nullptr, QStringLiteral("an info line"), ordinary, "info line with a null category"},
    };
    for (const Row& row : table) {
        check(v16::classifyQtMessage(row.type, row.category, row.text) == row.expected, std::string("classifier: ") + row.label);
    }
}

#if defined(_WIN32)

struct CapturedText {
    bool active = false;
    QByteArray text;
};

/// Runs `body` with descriptor 2 redirected into a file; `body` must not call check(). Returns what was written to stderr meanwhile.
template <typename Body>
CapturedText captureStderr(const QString& path, CleanupFaults& faults, Body&& body)
{
    CapturedText out;
    {
        StderrCapture capture(path, faults);
        out.active = capture.active();
        body();
        capture.finish();
    }
    out.text = readAll(path);
    return out;
}

// ---- 2. the real guard / mailbox / audit / evidence -------------------------------------------------------------------------------

void diagnosticFlowTests(const QString& directory, CleanupFaults& faults)
{
    // 2a. one exact retry: counted, recorded once, never a stop; echo and previous handler still get the message; a complete audit stays exit 0
    {
        resetReceiver();
        Rig rig(4, true);
        rig.answerWithModels();
        {
            QtHandlerScope scope(countingHandler, faults);
            v16::QtMessageFaultGuard guard(rig.mailbox);
            const CapturedText first = captureStderr(directory + QStringLiteral("/diag-1.txt"), faults, [] { emitRetry(); });
            check(first.active, "diag: descriptor 2 could be redirected");
            check(rig.mailbox->count() == 0 && rig.mailbox->diagnosticCount() == 1, "diag: the stop-class counter stayed 0 and the diagnostic counter is 1");
            check(!rig.audit->inputMustBeLocked() && rig.audit->exitCode() == 10, "diag: before the queued kick the input is NOT locked and the empty audit is still exit 10");
            check(first.text.count("Retrying to obtain clipboard.") == 1, "diag: the guard still echoed the message to stderr exactly once: '" + first.text.toStdString() + "'");
            check(g_previousTotal.load() == 1 && g_previousExact.load() == 1, "diag: the previous handler received the message (not swallowed)");
            check(processUntil([&] { return rig.sink.ofKind(QStringLiteral("diagnostic")).size() == 1; }), "diag: the owner thread wrote the diagnostic record");
            check(rig.audit->stopCodes().isEmpty() && rig.lockCalls == 0 && !rig.audit->locked(), "diag: no stop, no lock hook call, not locked");
            check(!rig.audit->inputMustBeLocked(), "diag: the input is still admitted after the kick");
            check(rig.sink.kinds() == QStringList({QStringLiteral("run-start"), QStringLiteral("diagnostic")}), "diag: the evidence so far is run-start, diagnostic");
            const QJsonObject record = lastOfKind(rig, QStringLiteral("diagnostic"));
            check(record.value(QStringLiteral("code")).toString() == QStringLiteral("qt.clipboard_retry") && diagnosticOf(record) == 1
                    && record.value(QStringLiteral("qtWarnings")).toInt(-1) == 0,
                "diag: the record carries the fixed code, qtDiagnostics.clipboardRetry=1 and qtWarnings=0");

            // a second retry only moves the counter: still ONE record
            const std::size_t lines = rig.sink.lines.size();
            const CapturedText second = captureStderr(directory + QStringLiteral("/diag-2.txt"), faults, [] { emitRetry(); });
            processFor(std::chrono::milliseconds(40));
            check(second.text.count("Retrying to obtain clipboard.") == 1 && g_previousExact.load() == 2, "diag: the second message was echoed and forwarded as well");
            check(rig.sink.lines.size() == lines && rig.sink.ofKind(QStringLiteral("diagnostic")).size() == 1, "diag: a second retry appends no new record (one first record, then the counter)");
            check(rig.audit->diagnosticCount() == 2 && rig.mailbox->count() == 0, "diag: the audit counts 2 diagnostics and still 0 stop-class messages");

            for (int i = 0; i < 4; ++i) rig.checkAndWait();
            check(rig.audit->finalize(QStringLiteral("closed")) == 0, "diag: a complete audit with diagnostics finalizes with exit 0");
            const QJsonObject end = lastOfKind(rig, QStringLiteral("run-end"));
            check(end.value(QStringLiteral("complete")).toBool() && end.value(QStringLiteral("exitCode")).toInt(-1) == 0 && diagnosticOf(end) == 2
                    && end.value(QStringLiteral("qtWarnings")).toInt(-1) == 0 && end.value(QStringLiteral("stopCodes")).toArray().isEmpty(),
                "diag: run-end says complete, exit 0, qtDiagnostics.clipboardRetry=2, qtWarnings=0, no stop codes");
            check(rig.sink.kinds().count(QStringLiteral("stop")) == 0 && rig.sink.kinds().last() == QStringLiteral("run-end"), "diag: no stop record at all, run-end last");
            check(!rig.sink.anyLineContains("Retrying to obtain") && !rig.sink.anyLineContains("clipboard."), "diag: the raw Qt text is nowhere in the evidence");

            // late: after run-end only the counters move; nothing is written and no exit code is raised from a diagnostic
            const std::size_t finished = rig.sink.lines.size();
            const CapturedText late = captureStderr(directory + QStringLiteral("/diag-3.txt"), faults, [] { emitRetry(); });
            processFor(std::chrono::milliseconds(40));
            check(late.text.count("Retrying to obtain clipboard.") == 1, "diag late: the message after run-end is still echoed");
            check(rig.sink.lines.size() == finished && rig.sink.kinds().last() == QStringLiteral("run-end"), "diag late: nothing was appended after run-end");
            check(rig.audit->exitCode() == 0 && rig.audit->diagnosticCount() == 3 && rig.mailbox->diagnosticCount() == 3, "diag late: the counters moved to 3, the exit code stays 0");
            check(rig.audit->finalize(QStringLiteral("again")) == 0 && rig.sink.lines.size() == finished, "diag late: a second finalize returns 0 and appends nothing");
            // a direct stop-class raise is still a stop and does not touch the diagnostic counter
            rig.mailbox->raise();
            processFor(std::chrono::milliseconds(40));
            check(rig.audit->exitCode() == 13 && rig.mailbox->diagnosticCount() == 3 && rig.sink.lines.size() == finished,
                "diag late: a later direct stop-class raise gives 13 dynamically, leaves the diagnostics at 3 and appends nothing");
        }
        rig.teardown("diag flow");
        absorbCleanupFaults(faults, "diag flow");
    }

    // 2b. another warning after a retry is a stop; Unable after a retry is a stop; Critical with the exact text is a stop
    struct StopCase {
        const char* label;
        QtMsgType type;
        const char* category;
        const char* text;
    };
    const StopCase cases[] = {
        {"another warning", QtWarningMsg, "default", "V16-OTHER-WARNING-MARKER-5d21"},
        {"Unable to obtain clipboard.", QtWarningMsg, "qt.qpa.mime", kUnableText},
        {"critical with the exact text", QtCriticalMsg, "qt.qpa.mime", kRetryText},
        {"warning with the exact text in another category", QtWarningMsg, "qt.qpa.other", kRetryText},
    };
    int caseIndex = 0;
    for (const StopCase& stopCase : cases) {
        resetReceiver();
        Rig rig(4, true);
        QtHandlerScope scope(countingHandler, faults);
        v16::QtMessageFaultGuard guard(rig.mailbox);
        const CapturedText captured = captureStderr(directory + QStringLiteral("/stop-%1.txt").arg(++caseIndex), faults, [&] {
            emitRetry();
            emitMessage(stopCase.type, stopCase.category, stopCase.text);
        });
        const std::string label = std::string("diag stop (") + stopCase.label + "): ";
        check(captured.active && g_previousTotal.load() == 2, label + "both messages reached the previous handler");
        check(rig.mailbox->diagnosticCount() == 1 && rig.mailbox->count() == 1, label + "one diagnostic and ONE stop-class message were counted");
        check(rig.audit->inputMustBeLocked(), label + "the decision sees the stop-class fault before the kick");
        check(processUntil([&] { return rig.audit->stopCodes().contains(QStringLiteral("qt.warning")); }) && rig.lockCalls == 1, label + "the kick recorded the stop qt.warning and ran the hook once");
        check(rig.audit->finalize(QStringLiteral("closed")) == 13, label + "finalize returns 13");
        const QJsonObject end = lastOfKind(rig, QStringLiteral("run-end"));
        check(end.value(QStringLiteral("qtWarnings")).toInt(-1) == 1 && diagnosticOf(end) == 1 && !end.value(QStringLiteral("complete")).toBool(),
            label + "run-end: qtWarnings=1 (the retry was never subtracted from or added to it), qtDiagnostics=1, not complete");
        check(rig.sink.ofKind(QStringLiteral("stop")).size() == 1 && rig.sink.ofKind(QStringLiteral("diagnostic")).size() == 1, label + "one stop record and one diagnostic record");
        rig.teardown("diag stop");
        absorbCleanupFaults(faults, "diag stop");
    }
}

/// Two worker threads write exact retries while a third message (a stop-class warning) comes from the owner thread.
void diagnosticThreadTests(const QString& directory, CleanupFaults& faults)
{
    constexpr int kPerThread = 100;
    resetReceiver();
    Rig rig(4, true);
    QtHandlerScope scope(countingHandler, faults);
    v16::QtMessageFaultGuard guard(rig.mailbox);
    bool pumped = false;
    const CapturedText captured = captureStderr(directory + QStringLiteral("/threads.txt"), faults, [&] {
        {
            std::jthread first([] { for (int i = 0; i < kPerThread; ++i) emitRetry(); });
            std::jthread second([] { for (int i = 0; i < kPerThread; ++i) emitRetry(); });
            emitMessage(QtWarningMsg, "default", "V16-THREAD-OTHER-WARNING-marker-77");
        }   // both workers are joined here, before anything is read or torn down
        pumped = processUntil([&] { return rig.audit->stopCodes().contains(QStringLiteral("qt.warning")); });
    });
    check(captured.active && pumped, "threads: the workers finished and the owner served the kick");
    check(rig.mailbox->diagnosticCount() == 2 * kPerThread, "threads: exactly 2N diagnostics (200) after the join");
    check(rig.mailbox->count() == 1 && rig.audit->stopCodes() == QStringList {QStringLiteral("qt.warning")}, "threads: exactly one stop-class message and exactly one stop");
    check(g_previousTotal.load() == 2 * kPerThread + 1 && g_previousExact.load() == 2 * kPerThread, "threads: the previous handler received all 201 messages (200 exact), none swallowed");
    check(captured.text.count("Retrying to obtain clipboard.") == 2 * kPerThread, "threads: all 200 retries were echoed to stderr");
    check(rig.audit->finalize(QStringLiteral("closed")) == 13, "threads: exit 13");
    const QJsonObject end = lastOfKind(rig, QStringLiteral("run-end"));
    check(end.value(QStringLiteral("qtWarnings")).toInt(-1) == 1 && diagnosticOf(end) == 2 * kPerThread, "threads: run-end qtWarnings=1 and qtDiagnostics.clipboardRetry=200");
    check(rig.sink.ofKind(QStringLiteral("diagnostic")).size() == 1 && rig.sink.ofKind(QStringLiteral("stop")).size() == 1 && rig.sink.kinds().last() == QStringLiteral("run-end"),
        "threads: ONE diagnostic record, ONE stop record, run-end last");
    rig.teardown("diag threads");
    absorbCleanupFaults(faults, "diag threads");
}

// ---- 3. before the audit, before the kick, before finalize; the writer ---------------------------------------------------------------

void diagnosticOrderingTests(CleanupFaults& faults)
{
    {
        // diagnostics that came BEFORE the audit existed: counted after bind, record written, never locked
        auto mailbox = std::make_shared<v16::FaultMailbox>();
        mailbox->raiseDiagnostic();
        mailbox->raiseDiagnostic();
        Rig rig(4, true, {}, mailbox);
        rig.answerWithModels();
        check(!rig.audit->inputMustBeLocked() && rig.audit->stopCodes().isEmpty() && rig.lockCalls == 0, "order before: a diagnostic before the audit does not lock");
        check(rig.sink.kinds() == QStringList({QStringLiteral("run-start"), QStringLiteral("diagnostic")}) && diagnosticOf(lastOfKind(rig, QStringLiteral("diagnostic"))) == 2,
            "order before: run-start, then ONE diagnostic record that already counts both");
        for (int i = 0; i < 4; ++i) rig.checkAndWait();
        check(rig.audit->finalize(QStringLiteral("closed")) == 0 && diagnosticOf(lastOfKind(rig, QStringLiteral("run-end"))) == 2, "order before: a complete audit is exit 0 with qtDiagnostics=2");
        rig.teardown("diag before audit");
    }
    {
        // raised, the queued kick has NOT run, finalize collects it synchronously: the record precedes run-end
        Rig rig(4, true);
        rig.mailbox->raiseDiagnostic();
        check(rig.sink.kinds() == QStringList {QStringLiteral("run-start")} && !rig.audit->inputMustBeLocked(), "order kick: before the kick nothing was written and the input is admitted");
        check(rig.audit->finalize(QStringLiteral("closed")) == 10, "order kick: an empty audit finalizes with exit 10 (a diagnostic does not change it)");
        check(rig.sink.kinds() == QStringList({QStringLiteral("run-start"), QStringLiteral("diagnostic"), QStringLiteral("run-end")}), "order kick: run-start, diagnostic, run-end - the diagnostic precedes the ONE run-end");
        check(diagnosticOf(lastOfKind(rig, QStringLiteral("run-end"))) == 1, "order kick: run-end counts the diagnostic");
        const std::size_t lines = rig.sink.lines.size();
        processFor(std::chrono::milliseconds(40));   // the queued kick runs after run-end
        check(rig.sink.lines.size() == lines, "order kick: the late queued kick appends nothing");
        rig.teardown("diag kick");
    }
    {
        // an early close after ONE matching report stays exit 10 although a diagnostic exists
        Rig rig(4, true);
        rig.answerWithModels();
        rig.checkAndWait();
        rig.mailbox->raiseDiagnostic();
        check(rig.audit->finalize(QStringLiteral("closed")) == 10 && rig.audit->reportsMatched() == 1, "order early: one matching report and a diagnostic: exit 10");
        const QJsonObject end = lastOfKind(rig, QStringLiteral("run-end"));
        check(!end.value(QStringLiteral("complete")).toBool() && end.value(QStringLiteral("exitCode")).toInt(-1) == 10 && diagnosticOf(end) == 1, "order early: run-end is not complete, exit 10, qtDiagnostics=1");
        rig.teardown("diag early");
    }
    {
        // a rejecting writer on the diagnostic record is the ordinary writer failure (lock, exit 12), not a reason to ignore the loss
        Rig rig(4, true);
        rig.sink.failFrom = rig.sink.attempts + 1;
        rig.mailbox->raiseDiagnostic();
        check(processUntil([&] { return rig.audit->writerFailed(); }), "writer reject: the failed diagnostic write was noticed on the owner thread");
        check(rig.audit->stopCodes().contains(QStringLiteral("writer.failure")) && rig.lockCalls == 1 && rig.audit->locked() && rig.audit->exitCode() == 12,
            "writer reject: writer.failure, the hook ran once, locked, exit 12");
        check(rig.sink.ofKind(QStringLiteral("diagnostic")).empty(), "writer reject: no diagnostic record exists");
        const std::size_t lines = rig.sink.lines.size();
        rig.audit->finalize(QStringLiteral("closed"));
        check(rig.sink.lines.size() == lines, "writer reject: nothing is written after the failed writer (no run-end either)");
        rig.teardown("diag writer reject");
    }
    {
        Rig rig(4, true);
        rig.sink.throwAt = rig.sink.attempts + 1;
        rig.mailbox->raiseDiagnostic();
        check(processUntil([&] { return rig.audit->writerFailed(); }), "writer throw: the throwing diagnostic write was noticed");
        check(rig.audit->stopCodes().contains(QStringLiteral("writer.failure")) && rig.lockCalls == 1 && rig.audit->exitCode() == 12, "writer throw: writer.failure, hook once, exit 12");
        rig.teardown("diag writer throw");
    }
    absorbCleanupFaults(faults, "diag ordering");
}

void diagnosticTests()
{
    QTemporaryDir directory(QDir::tempPath() + QStringLiteral("/v16-diag-XXXXXX"));
    check(directory.isValid(), "diag: the temporary test directory exists");
    if (!directory.isValid()) return;
    CleanupFaults faults;
    diagnosticFlowTests(directory.path(), faults);
    diagnosticThreadTests(directory.path(), faults);
    diagnosticOrderingTests(faults);
    absorbCleanupFaults(faults, "diag end");   // every scope of this section is gone: late cleanup faults reach the aggregate
}

#endif // _WIN32

} // namespace

namespace v16tests {

void runAuditTests()
{
    completeAudit();
    overLimit();
    immediateSpawnFailure();
    liveIntent();
    largestId();
    admissionRefusal();
    cancelledRequest();
    supersededRequest();
    fourthRunningLocksBeforeTerminal();
    repeatedNotifications();
    artificialEvents();
    incompleteAndStop();
    writerFailure();
    messageGuardTests();
    mailboxAndAudit();
    stderrEchoTests();
    admissionTests();
    finalizationBoundaryTests();
    lifetimeTests();
    fileSinkTests();
    classifierTableTests();
#if defined(_WIN32)
    diagnosticTests();
#endif
}

int auditChecks() { return g_checks; }
int auditFailures() { return g_failures; }
int auditFaults() { return g_faults; }

} // namespace v16tests
