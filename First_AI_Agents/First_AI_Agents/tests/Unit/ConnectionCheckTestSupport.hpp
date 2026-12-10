#pragma once

// L1-5b test support for ConnectionCheckCoordinator: a bounded set of synchronised fakes. No SQL, no keychain, no HTTP, no
// Qt, no network. Every wait is finite. The owner thread of a test is the thread that constructs the coordinator (main).
//
//  - Latch:           a one-shot flag with a bounded, optionally stop-aware wait (never an unbounded block). A wait ends as
//                      Released, Stopped (a stop was requested and the latch is not set) or TimedOut; only TimedOut is a fault.
//  - FaultLog:        a thread-safe record of unexpected fixture events (a latch/Post budget that ran out). Every fixture wait
//                      goes through it; Rig::audit() reads it AFTER the workers are joined and reports into a process-wide
//                      aggregate that main() turns into failures, so a fault can never pass as success. Released and Stopped
//                      are expected events and are never recorded.
//  - ControllablePort: a fake IModelDiscovery with a settable behaviour per call, counters (calls, concurrent, max concurrent,
//                      finished) and the provider of every call; blocking behaviours use a stop-aware latch wait, so a test
//                      that destroys the coordinator mid-call cannot hang.
//  - ManualPost:      the owner dispatcher: accept (queue), reject (false), throw, or run INLINE (an invalid implementation,
//                      used as a contract control). drain() runs queued tasks on the calling thread. An optional latch makes
//                      post() block, to model a worker that is still inside Post.
//  - EventLog:        the Observer: records every Notification, a flat rendering of the event stream, and the busy/phase seen
//                      at each call. An optional hook runs after the record (re-entrancy, throwing, destroying).
//  - Catalog:         the REAL ProviderCatalogService over in-memory repositories (both have their own mutex); the provider
//                      repository can be told to fail its reads.

#include "ai/application/catalog/IProviderRepository.hpp"
#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/providers/ConnectionCheckCoordinator.hpp"
#include "ai/application/providers/IModelDiscovery.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace ai::testing::cc {

namespace app = ai::application;
using namespace std::chrono_literals;

constexpr std::chrono::milliseconds kBound {10000};   // every wait of this file is at most this long

// ---- Latch ---------------------------------------------------------------------------------------------------------

enum class WaitResult { Released, Stopped, TimedOut };

class Latch {
public:
    void set()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            set_ = true;
        }
        cv_.notify_all();
    }
    [[nodiscard]] bool isSet() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return set_;
    }
    /// Released when the latch is set within `limit`; TimedOut otherwise. Never Stopped.
    [[nodiscard]] WaitResult wait(std::chrono::milliseconds limit = kBound)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, limit, [&] { return set_; }) ? WaitResult::Released : WaitResult::TimedOut;
    }
    /// Released when the latch is set (checked first, so a release wins over a stop requested at the same time); Stopped when
    /// `token` asked to stop and the latch is not set; TimedOut when `limit` passed first.
    [[nodiscard]] WaitResult waitOrStop(const std::stop_token& token, std::chrono::milliseconds limit = kBound)
    {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (set_) return WaitResult::Released;
            if (token.stop_requested()) return WaitResult::Stopped;
            if (std::chrono::steady_clock::now() >= deadline) return WaitResult::TimedOut;
            cv_.wait_for(lock, 5ms);
        }
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool set_ = false;
};

inline bool released(WaitResult result) noexcept
{
    return result == WaitResult::Released;
}

// ---- faults --------------------------------------------------------------------------------------------------------

class FaultLog {
public:
    void record(std::string what)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        faults_.push_back(std::move(what));
    }
    /// Records `what` when `result` is TimedOut and returns `result` unchanged. Released and Stopped are never faults.
    WaitResult waited(WaitResult result, const std::string& what)
    {
        if (result == WaitResult::TimedOut) record(what);
        return result;
    }
    [[nodiscard]] std::size_t count() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return faults_.size();
    }
    [[nodiscard]] std::vector<std::string> snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return faults_;
    }
    /// Removes and returns every record.
    std::vector<std::string> take()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::string> out;
        out.swap(faults_);
        return out;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> faults_;
};

/// The process-wide aggregate that Rig::audit() reports into and that main() turns into failures.
inline FaultLog& fixtureFaults()
{
    static FaultLog aggregate;
    return aggregate;
}

