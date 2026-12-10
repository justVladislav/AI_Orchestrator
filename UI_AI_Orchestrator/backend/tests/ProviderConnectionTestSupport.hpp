#pragma once

// L1-5c test support for ProviderConnectionController (headless: QCoreApplication and the event loop only; no QML, no GUI scene, no
// QtTest). It reuses the accepted core fakes UNCHANGED from the core test directory (Latch/WaitResult/FaultLog, the controllable
// discovery port, ManualPost's reject/throw/inline modes, the real catalog service over in-memory repositories).
//
//  - check():      counts a check; a failure prints its label and is counted (never aborts).
//  - processUntil: a bounded event-loop wait; the 1 ms pause is a polling interval, never a proof of ordering.
//  - Recorder:     records every signal of the controller on the OWNER thread, with the busy value read at each state/finished signal.
//  - Fixture:      fake port + real catalog + controller + recorder; a final audit AFTER the controller (and its worker) is gone moves
//                  every recorded fixture fault (a latch/Post budget that ran out) into the process-wide aggregate that main() counts.
//  - defaultMap:   the literal expected QVariantMap of a view with every key present.

#include "ConnectionCheckTestSupport.hpp"

#include <ai/ui/ProviderConnectionController.hpp>
#include <ai/ui/ProviderConnectionView.hpp>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QThread>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>

#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace pct {

using namespace ai::testing::cc;
using PCC = ::ProviderConnectionController;

inline int checks = 0;
inline int failures = 0;

inline void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

inline QString q(const std::string& text)
{
    return QString::fromStdString(text);
}

inline std::string str(const QString& text)
{
    return text.toStdString();
}

inline bool onOwnerThread()
{
    return QThread::currentThread() == QCoreApplication::instance()->thread();
}

/// Runs the event loop (bounded) until `done()` or the deadline. false on timeout.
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

/// Processes events for `span` (bounded, unconditional): used where NOTHING is expected to happen.
inline void processFor(std::chrono::milliseconds span)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < span.count()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
}

// ---- recorder ------------------------------------------------------------------------------------------------------------

class Recorder : public QObject {
public:
    explicit Recorder(PCC* controller)
        : controller_(controller)
    {
        connect(controller, &PCC::checkFinished, this, [this](quint64 id, const QString& provider, const QString& terminal) {
            noteThread();
            log.push_back("F:" + std::to_string(id) + ":" + str(provider) + ":" + str(terminal));
            busyAtFinish.push_back(controller_ ? controller_->busy() : false);
        });
        connect(controller, &PCC::checkRefused, this, [this](const QString& provider, const QString& code) {
            noteThread();
            log.push_back("X:" + str(provider) + ":" + str(code));
        });
        connect(controller, &PCC::viewChanged, this, [this](const QString& provider) {
            noteThread();
            log.push_back("V:" + str(provider));
        });
        connect(controller, &PCC::stateChanged, this, [this]() {
            noteThread();
            log.push_back("S");
            busyAtState.push_back(controller_ ? controller_->busy() : false);
        });
        connect(controller, &PCC::providerChanged, this, [this]() {
            noteThread();
            log.push_back("P");
        });
    }

    std::vector<std::string> log;
    std::vector<bool> busyAtFinish;
    std::vector<bool> busyAtState;
    bool allOnOwnerThread = true;

    [[nodiscard]] int indexOf(const std::string& entry, int from = 0) const
    {
        for (int i = from; i < static_cast<int>(log.size()); ++i) {
            if (log[static_cast<std::size_t>(i)] == entry) return i;
        }
        return -1;
    }
    [[nodiscard]] int countWithPrefix(const std::string& prefix) const
    {
        int count = 0;
        for (const std::string& entry : log) {
            if (entry.compare(0, prefix.size(), prefix) == 0) ++count;
        }
        return count;
    }
    [[nodiscard]] bool logContains(const std::string& needle) const
    {
        for (const std::string& entry : log) {
            if (entry.find(needle) != std::string::npos) return true;
        }
        return false;
    }

private:
    void noteThread()
    {
        if (!onOwnerThread()) allOnOwnerThread = false;
    }
    QPointer<PCC> controller_;
};

// ---- fixture -------------------------------------------------------------------------------------------------------------

struct Fixture {
    Catalog catalog;
    ControllablePort port;
    ManualPost post;
    FaultLog faults;
    std::atomic<int> ticks {0};
    std::atomic<int> busyTicks {0};
    std::atomic<int> idleTicks {0};
    std::unique_ptr<PCC> ctrl;
    std::unique_ptr<Recorder> rec;
    bool audited = false;

    /// The PRODUCT constructor (queued Qt Post, 50 ms timer, std::jthread).
    Fixture()
    {
        post.setFaultLog(&faults);
        ctrl = std::make_unique<PCC>(port, catalog.service, nullptr);
        rec = std::make_unique<Recorder>(ctrl.get());
    }

