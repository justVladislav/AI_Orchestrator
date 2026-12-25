#include "../../test_support/QtTestSupport.hpp"

#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/backend/BackendRuntime.hpp>
#include <ai/common/Result.hpp>
#include <ai/models/TokenUsage.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/RoleLoopProbeController.hpp>
#include <ai/ui/RunController.hpp>

#include <QCoreApplication>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <iostream>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// R1-B/C 4b: the Qt boundary of the explicit role-loop check. The Backend (service, coordinator, store, runner) is proven by
// RoleLoopProbeRunner_tests / RoleLoopProbeStore_tests; these tests pin only what this controller adds: (1) the shape and the values of
// every projected map, (2) one worker at a time and the newest ticket winning, (3) a non-blocking cancelAll, (4) a destructor that waits
// for the one running call, and (5) the wiring on a real BackendBridge. The session factory is a fake that refuses (or blocks, then
// refuses) - nothing here reaches a network, a database row or a real model.

namespace {

namespace fs = std::filesystem;
namespace app = ai::application;
using namespace std::chrono_literals;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

// ---- fakes -------------------------------------------------------------------------------------------------------------------------

// A factory that can hold every createSession call until the gate opens, and then refuses. The refusal is a normal NotStarted end.
class GatedFactory final : public ai::providers::IProviderAgentSessionFactory {
public:
    std::atomic<int> calls {0};
    std::atomic<int> entered {0};
    std::atomic<int> active {0};
    std::atomic<int> maxActive {0};

    void closeGate()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        open_ = false;
    }
    void openGate()
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        cv_.notify_all();
    }

    ai::common::Result<std::unique_ptr<ai::providers::IProviderAgentSession>> createSession(
        const app::ProviderId&, const std::string&) override
    {
        ++calls;
        const int now = ++active;
        int seen = maxActive.load();
        while (now > seen && !maxActive.compare_exchange_weak(seen, now)) {}
        ++entered;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return open_; });
        }
        --active;
        return ai::common::Result<std::unique_ptr<ai::providers::IProviderAgentSession>>::failure(
            {"controller_test.factory_refused", "The fake factory refuses."});
    }
    ai::common::Result<std::unique_ptr<ai::providers::IProviderAgentSession>> createSession(
        const app::ProviderId& providerId, const std::string& kind, const ai::providers::AgentSessionModelRef&) override
    {
        return createSession(providerId, kind);
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool open_ {true};
};

// Opens the gate when it goes out of scope. Declared AFTER the controller of a test, so on a failed check (an exception) it runs BEFORE the
// controller's destructor: otherwise that destructor would wait forever for a worker that is held inside the factory.
struct GateGuard {
    explicit GateGuard(GatedFactory& target) : factory(target) {}
    ~GateGuard() { factory.openGate(); }
    GateGuard(const GateGuard&) = delete;
    GateGuard& operator=(const GateGuard&) = delete;
    GatedFactory& factory;
};

// An INDEPENDENT release of the gate by time, for the tests that prove a call returns without waiting for the worker: if such a call started
// to wait for the worker, the worker is freed after `after` instead, the call returns late, and fired() tells the test that it did wait.
// (GateGuard alone cannot do that: it only runs when the test body is left.) Declared after GateGuard, so it is joined first.
class TimedRelease {
public:
    TimedRelease(GatedFactory& target, std::chrono::milliseconds after)
        : thread_([this, &target, after] {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!cv_.wait_for(lock, after, [this] { return stop_; })) {
                fired_ = true;
                lock.unlock();
                target.openGate();
            }
        })
    {
    }
    ~TimedRelease()
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    TimedRelease(const TimedRelease&) = delete;
    TimedRelease& operator=(const TimedRelease&) = delete;
    [[nodiscard]] bool fired() const noexcept { return fired_.load(); }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ {false};
    std::atomic<bool> fired_ {false};
    std::thread thread_;
};

struct Catalog {
    app::InMemoryProviderRepository providers;
    app::InMemoryModelRepository models {providers};
    app::ProviderCatalogService service {providers, models};
    app::ProviderId providerId;
    std::vector<app::ModelId> modelIds;