// ---- reports -------------------------------------------------------------------------------------------------------

inline app::ModelDiscoveryReport makeReport(const app::ProviderConfigSnapshot& snapshot, const std::vector<std::string>& ids)
{
    app::ModelDiscoveryReport report;
    report.providerId = snapshot.providerId;
    report.epoch = snapshot.epoch;
    report.reachability = app::Reachability::Reachable;
    report.verdict = app::ProtocolVerdict::ModelListOk;
    report.transportCause = app::TransportCause::None;
    report.httpStatus = 200;
    report.list.status = app::ModelListParseStatus::ModelListOk;
    report.list.listPublished = true;
    for (const std::string& id : ids) report.list.models.push_back(app::DiscoveredModel {id, std::nullopt});
    report.list.completeness = {app::CompletenessKind::Complete, app::CompletenessReason::None};
    report.list.counts.entries = ids.size();
    report.list.counts.examined = ids.size();
    report.list.counts.accepted = ids.size();
    report.checkedUrl = "http://127.0.0.1:9/v1/models";
    report.requestsSubmitted = 1;
    report.transportAttempts = 1;
    return report;
}

inline ai::common::Result<app::ModelDiscoveryReport> okResult(
    const app::ModelDiscoveryRequest& request, std::vector<std::string> ids = {"alpha", "beta"})
{
    return ai::common::Result<app::ModelDiscoveryReport>::ok(makeReport(request.config, ids));
}

inline ai::common::Result<app::ModelDiscoveryReport> errorResult(std::string code, std::string message)
{
    return ai::common::Result<app::ModelDiscoveryReport>::failure({std::move(code), std::move(message)});
}

// ---- port ----------------------------------------------------------------------------------------------------------

class ControllablePort final : public app::IModelDiscovery {
public:
    using Behavior = std::function<ai::common::Result<app::ModelDiscoveryReport>(int call, const app::ModelDiscoveryRequest&)>;

    void setBehavior(Behavior behavior)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        behavior_ = std::move(behavior);
    }

    [[nodiscard]] ai::common::Result<app::ModelDiscoveryReport> discover(const app::ModelDiscoveryRequest& request) override
    {
        Behavior behavior;
        int call = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            call = ++calls_;
            providers_.push_back(request.config.providerId);
            behavior = behavior_;
        }
        const int now = ++concurrent_;
        int seen = maxConcurrent_.load();
        while (now > seen && !maxConcurrent_.compare_exchange_weak(seen, now)) {
        }
        entered_.notify_all();
        struct Leave {
            ControllablePort& port;
            ~Leave()
            {
                --port.concurrent_;
                ++port.finished_;
            }
        } leave {*this};
        if (!behavior) return okResult(request);
        return behavior(call, request);
    }

    [[nodiscard]] int calls() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }
    [[nodiscard]] int concurrent() const { return concurrent_.load(); }
    [[nodiscard]] int maxConcurrent() const { return maxConcurrent_.load(); }
    [[nodiscard]] int finished() const { return finished_.load(); }
    [[nodiscard]] std::vector<std::string> providers() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return providers_;
    }
    /// true when at least `n` calls have entered the port within `limit`.
    [[nodiscard]] bool waitCalls(int n, std::chrono::milliseconds limit = kBound)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return entered_.wait_for(lock, limit, [&] { return calls_ >= n; });
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable_any entered_;
    Behavior behavior_;
    int calls_ = 0;
    std::vector<std::string> providers_;
    std::atomic<int> concurrent_ {0};
    std::atomic<int> maxConcurrent_ {0};
    std::atomic<int> finished_ {0};
};

// ---- Post ----------------------------------------------------------------------------------------------------------

class ManualPost {
public:
    enum class Mode { Accept, Reject, Throw, Inline };
    static constexpr const char* kThrowSentinel = "POST-THROW-SENTINEL-77";

    void setMode(Mode mode) { mode_.store(static_cast<int>(mode)); }