    /// The TEST_ONLY constructor: `configure` fills the options (it may capture the fixture).
    explicit Fixture(const std::function<void(PCC::TestOptions&, Fixture&)>& configure)
    {
        post.setFaultLog(&faults);
        PCC::TestOptions options;
        options.onPumpTick = [this](bool working) {
            ++ticks;
            if (working) ++busyTicks;
            else ++idleTicks;
        };
        configure(options, *this);
        ctrl = std::make_unique<PCC>(port, catalog.service, std::move(options), nullptr);
        rec = std::make_unique<Recorder>(ctrl.get());
    }

    /// Post seam: `mode` is Reject / Throw / Inline (never Accept: that mode queues for a manual drain).
    static std::unique_ptr<Fixture> withPost(ManualPost::Mode mode, bool timer = true)
    {
        return std::make_unique<Fixture>([mode, timer](PCC::TestOptions& options, Fixture& self) {
            self.post.setMode(mode);
            options.post = [&self](std::function<void()> task) { return self.post(std::move(task)); };
            options.enableTimer = timer;
        });
    }

    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    ~Fixture() { audit("fixture teardown"); }

    WaitResult hold(Latch& latch, const std::string& name, std::chrono::milliseconds budget = kBound)
    {
        return faults.waited(latch.wait(budget), "timed out waiting for latch '" + name + "'");
    }
    WaitResult holdOrStop(Latch& latch, const std::stop_token& token, const std::string& name, std::chrono::milliseconds budget = kBound)
    {
        return faults.waited(latch.waitOrStop(token, budget), "timed out waiting for latch '" + name + "' (no release and no stop)");
    }

    /// The final audit: destroys the recorder and the controller FIRST (its worker is stopped and joined), then reports every fixture
    /// fault into the process-wide aggregate. Idempotent.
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
};

// ---- literal expected maps ----------------------------------------------------------------------------------------------

/// Every key of the view map with its default (an absent value is an explicit empty / false / 0). The numeric types are the exact
/// ones of ProviderConnectionView.cpp.
inline QVariantMap defaultMap(const QString& state = QStringLiteral("not_checked"), const QString& requestId = QStringLiteral("0"))
{
    QVariantMap refusal;
    refusal.insert(QStringLiteral("present"), false);
    refusal.insert(QStringLiteral("code"), QString());
    refusal.insert(QStringLiteral("retryable"), false);

    QVariantMap map;
    map.insert(QStringLiteral("state"), state);
    map.insert(QStringLiteral("requestId"), requestId);
    map.insert(QStringLiteral("refusal"), refusal);
    map.insert(QStringLiteral("errorCode"), QString());
    map.insert(QStringLiteral("errorText"), QString());
    map.insert(QStringLiteral("reachability"), QString());
    map.insert(QStringLiteral("verdict"), QString());
    map.insert(QStringLiteral("transportCause"), QString());
    map.insert(QStringLiteral("hasTransportCause"), false);
    map.insert(QStringLiteral("httpStatus"), int(0));
    map.insert(QStringLiteral("safeMessage"), QString());
    map.insert(QStringLiteral("listPublished"), false);
    map.insert(QStringLiteral("completenessKind"), QString());
    map.insert(QStringLiteral("completenessReason"), QString());
    map.insert(QStringLiteral("modelCount"), qulonglong(0));
    map.insert(QStringLiteral("models"), QVariantList());
    map.insert(QStringLiteral("checkedUrl"), QString());
    map.insert(QStringLiteral("hasCheckedUrl"), false);
    map.insert(QStringLiteral("redirectOrigin"), QString());
    map.insert(QStringLiteral("hasRedirectOrigin"), false);
    map.insert(QStringLiteral("requestsSubmitted"), int(0));
    map.insert(QStringLiteral("elapsedMs"), qlonglong(0));
    return map;
}

inline QVariantMap refusalMap(const QString& code, bool retryable)
{
    QVariantMap refusal;
    refusal.insert(QStringLiteral("present"), true);
    refusal.insert(QStringLiteral("code"), code);
    refusal.insert(QStringLiteral("retryable"), retryable);
    return refusal;
}

inline QVariantMap modelRow(const QString& display, const QString& ownedBy, bool hasOwnedBy)
{
    QVariantMap row;
    row.insert(QStringLiteral("display"), display);
    row.insert(QStringLiteral("ownedBy"), ownedBy);
    row.insert(QStringLiteral("hasOwnedBy"), hasOwnedBy);
    return row;
}

/// Every string of a value, joined (recursively): to prove that a sentinel appears nowhere in a map.
inline QString flatten(const QVariant& value)
{
    if (value.typeId() == QMetaType::QVariantMap) {
        QString out;
        const QVariantMap map = value.toMap();
        for (auto it = map.cbegin(); it != map.cend(); ++it) out += it.key() + QStringLiteral("=") + flatten(it.value()) + QStringLiteral(";");
        return out;
    }
    if (value.typeId() == QMetaType::QVariantList) {
        QString out;
        for (const QVariant& item : value.toList()) out += flatten(item) + QStringLiteral(",");
        return out;
    }
    return value.toString();
}

/// Provided by ProviderConnectionBridgeTests.cpp: scenarios 4 (the four bridge connects, model-only refresh, queued/published reports)
/// and 6 (composition, storage-down, shutdown). Returns nothing; failures are counted through check() / the fixture-fault aggregate.
void runBridgeTests();

}  // namespace pct