    Catalog()
    {
        const auto provider = service.createProvider({"local provider", "local", "http://127.0.0.1:11434/v1", true, std::nullopt});
        require(provider.success(), "the provider must be created");
        providerId = provider.value();
        for (const char* apiId : {"qwen3:8b", "qwen3:14b"}) {
            app::CreateModelRequest request;
            request.providerId = providerId;
            request.apiModelId = apiId;
            request.displayName = apiId;
            request.contextWindowTokens = 32768;
            request.maxOutputTokens = 4096;
            const auto model = service.createModel(request);
            require(model.success(), "the model must be created");
            require(service.setModelAgentToolAdmission(model.value(), true).success(), "the admission must be granted");
            modelIds.push_back(model.value());
        }
    }
    [[nodiscard]] QString provider() const { return QString::fromStdString(providerId); }
    [[nodiscard]] QString model(std::size_t index) const { return QString::fromStdString(modelIds.at(index)); }
};

QString stateOf(const RoleLoopProbeController& controller, const Catalog& catalog, std::size_t model, const char* role)
{
    return controller.status(catalog.provider(), catalog.model(model), QLatin1String(role)).value(QStringLiteral("state")).toString();
}

bool waitUntil(const char* label, const std::function<bool()>& predicate)
{
    return ai::ui::test_support::waitForCondition(label, predicate, 15s);
}

bool hasExactKeys(const QVariantMap& map, bool withTokens)
{
    QStringList expected {
        QStringLiteral("providerId"), QStringLiteral("modelId"), QStringLiteral("role"), QStringLiteral("state"),
        QStringLiteral("outcome"), QStringLiteral("code"), QStringLiteral("generation"), QStringLiteral("staleReason"),
        QStringLiteral("usageKnown")};
    if (withTokens) expected << QStringLiteral("inputTokens") << QStringLiteral("outputTokens");
    QStringList actual = map.keys();
    expected.sort();
    actual.sort();
    return expected == actual;
}

app::RoleLoopProbeView makeView(app::RoleLoopProbeFreshness freshness)
{
    app::RoleLoopProbeView view;
    view.key = app::RoleLoopProbeKey {"p1", "m1", app::RoleLoopProbeRole::Worker};
    view.freshness = freshness;
    view.generation = 7;
    return view;
}

ai::models::TokenUsage usage(std::uint64_t input, std::uint64_t output)
{
    ai::models::TokenUsage value;
    value.inputTokens = input;
    value.outputTokens = output;
    return value;
}

// ---- 1. the projection ---------------------------------------------------------------------------------------------------------------