    /// Makes post() block (bounded) on `latch` before it queues/rejects/throws; `entered()` is set when post() was reached.
    /// A block that runs out of its budget is recorded as a fault in the attached FaultLog (and post() then goes on).
    void blockOn(Latch* latch) { block_.store(latch); }
    void setBlockBudget(std::chrono::milliseconds budget) { blockBudgetMs_.store(static_cast<int>(budget.count())); }
    void setFaultLog(FaultLog* faults) { faults_.store(faults); }
    /// The WaitResult of the last block as an int (-1: post() never blocked).
    [[nodiscard]] int blockResult() const { return blockResult_.load(); }
    [[nodiscard]] Latch& entered() { return entered_; }

    bool operator()(std::function<void()> task)
    {
        ++calls_;
        entered_.set();
        if (Latch* latch = block_.load()) {
            const WaitResult result = latch->wait(std::chrono::milliseconds(blockBudgetMs_.load()));
            blockResult_.store(static_cast<int>(result));
            if (FaultLog* faults = faults_.load()) {
                faults->waited(result, "ManualPost: the block latch was not released within the budget");
            }
        }
        switch (static_cast<Mode>(mode_.load())) {
        case Mode::Accept: {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(std::move(task));
            return true;
        }
        case Mode::Reject:
            return false;
        case Mode::Throw:
            throw std::runtime_error(kThrowSentinel);
        case Mode::Inline:
            task();
            return true;
        }
        return false;
    }

    /// Runs every queued task on the CALLING thread; returns how many ran.
    std::size_t drain()
    {
        std::deque<std::function<void()>> tasks;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks.swap(queue_);
        }
        for (auto& task : tasks) task();
        return tasks.size();
    }
    /// Removes one queued task WITHOUT running it.
    std::function<void()> takeOne()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) return {};
        auto task = std::move(queue_.front());
        queue_.pop_front();
        return task;
    }
    [[nodiscard]] std::size_t queued() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }
    [[nodiscard]] int calls() const { return calls_.load(); }

private:
    mutable std::mutex mutex_;
    std::deque<std::function<void()>> queue_;
    std::atomic<int> mode_ {static_cast<int>(Mode::Accept)};
    std::atomic<int> calls_ {0};
    std::atomic<Latch*> block_ {nullptr};
    std::atomic<int> blockBudgetMs_ {static_cast<int>(kBound.count())};
    std::atomic<int> blockResult_ {-1};
    std::atomic<FaultLog*> faults_ {nullptr};
    Latch entered_;
};

// ---- catalog -------------------------------------------------------------------------------------------------------

/// Forwards to the in-memory repository; reads can be made to fail with a storage-like error.
class FlakyProviderRepository final : public app::IProviderRepository {
public:
    std::atomic<bool> failReads {false};

    ai::common::Result<app::Provider> insert(app::Provider provider) override { return inner_.insert(std::move(provider)); }
    ai::common::Result<app::Provider> update(app::Provider provider) override { return inner_.update(std::move(provider)); }
    [[nodiscard]] ai::common::Result<std::optional<app::Provider>> findById(const app::ProviderId& id) const override
    {
        if (failReads.load()) {
            return ai::common::Result<std::optional<app::Provider>>::failure({"persistence.read_failed", "STORAGE-DIAGNOSTIC-TEXT"});
        }
        return inner_.findById(id);
    }
    [[nodiscard]] ai::common::Result<std::vector<app::Provider>> listAll() const override { return inner_.listAll(); }

private:
    app::InMemoryProviderRepository inner_;
};

struct Catalog {
    FlakyProviderRepository providers;
    app::InMemoryModelRepository models;
    app::ProviderCatalogService service {providers, models};

    /// A local provider with a loopback address nothing listens on (the fake port never uses it).
    app::ProviderId add(const std::string& name)
    {
        auto created = service.createProvider(app::CreateProviderRequest {name, "local", "http://127.0.0.1:9/v1", true, std::nullopt});
        if (!created.success()) throw std::runtime_error("test fixture: createProvider failed");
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
};

// ---- observer ------------------------------------------------------------------------------------------------------

using Coordinator = app::ConnectionCheckCoordinator;

inline std::string renderEvent(const Coordinator::ConnectionEvent& event)
{
    if (const auto* terminal = std::get_if<Coordinator::TerminalEvent>(&event)) {
        static const char* const kinds[] = {"report", "error", "stale", "busy", "cancelled", "superseded"};
        std::string text = "T" + std::to_string(terminal->requestId) + ":" + kinds[static_cast<int>(terminal->kind)];
        if (!terminal->errorCode.empty()) text += ":" + terminal->errorCode;
        return text;
    }
    const auto& refusal = std::get<Coordinator::RefusalEvent>(event);
    return "R:" + refusal.providerId + ":" + refusal.code;
}

struct EventLog {
    std::vector<Coordinator::Notification> notes;
    std::vector<std::string> flat;       // the ordered event stream of every notification, rendered
    std::vector<bool> busyAtCall;
    std::vector<Coordinator::Phase> phaseAtCall;
    Coordinator* watch = nullptr;
    std::function<void(const Coordinator::Notification&)> hook;   // runs AFTER the record