void testTheProjectionHasOneShapeAndHonestValues()
{
    {   // nothing recorded
        const QVariantMap map = RoleLoopProbeController::project(makeView(app::RoleLoopProbeFreshness::NotChecked));
        require(hasExactKeys(map, false), "not_checked: exactly the documented keys, no token keys");
        require(map.value(QStringLiteral("state")).toString() == QLatin1String("not_checked"), "not_checked: the state");
        require(map.value(QStringLiteral("role")).toString() == QLatin1String("worker"), "the role token");
        require(map.value(QStringLiteral("outcome")).toString().isEmpty() && map.value(QStringLiteral("code")).toString().isEmpty(), "not_checked: no outcome, no code");
        require(!map.value(QStringLiteral("usageKnown")).toBool(), "not_checked: usage is unknown");
    }
    {   // running
        const QVariantMap map = RoleLoopProbeController::project(makeView(app::RoleLoopProbeFreshness::Running));
        require(map.value(QStringLiteral("state")).toString() == QLatin1String("running") && hasExactKeys(map, false), "running");
        require(map.value(QStringLiteral("generation")).toString() == QLatin1String("7"), "the generation is part of the map");
    }
    {   // verified, both turns reported usage -> the sum
        auto view = makeView(app::RoleLoopProbeFreshness::Fresh);
        app::RoleLoopProbeResult result;
        result.outcome = app::RoleLoopProbeOutcome::Verified;
        result.turns[0].attempted = true;
        result.turns[0].usage = usage(100, 10);
        result.turns[1].attempted = true;
        result.turns[1].usage = usage(30, 5);
        view.result = result;
        const QVariantMap map = RoleLoopProbeController::project(view);
        require(map.value(QStringLiteral("state")).toString() == QLatin1String("verified") && hasExactKeys(map, true), "verified: the state and the token keys");
        require(map.value(QStringLiteral("outcome")).toString() == QLatin1String("verified"), "verified: the outcome token");
        require(map.value(QStringLiteral("usageKnown")).toBool(), "usage is known when every attempted turn reported it");
        require(map.value(QStringLiteral("inputTokens")).toULongLong() == 130 && map.value(QStringLiteral("outputTokens")).toULongLong() == 15, "the sum of the reported turns");
    }
    {   // failed, one attempted turn without usage -> unknown, no partial sum, no zero
        auto view = makeView(app::RoleLoopProbeFreshness::Fresh);
        app::RoleLoopProbeResult result;
        result.outcome = app::RoleLoopProbeOutcome::FinalRejected;
        result.code = "some.code";
        result.turns[0].attempted = true;
        result.turns[0].usage = usage(100, 10);
        result.turns[1].attempted = true;
        view.result = result;
        const QVariantMap map = RoleLoopProbeController::project(view);
        require(map.value(QStringLiteral("state")).toString() == QLatin1String("failed"), "a Fresh record of another outcome is failed");
        require(map.value(QStringLiteral("outcome")).toString() == QLatin1String("final_rejected") && map.value(QStringLiteral("code")).toString() == QLatin1String("some.code"), "outcome and code");
        require(!map.value(QStringLiteral("usageKnown")).toBool() && hasExactKeys(map, false), "an incomplete report gives no figures at all (neither a zero nor a partial sum)");
    }
    {   // two valid counters whose sum does not fit: usage is unknown, never a wrapped (small or zero) number
        for (const bool onInput : {true, false}) {
            auto view = makeView(app::RoleLoopProbeFreshness::Fresh);
            app::RoleLoopProbeResult result;
            result.outcome = app::RoleLoopProbeOutcome::Verified;
            const std::uint64_t half = (UINT64_MAX / 2) + 1;   // half + half == 2^64 -> wraps to 0
            result.turns[0].attempted = true;
            result.turns[0].usage = onInput ? usage(half, 1) : usage(1, half);
            result.turns[1].attempted = true;
            result.turns[1].usage = onInput ? usage(half, 1) : usage(1, half);
            view.result = result;
            const QVariantMap map = RoleLoopProbeController::project(view);
            require(!map.value(QStringLiteral("usageKnown")).toBool() && hasExactKeys(map, false),
                "an overflowing sum gives no usage figure at all (the input and the output side are both checked)");
        }
        auto view = makeView(app::RoleLoopProbeFreshness::Fresh);
        app::RoleLoopProbeResult result;
        result.outcome = app::RoleLoopProbeOutcome::Verified;
        const std::uint64_t most = UINT64_MAX;
        result.turns[0].attempted = true;
        result.turns[0].usage = usage(most, 0);
        result.turns[1].attempted = true;
        result.turns[1].usage = usage(0, most);
        view.result = result;
        const QVariantMap map = RoleLoopProbeController::project(view);
        require(map.value(QStringLiteral("usageKnown")).toBool() && hasExactKeys(map, true)
                && map.value(QStringLiteral("inputTokens")).toULongLong() == most && map.value(QStringLiteral("outputTokens")).toULongLong() == most,
            "a sum that exactly fits (the largest possible value) is still a figure");
    }
    {   // no attempted turn -> usage unknown, even though nothing is missing
        auto view = makeView(app::RoleLoopProbeFreshness::Fresh);
        app::RoleLoopProbeResult result;
        result.outcome = app::RoleLoopProbeOutcome::NotStarted;
        view.result = result;
        const QVariantMap map = RoleLoopProbeController::project(view);
        require(!map.value(QStringLiteral("usageKnown")).toBool() && hasExactKeys(map, false), "no attempted turn: no usage figure");
    }
    {   // stale: never verified, the reason is shown
        auto view = makeView(app::RoleLoopProbeFreshness::Stale);
        view.staleReason = app::RoleLoopProbeStaleReason::SettingsChanged;
        app::RoleLoopProbeResult result;
        result.outcome = app::RoleLoopProbeOutcome::ConfigChanged;
        result.code = "role_probe.stale";
        view.result = result;
        const QVariantMap map = RoleLoopProbeController::project(view);
        require(map.value(QStringLiteral("state")).toString() == QLatin1String("stale"), "stale: the state");
        require(map.value(QStringLiteral("staleReason")).toString() == QLatin1String("settings_changed"), "stale: the reason token");
        require(map.value(QStringLiteral("outcome")).toString() == QLatin1String("config_changed"), "stale: shown as a changed configuration, never verified");
    }
    {   // every outcome has its own token
        QStringList seen;
        for (const auto outcome : {app::RoleLoopProbeOutcome::Verified, app::RoleLoopProbeOutcome::NotStarted, app::RoleLoopProbeOutcome::ConfigChanged,
                 app::RoleLoopProbeOutcome::TimedOut, app::RoleLoopProbeOutcome::Cancelled, app::RoleLoopProbeOutcome::TurnFailed,
                 app::RoleLoopProbeOutcome::ProviderError, app::RoleLoopProbeOutcome::OutputLimit, app::RoleLoopProbeOutcome::TurnLimit,
                 app::RoleLoopProbeOutcome::FirstTurnRejected, app::RoleLoopProbeOutcome::FinalRejected}) {
            auto view = makeView(app::RoleLoopProbeFreshness::Fresh);
            app::RoleLoopProbeResult result;
            result.outcome = outcome;
            view.result = result;
            const QString token = RoleLoopProbeController::project(view).value(QStringLiteral("outcome")).toString();
            require(!token.isEmpty() && !seen.contains(token), "every outcome has a distinct, non-empty token");
            seen << token;
        }
    }
}

// ---- 2. start ------------------------------------------------------------------------------------------------------------------------

void testAnInvalidRequestIsRefusedBeforeAnythingIsAccepted()
{
    Catalog catalog;
    GatedFactory factory;
    RoleLoopProbeController controller(catalog.service, factory);
    int errors = 0;
    QObject::connect(&controller, &RoleLoopProbeController::errorOccurred, &controller, [&](const QString&, const QString&) { ++errors; });
    require(!controller.startCheck(catalog.provider(), catalog.model(0), QStringLiteral("reviewer")), "an unknown role is refused");
    require(!controller.startCheck(QString(), catalog.model(0), QStringLiteral("planner")), "an empty provider id is refused");
    require(!controller.startCheck(catalog.provider(), QString(), QStringLiteral("worker")), "an empty model id is refused");
    require(errors == 3, "each refusal is announced");
    require(!controller.busy() && controller.statuses().isEmpty() && factory.calls == 0, "nothing was accepted, recorded or called");
    require(stateOf(controller, catalog, 0, "reviewer") == QLatin1String("not_checked"), "an unusable key reads as not_checked, never as a verdict");
}

void testACheckRunsOnTheWorkerAndTheResultIsProjected()
{
    Catalog catalog;
    GatedFactory factory;
    RoleLoopProbeController controller(catalog.service, factory);
    int changes = 0;
    QObject::connect(&controller, &RoleLoopProbeController::statusChanged, &controller, [&] { ++changes; });
    require(controller.startCheck(catalog.provider(), catalog.model(0), QStringLiteral("planner")), "the check is accepted");
    require(controller.busy(), "busy right after the acceptance");
    require(waitUntil("the check finishes", [&] { return !controller.busy() && factory.calls == 1; }), "the worker ran the check once and went idle");
    const QVariantMap map = controller.status(catalog.provider(), catalog.model(0), QStringLiteral("planner"));
    require(map.value(QStringLiteral("state")).toString() == QLatin1String("failed"), "a refused session is a failed check, not a verdict of the model");
    require(map.value(QStringLiteral("outcome")).toString() == QLatin1String("not_started"), "the outcome of a factory refusal");
    require(map.value(QStringLiteral("generation")).toString() != QLatin1String("0"), "a real generation");
    require(stateOf(controller, catalog, 0, "worker") == QLatin1String("not_checked"), "the other role of the same model is untouched");
    require(stateOf(controller, catalog, 1, "planner") == QLatin1String("not_checked"), "the other model is untouched");
    require(controller.statuses().size() == 1, "statuses lists the one record");
    require(changes >= 2, "statusChanged: at the acceptance and at the end");
}