    [[nodiscard]] Coordinator::Observer observer()
    {
        return [this](Coordinator::Notification note) {
            for (const auto& event : note.events) flat.push_back(renderEvent(event));
            if (watch != nullptr) {
                busyAtCall.push_back(watch->busy());
                phaseAtCall.push_back(watch->phase());
            }
            notes.push_back(note);
            if (hook) hook(notes.back());
        };
    }

    [[nodiscard]] int terminalsOf(std::uint64_t id) const
    {
        int count = 0;
        for (const auto& note : notes) {
            for (const auto& event : note.events) {
                const auto* terminal = std::get_if<Coordinator::TerminalEvent>(&event);
                if (terminal != nullptr && terminal->requestId == id) ++count;
            }
        }
        return count;
    }
    [[nodiscard]] int terminalCount() const
    {
        int count = 0;
        for (const auto& note : notes) {
            for (const auto& event : note.events) {
                if (std::holds_alternative<Coordinator::TerminalEvent>(event)) ++count;
            }
        }
        return count;
    }
};

// ---- rig -----------------------------------------------------------------------------------------------------------

struct Rig {
    Catalog catalog;
    ControllablePort port;
    ManualPost post;
    EventLog log;
    FaultLog faults;                      // thread-safe: written by workers and by Post
    bool audited = false;
    std::unique_ptr<Coordinator> coord;   // declared last: destroyed first (its worker is joined before the fakes go)

    explicit Rig(Coordinator::Options options = {})
    {
        post.setFaultLog(&faults);
        coord = std::make_unique<Coordinator>(
            port, catalog.service, [this](std::function<void()> task) { return post(std::move(task)); }, log.observer(),
            std::move(options));
        log.watch = coord.get();
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    ~Rig() { audit("rig teardown"); }

    /// A bounded wait of a fake port behaviour on a test latch: a TimedOut result is recorded as a fault (any thread).
    WaitResult hold(Latch& latch, const std::string& name, std::chrono::milliseconds budget = kBound)
    {
        return faults.waited(latch.wait(budget), "timed out waiting for latch '" + name + "'");
    }
    /// The stop-aware variant: Stopped and Released are expected, TimedOut is a fault (the stop was never delivered).
    WaitResult holdOrStop(Latch& latch, const std::stop_token& token, const std::string& name, std::chrono::milliseconds budget = kBound)
    {
        return faults.waited(latch.waitOrStop(token, budget), "timed out waiting for latch '" + name + "' (no release and no stop)");
    }

    /// The final audit. Idempotent. FIRST it destroys the coordinator (which stops and JOINS its worker), only THEN it reads
    /// the fault record, so a fault written late by a worker or by Post is seen. Every fault is reported (prefixed with
    /// `what`) to `sink` - by default the process-wide aggregate that main() counts as failures - and the number of faults
    /// found is returned. An early snapshot of counters is not a substitute for this.
    std::size_t audit(const std::string& what, FaultLog& sink = fixtureFaults())
    {
        if (audited) return 0;
        audited = true;
        if (coord) {
            log.watch = nullptr;
            coord.reset();
        }
        const std::vector<std::string> found = faults.take();
        for (const std::string& fault : found) sink.record(what + ": " + fault);
        return found.size();
    }
};

/// The owner's periodic scheduler: pump (and run any queued poke) until `done()` or the deadline. The 1 ms pause is a polling
/// interval, never a proof of ordering.
template <typename Done>
bool pumpUntil(Rig& rig, Done done, std::chrono::milliseconds limit = kBound)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        rig.post.drain();
        if (rig.coord) rig.coord->pump();
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

}  // namespace ai::testing::cc