void testOneWorkerAtATimeAndTheNewestTicketWins()
{
    Catalog catalog;
    GatedFactory factory;
    factory.closeGate();
    RoleLoopProbeController controller(catalog.service, factory);
    GateGuard gateGuard(factory);   // after the controller: opens the gate first if a check fails
    require(controller.startCheck(catalog.provider(), catalog.model(0), QStringLiteral("planner")), "A is accepted");
    require(waitUntil("A reaches the factory", [&] { return factory.entered == 1; }), "A holds the worker inside the factory");
    require(controller.startCheck(catalog.provider(), catalog.model(0), QStringLiteral("worker")), "B is accepted behind A");
    require(controller.startCheck(catalog.provider(), catalog.model(1), QStringLiteral("planner")), "C is accepted and replaces B");
    ai::ui::test_support::pumpOneEventCycle();
    require(factory.calls == 1 && factory.maxActive == 1, "no second call starts while the worker is busy");
    require(stateOf(controller, catalog, 1, "planner") == QLatin1String("running"), "the newest ticket is the one that is recorded as running");
    require(stateOf(controller, catalog, 0, "worker") == QLatin1String("not_checked"), "the replaced ticket left no record");
    require(stateOf(controller, catalog, 0, "planner") == QLatin1String("not_checked"), "the superseded executing ticket left no record");

    factory.openGate();
    require(waitUntil("the queue drains", [&] { return !controller.busy(); }), "the controller goes idle");
    require(factory.calls == 2 && factory.maxActive == 1, "exactly A and C reached the factory, never two at once");
    require(stateOf(controller, catalog, 1, "planner") == QLatin1String("failed"), "C completed (its session was refused)");
    require(stateOf(controller, catalog, 0, "planner") == QLatin1String("not_checked") && stateOf(controller, catalog, 0, "worker") == QLatin1String("not_checked"),
        "the late result of A and the never-run B reached no record");
}

void testCancelAllIsNonBlockingAndDropsTheLateResult()
{
    Catalog catalog;
    GatedFactory factory;
    factory.closeGate();
    RoleLoopProbeController controller(catalog.service, factory);
    GateGuard gateGuard(factory);   // after the controller: opens the gate first if a check fails
    TimedRelease watchdog(factory, 8s);   // frees the worker by time if cancelAll() starts to wait for it
    int changes = 0;
    QObject::connect(&controller, &RoleLoopProbeController::statusChanged, &controller, [&] { ++changes; });
    require(controller.startCheck(catalog.provider(), catalog.model(0), QStringLiteral("planner")), "A is accepted");
    require(waitUntil("A reaches the factory", [&] { return factory.entered == 1; }), "A holds the worker");
    // B is accepted only AFTER A entered the factory: otherwise B could retire A before it started, and the test would not mean what it says.
    require(controller.startCheck(catalog.provider(), catalog.model(1), QStringLiteral("planner")), "B waits behind A");
    const int before = changes;
    const auto started = std::chrono::steady_clock::now();
    controller.cancelAll();   // must return although the worker is blocked inside the factory
    require(!watchdog.fired(), "cancelAll returned while the worker was still held (it did not wait for the worker)");
    require(std::chrono::steady_clock::now() - started < 5s, "cancelAll does not wait for the worker");
    require(changes > before, "cancelAll announces the change");
    require(controller.busy(), "the worker is still inside the call");
    require(stateOf(controller, catalog, 0, "planner") == QLatin1String("not_checked") && stateOf(controller, catalog, 1, "planner") == QLatin1String("not_checked"),
        "both tickets released their records at once");
    factory.openGate();
    require(waitUntil("the worker returns", [&] { return !controller.busy(); }), "the controller goes idle");
    require(factory.calls == 1, "the waiting ticket never reached the factory");
    require(controller.statuses().isEmpty(), "no late result was recorded");
    require(controller.startCheck(catalog.provider(), catalog.model(0), QStringLiteral("planner")), "a new check can start after a cancel");
    require(waitUntil("the new check finishes", [&] { return !controller.busy() && factory.calls == 2; }), "and it runs");
}

void testCancelAllRetiresTheExecutingTicketItself()
{
    // Only A, no newer ticket: cancelAll() itself (not an accept() of a newer request) must retire the ticket the worker is running.
    Catalog catalog;
    GatedFactory factory;
    factory.closeGate();
    RoleLoopProbeController controller(catalog.service, factory);
    GateGuard gateGuard(factory);
    TimedRelease watchdog(factory, 8s);   // frees the worker by time if cancelAll() starts to wait for it
    require(controller.startCheck(catalog.provider(), catalog.model(0), QStringLiteral("planner")), "A is accepted");
    require(waitUntil("A reaches the factory", [&] { return factory.entered == 1; }), "A holds the worker");
    require(stateOf(controller, catalog, 0, "planner") == QLatin1String("running"), "A is recorded as running");
    controller.cancelAll();
    require(!watchdog.fired(), "cancelAll returned while the worker was still held (it did not wait for the worker)");
    require(stateOf(controller, catalog, 0, "planner") == QLatin1String("not_checked"), "cancelAll released the record of the executing ticket");
    require(controller.busy(), "the worker is still inside the call");
    factory.openGate();
    require(waitUntil("the worker returns", [&] { return !controller.busy(); }), "the controller goes idle");
    require(controller.statuses().isEmpty(), "the late result of the cancelled ticket was dropped");
}

void testTheDestructorWaitsForTheRunningCall()
{
    Catalog catalog;
    GatedFactory factory;
    factory.closeGate();
    auto controller = std::make_unique<RoleLoopProbeController>(catalog.service, factory);
    GateGuard gateGuard(factory);
    require(controller->startCheck(catalog.provider(), catalog.model(0), QStringLiteral("planner")), "the check is accepted");
    require(waitUntil("the worker reaches the factory", [&] { return factory.entered == 1; }), "the worker is inside the call");
    std::atomic<bool> released {false};
    std::thread releaser([&] {
        std::this_thread::sleep_for(200ms);
        released = true;
        factory.openGate();
    });
    controller.reset();   // must wait for the call to return (the factory is still used by it)
    const bool releasedBeforeReturn = released.load();
    releaser.join();      // no check between the start of the thread and its join: a failed check must not leave a joinable thread
    require(releasedBeforeReturn, "the destructor returned only after the running call was released");
    require(factory.active == 0, "no call is left inside the factory");
}

// ---- 3. the bridge -------------------------------------------------------------------------------------------------------------------

void testTheBridgeOwnsTheControllerAndACheckNeverBlocksARun()
{
    struct Workspace {
        fs::path root = fs::temp_directory_path() / ("aio-rlpctl-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::path databasePath = root / "state" / "orchestrator.sqlite";
        Workspace() { fs::create_directories(databasePath.parent_path()); }
        ~Workspace() { std::error_code ignored; fs::remove_all(root, ignored); }
    } workspace;
    auto bridge = std::make_unique<BackendBridge>(QString::fromStdWString(workspace.databasePath.wstring()));
    require(bridge->storageAvailable(), "storage must be available");
    RoleLoopProbeController& controller = bridge->roleLoopProbeController();
    require(controller.statuses().isEmpty() && !controller.busy(), "a fresh bridge has no check");
    // An unknown provider is refused by the runner before anything is read or sent: no network, no credential store.
    require(controller.startCheck(QStringLiteral("no-such-provider"), QStringLiteral("no-such-model"), QStringLiteral("planner")), "the request is accepted");
    require(waitUntil("the check finishes", [&] { return !controller.busy(); }), "and ends");
    const QVariantMap map = controller.status(QStringLiteral("no-such-provider"), QStringLiteral("no-such-model"), QStringLiteral("planner"));
    require(map.value(QStringLiteral("state")).toString() == QLatin1String("failed") && map.value(QStringLiteral("outcome")).toString() == QLatin1String("not_started"),
        "an unknown pair is a failed check that never started");
    // A Run start asks every check to stop: the controller listens to RunController::runAccepted (a connection with the controller as receiver).
    require(QObject::disconnect(&bridge->runController(), SIGNAL(runAccepted(QString)), &controller, nullptr), "runAccepted is wired to the controller");
    bridge.reset();   // the controller is destroyed before the runtime (no worker is left)
}

} // namespace

int main(int argc, char* argv[])
{
    ai::ui::test_support::configureHeadlessFailureMode();
    QCoreApplication application(argc, argv);
    try {
        testTheProjectionHasOneShapeAndHonestValues();
        testAnInvalidRequestIsRefusedBeforeAnythingIsAccepted();
        testACheckRunsOnTheWorkerAndTheResultIsProjected();
        testOneWorkerAtATimeAndTheNewestTicketWins();
        testCancelAllIsNonBlockingAndDropsTheLateResult();
        testCancelAllRetiresTheExecutingTicketItself();
        testTheDestructorWaitsForTheRunningCall();
        testTheBridgeOwnsTheControllerAndACheckNeverBlocksARun();
        std::cout << "AIOrchestrator_RoleLoopProbeController_tests passed\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << '\n';
        return 1;
    }
}
