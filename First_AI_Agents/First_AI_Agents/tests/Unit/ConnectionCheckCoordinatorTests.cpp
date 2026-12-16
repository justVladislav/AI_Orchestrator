// L1-5b: the ConnectionCheckCoordinator against a fake discovery port, the REAL ProviderCatalogService (and its one gate) over
// in-memory repositories, a manual owner dispatcher (Post) and an event log. No runtime, no socket, no database, no key, no Qt.
// The test thread is the owner thread; the physical worker is the coordinator's own std::jthread.
//
// Proved here (section 60 of the L1 design, with decisions D1/D2 of section 62):
//  - the traces T1-T5 (supersede, cancel/invalidate of a pending request, cancel then new request of the same provider, repeated
//    cancel, three pending requests): exactly one terminal per ACCEPTED id, none for refusals, at most one discover() at a time, busy
//    never false while a replacement is pending;
//  - delivery: a rejecting / throwing / inline Post loses nothing and the owner's periodic pump alone finishes the request; a late
//    or extra poke is harmless; a queued poke after destruction does nothing; a foreign-thread poke touches nothing;
//  - the ordered event stream (collect before the entry's own events) in mixed shapes, re-entrant and throwing Observers, and
//    destruction from inside the Observer;
//  - rule P with ONE gate observation per decision, the refusal/outcome separation, the view table and the refusal ring.
// Every wait is finite; ordering comes from latches and counters, never from sleeping. Exit: 0 passed, 1 a check failed, 3 an
// exception escaped.

#include "ConnectionCheckTestSupport.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace ai::testing::cc;
using ai::application::ConnectionState;
using TK = Coordinator::TerminalKind;
using Phase = Coordinator::Phase;

namespace {

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

std::string joined(const std::vector<std::string>& values)
{
    std::string text = "[";
    for (const std::string& value : values) text += (text.size() > 1 ? ", " : "") + value;
    return text + "]";
}

void flatIs(const Rig& rig, const std::vector<std::string>& expected, const std::string& what)
{
    check(rig.log.flat == expected, what + ": event stream expected " + joined(expected) + " got " + joined(rig.log.flat));
}

/// The busy flag seen at every Observer call: true at all of them except the very last (the request chain really ended).
void busyContinuous(const Rig& rig, const std::string& what)
{
    const auto& busy = rig.log.busyAtCall;
    check(!busy.empty(), what + ": the Observer was called");
    if (busy.empty()) return;
    bool continuous = true;
    for (std::size_t i = 0; i + 1 < busy.size(); ++i) continuous = continuous && busy[i];
    check(continuous, what + ": busy never dropped before the last notification");
    check(!busy.back(), what + ": busy is false at the last notification");
}

bool idle(Rig& rig)
{
    return pumpUntil(rig, [&] { return !rig.coord->busy(); });
}

std::vector<std::string> viewStrings(const ai::application::ConnectionOutcomeView& view)
{
    std::vector<std::string> all = {view.errorCode, view.errorText, view.reachability, view.verdict, view.safeMessage,
        view.completenessKind, view.completenessReason, view.checkedUrlDisplay.value_or(""), view.redirectOriginDisplay.value_or("")};
    for (const auto& row : view.models) {
        all.push_back(row.display);
        all.push_back(row.ownedByDisplay.value_or(""));
    }
    if (view.refusal.has_value()) all.push_back(view.refusal->code);
    return all;
}

bool anyContains(const std::vector<std::string>& strings, const std::string& needle)
{
    for (const std::string& text : strings) {
        if (text.find(needle) != std::string::npos) return true;
    }
    return false;
}

/// Waits (bounded, polling) until the worker queued its poke, WITHOUT running it and WITHOUT pumping.
bool waitQueued(Rig& rig, std::size_t count = 1)
{
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (rig.post.queued() < count) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

struct ReleaseOnExit {
    std::vector<Latch*> latches;
    ~ReleaseOnExit()
    {
        for (Latch* latch : latches) latch->set();
    }
};

// ---- traces T1-T5 --------------------------------------------------------------------------------------------------

void traceT1_supersedeThenCancelPending()
{
    Latch gate1;
    Rig rig;
    ReleaseOnExit release {{&gate1}};
    rig.port.setBehavior([&](int call, const ai::application::ModelDiscoveryRequest& request) {
        if (call == 1) static_cast<void>(rig.hold(gate1, "gate1"));   // a physical request that ignores stop until released
        return okResult(request);
    });
    const auto p1 = rig.catalog.add("p1");
    const auto p2 = rig.catalog.add("p2");

    const auto a1 = rig.coord->request(p1);
    check(a1.requestId == 1 && !a1.refusal.has_value(), "T1: request 1 accepted");
    check(rig.port.waitCalls(1), "T1: worker 1 entered the port");
    check(!rig.log.notes.empty() && rig.log.notes[0].phaseChanged && rig.log.notes[0].viewsChanged == std::vector<std::string> {p1} &&
              rig.log.notes[0].events.empty(),
        "T1: the first notification: phase changed, view of p1, no events");

    const auto a2 = rig.coord->request(p2);
    check(a2.requestId == 2, "T1: request 2 accepted");
    flatIs(rig, {"T1:superseded"}, "T1 after request 2");
    check(rig.coord->phase() == Phase::Checking && rig.coord->busy() && rig.coord->checkingProvider() == std::optional<std::string>(p2),
        "T1: checking p2 while worker 1 still runs");
    check(!rig.log.notes.back().phaseChanged && rig.log.notes.back().viewsChanged == std::vector<std::string> {p1, p2},
        "T1: replacing the intent does not change the phase and touches both views");

    check(rig.coord->cancel(), "T1: cancel of the pending request 2 succeeds");
    flatIs(rig, {"T1:superseded", "T2:cancelled"}, "T1 after cancel");
    check(rig.coord->phase() == Phase::Cancelling && rig.coord->busy(), "T1: draining worker 1 is Cancelling and busy");
    const std::size_t before = rig.log.notes.size();
    check(!rig.coord->cancel() && rig.log.notes.size() == before, "T4: a repeated cancel is false and silent");

    gate1.set();
    check(idle(rig), "T1: the drain finishes");
    flatIs(rig, {"T1:superseded", "T2:cancelled"}, "T1 final");
    check(rig.port.calls() == 1 && rig.port.maxConcurrent() == 1, "T1: only request 1 ever reached the port, never two at once");
    check(rig.coord->view(p2).state == ConnectionState::Cancelled, "T1: view(p2) is Cancelled");
    check(rig.coord->view(p1).state == ConnectionState::NotChecked, "T1: a superseded request leaves no record");
    check(rig.log.terminalsOf(1) == 1 && rig.log.terminalsOf(2) == 1 && rig.log.terminalCount() == 2, "T1: exactly one terminal per id");
    check(!rig.coord->cancel() && rig.log.notes.size() == before + 1, "T4: cancel after the drain is false and silent");
    busyContinuous(rig, "T1");
}

void traceT2_invalidatePending()
{
    Latch gate1;
    Rig rig;
    ReleaseOnExit release {{&gate1}};
    rig.port.setBehavior([&](int call, const ai::application::ModelDiscoveryRequest& request) {
        if (call == 1) static_cast<void>(rig.hold(gate1, "gate1"));
        return okResult(request);
    });
    const auto p1 = rig.catalog.add("p1");
    const auto p2 = rig.catalog.add("p2");
    check(rig.coord->request(p1).requestId == 1, "T2: request 1");
    check(rig.port.waitCalls(1), "T2: worker 1 entered");
    check(rig.coord->request(p2).requestId == 2, "T2: request 2 pending");

    rig.catalog.rename(p2, "p2-renamed");   // a real mutation: the gate of p2 moves
    rig.coord->revalidate();
    flatIs(rig, {"T1:superseded", "T2:stale"}, "T2 after revalidate");
    check(rig.coord->phase() == Phase::Cancelling && rig.coord->busy(), "T2: Cancelling while worker 1 drains");

    gate1.set();
    check(idle(rig), "T2: the drain finishes");
    flatIs(rig, {"T1:superseded", "T2:stale"}, "T2 final");
    check(rig.port.calls() == 1, "T2: the stale pending request never reached the port and was not re-captured");
    check(rig.coord->view(p2).state == ConnectionState::Stale, "T2: view(p2) is Stale");
    check(rig.log.terminalsOf(1) == 1 && rig.log.terminalsOf(2) == 1, "T2: one terminal per id");
    busyContinuous(rig, "T2");
}

void traceT3_cancelThenRequestSameProvider()
{
    Latch gate1;
    Latch gate2;
    Rig rig;
    ReleaseOnExit release {{&gate1, &gate2}};
    rig.port.setBehavior([&](int call, const ai::application::ModelDiscoveryRequest& request) {
        if (call == 1) static_cast<void>(rig.hold(gate1, "gate1"));
        if (call == 2) static_cast<void>(rig.hold(gate2, "gate2"));
        return okResult(request);
    });
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "T3: request 1");
    check(rig.port.waitCalls(1), "T3: worker 1 entered");
    check(rig.coord->cancel(), "T3: cancel of the running request 1");
    flatIs(rig, {"T1:cancelled"}, "T3 after cancel");
    check(rig.coord->view(p).state == ConnectionState::Cancelling, "T3: view(p) is Cancelling while worker 1 drains");

    check(rig.coord->request(p).requestId == 2, "T3: request 2 of the same provider before the drain ends");
    check(rig.log.flat.size() == 1, "T3: accepting request 2 produced no event");
    check(rig.coord->view(p).state == ConnectionState::Checking && rig.coord->view(p).requestId == 2, "T3: view(p) is Checking for request 2");

    gate1.set();
    check(pumpUntil(rig, [&] { return rig.port.calls() >= 2; }), "T3: the drain hands over to request 2");
    flatIs(rig, {"T1:cancelled"}, "T3 after the drain");
    check(rig.coord->view(p).state == ConnectionState::Checking && rig.coord->view(p).requestId == 2,
        "T3: the completion of request 1 did not touch the view of request 2");

    gate2.set();
    check(idle(rig), "T3: request 2 finishes");
    flatIs(rig, {"T1:cancelled", "T2:report"}, "T3 final");
    const auto view = rig.coord->view(p);
    check(view.state == ConnectionState::Report && view.requestId == 2 && view.modelCount == 2, "T3: view(p) is the Report of request 2");
    check(rig.port.calls() == 2 && rig.port.maxConcurrent() == 1, "T3: two calls, never concurrent");
    check(rig.log.terminalsOf(1) == 1 && rig.log.terminalsOf(2) == 1, "T3: one terminal per id");
    busyContinuous(rig, "T3");
}

void traceT5_threePending()
{
    Latch gate1;
    Rig rig;
    ReleaseOnExit release {{&gate1}};
    rig.port.setBehavior([&](int call, const ai::application::ModelDiscoveryRequest& request) {
        if (call == 1) static_cast<void>(rig.hold(gate1, "gate1"));
        return okResult(request);
    });
    const auto p1 = rig.catalog.add("p1");
    const auto p2 = rig.catalog.add("p2");
    const auto p3 = rig.catalog.add("p3");
    const auto p4 = rig.catalog.add("p4");
    check(rig.coord->request(p1).requestId == 1, "T5: request 1");
    check(rig.port.waitCalls(1), "T5: worker 1 entered");
    check(rig.coord->request(p2).requestId == 2, "T5: request 2");
    check(rig.coord->request(p3).requestId == 3, "T5: request 3");
    check(rig.coord->request(p4).requestId == 4, "T5: request 4");
    flatIs(rig, {"T1:superseded", "T2:superseded", "T3:superseded"}, "T5 before the release");
    check(rig.coord->checkingProvider() == std::optional<std::string>(p4), "T5: the latest request is the intent");

    gate1.set();
    check(idle(rig), "T5: the chain ends");
    flatIs(rig, {"T1:superseded", "T2:superseded", "T3:superseded", "T4:report"}, "T5 final");
    check(rig.port.calls() == 2 && rig.port.providers() == std::vector<std::string> {p1, p4}, "T5: only requests 1 and 4 reached the port");
    check(rig.port.maxConcurrent() == 1, "T5: never two discover calls at once");
    for (std::uint64_t id = 1; id <= 4; ++id) check(rig.log.terminalsOf(id) == 1, "T5: one terminal for id " + std::to_string(id));
    check(rig.coord->view(p4).state == ConnectionState::Report, "T5: view(p4) is the Report");
    check(rig.coord->view(p2).state == ConnectionState::NotChecked && rig.coord->view(p3).state == ConnectionState::NotChecked,
        "T5: requests that never ran left no record");
    busyContinuous(rig, "T5");
}

// ---- delivery (D1) -------------------------------------------------------------------------------------------------

void postModeCase(ManualPost::Mode mode, const std::string& name)
{
    Rig rig;
    rig.post.setMode(mode);
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, name + ": request accepted");
    // The owner scheduler ONLY: periodic pump, no new request/cancel/select.
    check(idle(rig), name + ": the request finished through the periodic pump alone");
    flatIs(rig, {"T1:report"}, name);
    const auto view = rig.coord->view(p);
    check(view.state == ConnectionState::Report && view.modelCount == 2, name + ": the report is published");
    check(!rig.coord->busy() && rig.coord->phase() == Phase::Idle, name + ": idle at the end");
    check(rig.post.calls() >= 1, name + ": the worker did attempt a notification");
    check(rig.port.calls() == 1 && rig.port.maxConcurrent() == 1, name + ": one discover call");
    if (mode == ManualPost::Mode::Inline) {
        check(rig.coord->ignoredWrongThreadPokes() >= 1, name + ": the inline poke ran on the worker thread and was ignored");
    }
    if (mode == ManualPost::Mode::Throw) {
        check(!anyContains(viewStrings(view), ManualPost::kThrowSentinel) && !anyContains(rig.log.flat, ManualPost::kThrowSentinel),
            name + ": the exception text of Post is nowhere");
    }
    busyContinuous(rig, name);
}

void postAcceptedAndLate()
{
    Rig rig;
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "post accept: request");
    check(waitQueued(rig), "post accept: the worker queued its poke");
    check(rig.post.queued() == 1 && rig.coord->busy() && rig.log.flat.empty(), "post accept: exactly one poke, nothing collected yet");
    check(rig.post.drain() == 1, "post accept: the poke runs on the owner thread");
    flatIs(rig, {"T1:report"}, "post accept: the POKE alone (no pump call) finished the request");
    check(!rig.coord->busy(), "post accept: idle after the poke");

    // A late and an extra poke after the completion was collected.
    Rig other;
    const auto q = other.catalog.add("q");
    check(other.coord->request(q).requestId == 1, "late poke: request");
    check(waitQueued(other), "late poke: the worker queued its poke");
    std::function<void()> poke = other.post.takeOne();
    check(static_cast<bool>(poke), "late poke: a queued poke was taken");
    std::function<void()> extra = poke;
    other.coord->pump();   // the owner collected first
    flatIs(other, {"T1:report"}, "late poke after the pump");
    const std::size_t notes = other.log.notes.size();
    if (poke) poke();
    if (extra) extra();
    check(other.log.notes.size() == notes && other.coord->view(q).state == ConnectionState::Report,
        "late poke: a late and an extra poke change nothing and notify nothing");
}

void postForeignThread()
{
    Rig rig;
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "foreign poke: request");
    check(waitQueued(rig), "foreign poke: the worker queued its poke");
    std::function<void()> poke = rig.post.takeOne();
    if (!poke) {
        check(false, "foreign poke: no poke to run");
        return;
    }
    std::thread foreign(poke);
    foreign.join();
    check(rig.coord->ignoredWrongThreadPokes() == 1, "foreign poke: counted as ignored");
    check(rig.coord->busy() && rig.log.flat.empty(), "foreign poke: it collected nothing itself");
    check(idle(rig), "foreign poke: the owner pump finishes the request");
    flatIs(rig, {"T1:report"}, "foreign poke");
}

void teardownWithQueuedPoke()
{
    Rig rig;
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "teardown: request");
    check(rig.port.waitCalls(1), "teardown: worker entered");
    // Wait (without pumping) until the worker published and queued its poke.
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (rig.post.queued() < 1 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    check(rig.post.queued() == 1, "teardown: the poke is queued");
    const std::size_t notes = rig.log.notes.size();
    rig.log.watch = nullptr;
    rig.coord.reset();
    check(rig.port.concurrent() == 0 && rig.port.finished() == 1, "teardown: the worker was joined");
    check(rig.log.notes.size() == notes, "teardown: destruction notified nobody");
    check(rig.post.drain() == 1, "teardown: the queued poke is still there");
    check(rig.log.notes.size() == notes, "teardown: running it after destruction does nothing");
}

// ---- shutdown ------------------------------------------------------------------------------------------------------

void shutdownWorkerInPort()
{
    Latch never;
    std::atomic<int> seen {-1};   // the WaitResult the fake port actually observed
    Rig rig;
    ReleaseOnExit release {{&never}};
    rig.port.setBehavior([&](int, const ai::application::ModelDiscoveryRequest& request) {
        seen.store(static_cast<int>(rig.holdOrStop(never, request.stop, "never (port)")));   // never released by the test
        return okResult(request);
    });
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "shutdown in port: request");
    check(rig.port.waitCalls(1), "shutdown in port: worker is inside the port");
    const std::size_t notes = rig.log.notes.size();
    rig.log.watch = nullptr;
    rig.coord.reset();
    check(rig.port.concurrent() == 0 && rig.port.finished() == 1, "shutdown in port: the worker was joined");
    check(seen.load() == static_cast<int>(WaitResult::Stopped),
        "shutdown in port: the fake saw stop_requested and ended by Stopped (not by a release, not by the budget)");
    check(rig.log.notes.size() == notes, "shutdown in port: no notification");
    rig.post.drain();
    check(rig.log.notes.size() == notes, "shutdown in port: a late poke does nothing");
    check(rig.audit("shutdown in port") == 0, "shutdown in port: the final audit after the join found no fixture fault");
}

void shutdownWorkerInPost_pumpJoins()
{
    Latch postGate;
    Rig rig;
    ReleaseOnExit release {{&postGate}};
    rig.post.blockOn(&postGate);
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "worker in post: request");
    check(released(rig.post.entered().wait()), "worker in post: the worker published its result and is inside Post");
    // An INDEPENDENT bounded release, not the blocked owner.
    std::thread releaser([&] {
        std::this_thread::sleep_for(50ms);
        postGate.set();
    });
    const auto start = std::chrono::steady_clock::now();
    rig.coord->pump();   // collect joins a worker that may still be leaving Post
    const auto elapsed = std::chrono::steady_clock::now() - start;
    releaser.join();
    check(elapsed < 8s, "worker in post: the owner's join did not wait for an owner action");
    flatIs(rig, {"T1:report"}, "worker in post");
    check(!rig.coord->busy(), "worker in post: finished");
    check(rig.post.blockResult() == static_cast<int>(WaitResult::Released),
        "worker in post: Post was left because the independent releaser released it (not because its budget ran out)");
    check(rig.audit("worker in post") == 0, "worker in post: the final audit after the join found no fixture fault");
}

void shutdownWorkerInPost_destructor()
{
    Latch postGate;
    Rig rig;
    ReleaseOnExit release {{&postGate}};
    rig.post.blockOn(&postGate);
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "destructor in post: request");
    check(released(rig.post.entered().wait()), "destructor in post: the worker is inside Post");
    std::thread releaser([&] {
        std::this_thread::sleep_for(50ms);
        postGate.set();
    });
    const std::size_t notes = rig.log.notes.size();
    rig.log.watch = nullptr;
    const auto start = std::chrono::steady_clock::now();
    rig.coord.reset();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    releaser.join();
    check(elapsed < 8s, "destructor in post: the destructor joined without waiting for an owner dispatch");
    check(rig.post.blockResult() == static_cast<int>(WaitResult::Released),
        "destructor in post: Post was left because the independent releaser released it (not because its budget ran out)");
    check(rig.log.notes.size() == notes, "destructor in post: no notification");
    rig.post.drain();   // the poke the worker queued after the release
    check(rig.log.notes.size() == notes, "destructor in post: the late poke does nothing");
    check(rig.audit("destructor in post") == 0, "destructor in post: the final audit after the join found no fixture fault");
}

// ---- ordered event stream ------------------------------------------------------------------------------------------

/// Waits until the worker has published its result (it calls Post right after), WITHOUT collecting it.
bool workerPublished(Rig& rig, int posts = 1)
{
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (rig.post.calls() < posts) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

void orderTerminalThenRefusal()
{
    Rig rig;
    rig.post.setMode(ManualPost::Mode::Reject);
    const auto p1 = rig.catalog.add("p1");
    const auto p2 = rig.catalog.add("p2");
    check(rig.coord->request(p1).requestId == 1, "order a: request 1");
    check(workerPublished(rig), "order a: worker 1 published");
    std::optional<ai::application::MutationScope> scope;
    check(!rig.catalog.service.openMutationScope(scope, p2).has_value(), "order a: a scope of p2 is open");
    const auto refused = rig.coord->request(p2);
    check(refused.requestId == 0 && refused.refusal.has_value() && refused.refusal->code == "provider.config_busy" &&
              refused.refusal->providerId == p2,
        "order a: request 2 is refused as busy, with id 0");
    flatIs(rig, {"T1:report", "R:" + p2 + ":provider.config_busy"}, "order a (terminal of the collect BEFORE the refusal of the entry)");
    check(rig.log.notes.size() == 2 && rig.log.notes.back().events.size() == 2, "order a: both events are in ONE notification, in one stream");
    scope.reset();
    check(rig.log.terminalCount() == 1, "order a: no terminal for the refused id");
}

void orderTerminalThenThreadStartFailure()
{
    int spawns = 0;
    Coordinator::Options options;
    options.spawn = [&spawns](std::function<void(std::stop_token)> body) {
        if (++spawns == 2) throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
        return std::jthread(std::move(body));
    };
    Rig rig(std::move(options));
    rig.post.setMode(ManualPost::Mode::Reject);
    const auto p1 = rig.catalog.add("p1");
    const auto p2 = rig.catalog.add("p2");
    check(rig.coord->request(p1).requestId == 1, "order b: request 1");
    check(workerPublished(rig), "order b: worker 1 published");
    const auto second = rig.coord->request(p2);
    check(second.requestId == 2, "order b: request 2 was accepted (it then failed to start)");
    flatIs(rig, {"T1:report", "T2:error:provider.thread_start_failed"}, "order b");
    check(!rig.coord->busy() && rig.coord->phase() == Phase::Idle, "order b: a failed start does not leave the intent Checking");
    const auto view = rig.coord->view(p2);
    check(view.state == ConnectionState::Error && view.errorCode == "provider.thread_start_failed", "order b: view(p2) is the start failure");
    check(rig.log.terminalsOf(1) == 1 && rig.log.terminalsOf(2) == 1, "order b: one terminal per accepted id");
    // The coordinator is still usable after the failure.
    check(rig.coord->request(p2).requestId == 3 && idle(rig), "order b: a later request works");
    check(rig.coord->view(p2).state == ConnectionState::Report, "order b: and ends as a report");
}

void spawnNonJoinable()
{
    Coordinator::Options options;
    options.spawn = [](std::function<void(std::stop_token)>) { return std::jthread(); };
    Rig rig(std::move(options));
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "non-joinable spawn: request accepted");
    flatIs(rig, {"T1:error:provider.thread_start_failed"}, "non-joinable spawn");
    check(!rig.coord->busy() && rig.port.calls() == 0, "non-joinable spawn: nothing is running, nothing hangs in Checking");
}

void observerReentrancy()
{
    Latch gate2;
    Rig rig;
    ReleaseOnExit release {{&gate2}};
    rig.port.setBehavior([&](int call, const ai::application::ModelDiscoveryRequest& request) {
        if (call == 2) static_cast<void>(rig.hold(gate2, "gate2"));   // the nested request stays running until the test releases it
        return okResult(request);
    });
    rig.post.setMode(ManualPost::Mode::Reject);
    const auto p1 = rig.catalog.add("p1");
    const auto p2 = rig.catalog.add("p2");
    bool reentered = false;
    std::uint64_t nestedId = 0;
    Coordinator::Notification saved;
    rig.log.hook = [&](const Coordinator::Notification& note) {
        for (const auto& event : note.events) {
            const auto* terminal = std::get_if<Coordinator::TerminalEvent>(&event);
            if (terminal != nullptr && terminal->kind == TK::Report && !reentered) {
                reentered = true;
                saved = note;
                nestedId = rig.coord->request(p2).requestId;   // re-entrant: a full entry inside the callback
                rig.coord->select(p1);
                rig.coord->cancel();                           // and cancel of what it just started
            }
        }
    };
    check(rig.coord->request(p1).requestId == 1, "reentrancy: request 1");
    check(workerPublished(rig), "reentrancy: worker 1 published");
    rig.coord->pump();   // collect -> Report(1) -> the Observer calls back in
    check(reentered && nestedId == 2, "reentrancy: the nested request was accepted from inside the Observer");
    gate2.set();
    check(idle(rig), "reentrancy: everything drains");
    flatIs(rig, {"T1:report", "T2:cancelled"}, "reentrancy");
    check(rig.log.terminalsOf(1) == 1 && rig.log.terminalsOf(2) == 1, "reentrancy: one terminal per id");
    check(rig.coord->view(p2).state == ConnectionState::Cancelled && rig.coord->view(p1).state == ConnectionState::Report,
        "reentrancy: final states are consistent");
    // The payload of the first notification stays valid and complete after everything changed.
    check(saved.events.size() == 1 && Coordinator::ConnectionEvent(saved.events[0]).index() == 0 && !saved.viewsChanged.empty() && saved.viewsChanged[0] == p1,
        "reentrancy: the owned payload of the notification that triggered the callback is intact after everything changed");
    check(rig.port.maxConcurrent() == 1, "reentrancy: at most one discover call at a time");
}

void observerThrows()
{
    Rig rig;
    rig.log.hook = [](const Coordinator::Notification&) { throw std::runtime_error("OBSERVER-SENTINEL"); };
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "observer throws: the request is accepted anyway");
    check(idle(rig), "observer throws: the request still finishes");
    check(rig.coord->view(p).state == ConnectionState::Report, "observer throws: the state is final and correct");
    check(rig.coord->observerFailures() >= 2, "observer throws: the failures are counted");
    check(rig.coord->request(p).requestId == 2 && idle(rig), "observer throws: later entries keep working");
}

void destroyFromObserver()
{
    Latch never;
    std::atomic<int> seen {-1};
    Rig rig;
    ReleaseOnExit release {{&never}};
    rig.port.setBehavior([&](int, const ai::application::ModelDiscoveryRequest& request) {
        seen.store(static_cast<int>(rig.holdOrStop(never, request.stop, "never (destroy from observer)")));
        return okResult(request);
    });
    bool destroyed = false;
    rig.log.hook = [&](const Coordinator::Notification&) {
        if (destroyed) return;
        destroyed = true;
        rig.log.watch = nullptr;
        rig.coord.reset();   // the coordinator is destroyed while its own entry is calling the Observer
    };
    const auto p = rig.catalog.add("p");
    const auto admission = rig.coord->request(p);
    check(admission.requestId == 1 && destroyed && rig.coord == nullptr, "destroy from observer: destroyed inside the callback, the call returned");
    check(rig.port.concurrent() == 0 && rig.port.finished() == 1, "destroy from observer: the worker was stopped and joined");
    check(seen.load() == static_cast<int>(WaitResult::Stopped),
        "destroy from observer: the fake saw stop_requested and ended by Stopped (not by a release, not by the budget)");
    const std::size_t notes = rig.log.notes.size();
    rig.post.drain();
    check(rig.log.notes.size() == notes && notes == 1, "destroy from observer: no further Observer call");
    check(rig.audit("destroy from observer") == 0, "destroy from observer: the final audit after the join found no fixture fault");
}

// ---- freshness, refusals and the view table ------------------------------------------------------------------------

void ruleP_afterMutation()
{
    // (a) edit before the worker starts: covered by the pending-stale case below. (z) edit after admission, report and error.
    for (int variant = 0; variant < 2; ++variant) {
        Latch gate;
        Rig rig;
        ReleaseOnExit release {{&gate}};
        rig.port.setBehavior([&](int, const ai::application::ModelDiscoveryRequest& request) {
            static_cast<void>(rig.hold(gate, "gate"));
            if (variant == 1) return errorResult("credential.missing", "SECRET-MESSAGE-P");
            return okResult(request);
        });
        const auto p = rig.catalog.add("p");
        const std::string name = variant == 0 ? "P report" : "P error";
        check(rig.coord->request(p).requestId == 1, name + ": request");
        check(rig.port.waitCalls(1), name + ": admitted (worker inside the port)");
        rig.catalog.rename(p, "p-edited");   // the admitted request is NOT recalled; its publication must be dropped
        gate.set();
        check(idle(rig), name + ": the request finishes");
        flatIs(rig, {"T1:stale"}, name);
        const auto view = rig.coord->view(p);
        check(view.state == ConnectionState::Stale && view.models.empty() && view.rawModelIds.empty() && view.errorCode.empty(),
            name + ": no old list, no error text is shown as current");
        check(rig.port.finished() == 1, name + ": the request had really been sent and was not recalled");
    }
}

void ruleP_busyAtCompletion()
{
    Latch gate;
    Rig rig;
    ReleaseOnExit release {{&gate}};
    rig.port.setBehavior([&](int, const ai::application::ModelDiscoveryRequest& request) {
        static_cast<void>(rig.hold(gate, "gate"));
        return okResult(request);
    });
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1, "P busy: request");
    check(rig.port.waitCalls(1), "P busy: admitted");
    std::optional<ai::application::MutationScope> scope;
    check(!rig.catalog.service.openMutationScope(scope, p).has_value(), "P busy: a mutation is open");
    gate.set();
    check(rig.port.waitCalls(1) && pumpUntil(rig, [&] { return !rig.coord->busy(); }), "P busy: completion collected while the scope is open");
    flatIs(rig, {"T1:busy"}, "P busy");
    scope.reset();
    check(rig.coord->view(p).state == ConnectionState::Stale, "P busy: after the scope closed the record reads as Stale");
}

void pendingStaleAtHandoff()
{
    Latch gate1;
    Rig rig;
    ReleaseOnExit release {{&gate1}};
    rig.port.setBehavior([&](int call, const ai::application::ModelDiscoveryRequest& request) {
        if (call == 1) static_cast<void>(rig.hold(gate1, "gate1"));
        return okResult(request);
    });
    const auto p1 = rig.catalog.add("p1");
    const auto p2 = rig.catalog.add("p2");
    check(rig.coord->request(p1).requestId == 1, "stale pending: request 1");
    check(rig.port.waitCalls(1), "stale pending: worker 1 entered");
    check(rig.coord->request(p2).requestId == 2, "stale pending: request 2 pending");
    rig.catalog.rename(p2, "renamed");   // NO revalidate: the signal is "missed"
    gate1.set();
    check(idle(rig), "stale pending: the handoff happens");
    flatIs(rig, {"T1:superseded", "T2:stale"}, "stale pending");
    check(rig.port.calls() == 1, "stale pending: the pending request was not sent");
    busyContinuous(rig, "stale pending");
}

void independentProviders()
{
    Rig rig;
    const auto a = rig.catalog.add("a");
    const auto b = rig.catalog.add("b");
    check(rig.coord->request(a).requestId == 1 && idle(rig), "independent: A checked");
    check(rig.coord->request(b).requestId == 2 && idle(rig), "independent: B checked");
    check(rig.coord->view(a).state == ConnectionState::Report && rig.coord->view(b).state == ConnectionState::Report, "independent: both reports");
    rig.catalog.rename(a, "a2");
    check(rig.coord->view(a).state == ConnectionState::Stale && rig.coord->view(a).models.empty() && rig.coord->view(a).rawModelIds.empty(),
        "independent: after a mutation of A its report is Stale and hides the list");
    const auto vb = rig.coord->view(b);
    check(vb.state == ConnectionState::Report && vb.modelCount == 2 && vb.rawModelIds.size() == 2, "independent: B's report is untouched");
}

void exceptionAndErrorsFromPort()
{
    Rig rig;
    rig.port.setBehavior([](int call, const ai::application::ModelDiscoveryRequest& request) -> ai::common::Result<ai::application::ModelDiscoveryReport> {
        if (call == 1) throw std::runtime_error("EXC-SENTINEL-55");
        if (call == 2) return errorResult("credential.missing", "SECRET-MESSAGE-XYZ");
        if (call == 3) return errorResult("provider.config_changed", "x");
        return okResult(request);
    });
    const auto p = rig.catalog.add("p");
    check(rig.coord->request(p).requestId == 1 && idle(rig), "port errors: exception request");
    check(rig.coord->request(p).requestId == 2 && idle(rig), "port errors: credential.missing request");
    check(rig.coord->request(p).requestId == 3 && idle(rig), "port errors: adapter config_changed request");
    flatIs(rig, {"T1:error:provider.unexpected_failure", "T2:error:credential.missing", "T3:stale"}, "port errors");
    check(!anyContains(rig.log.flat, "EXC-SENTINEL-55") && !anyContains(rig.log.flat, "SECRET-MESSAGE-XYZ"), "port errors: no sentinel in the events");
    check(rig.coord->view(p).state == ConnectionState::Stale, "port errors: the last record is the stale one");
    // A fresh run: error shapes in the view.
    rig.port.setBehavior([](int, const ai::application::ModelDiscoveryRequest&) {
        return errorResult("credential.missing", "SECRET-MESSAGE-XYZ");
    });
    check(rig.coord->request(p).requestId == 4 && idle(rig), "port errors: another credential.missing");
    const auto view = rig.coord->view(p);
    check(view.state == ConnectionState::Error && view.errorCode == "credential.missing" &&
              view.errorText == "No credential is stored for this provider." && view.requestId == 4,
        "port errors: the view of an operational error");
    check(!anyContains(viewStrings(view), "SECRET-MESSAGE-XYZ"), "port errors: the message is nowhere in the view");
}

void refusalTable()
{
    // (1) a busy scope, no record yet.
    {
        Rig rig;
        const auto p = rig.catalog.add("p");
        std::optional<ai::application::MutationScope> scope;
        check(!rig.catalog.service.openMutationScope(scope, p).has_value(), "refusal 1: scope open");
        const auto admission = rig.coord->request(p);
        check(admission.requestId == 0 && admission.refusal.has_value() && admission.refusal->code == "provider.config_busy", "refusal 1: refused as busy");
        flatIs(rig, {"R:" + p + ":provider.config_busy"}, "refusal 1");
        auto view = rig.coord->view(p);
        check(view.state == ConnectionState::NotChecked && view.refusal.has_value() && view.refusal->code == "provider.config_busy" && !view.refusal->retryable,
            "refusal 1: not_checked + a refusal that is not retryable while the scope is open");
        scope.reset();
        view = rig.coord->view(p);
        check(view.state == ConnectionState::NotChecked && view.refusal.has_value() && view.refusal->retryable,
            "refusal 1: after the scope closed the refusal says a retry may succeed");
        check(rig.coord->request(p).requestId == 1, "refusal 1: and the retry is accepted");
        check(!rig.coord->view(p).refusal.has_value() && rig.coord->view(p).state == ConnectionState::Checking,
            "refusal 1: an accepted request clears the refusal and shows Checking");
        check(idle(rig), "refusal 1: finishes");
    }
    // (2) a prior report, then a busy scope.
    {
        Rig rig;
        const auto p = rig.catalog.add("p");
        check(rig.coord->request(p).requestId == 1 && idle(rig), "refusal 2: a first report");
        check(rig.coord->view(p).state == ConnectionState::Report && rig.coord->view(p).rawModelIds.size() == 2, "refusal 2: fresh report");
        std::optional<ai::application::MutationScope> scope;
        check(!rig.catalog.service.openMutationScope(scope, p).has_value(), "refusal 2: scope open");
        check(rig.coord->request(p).requestId == 0, "refusal 2: refused");
        auto view = rig.coord->view(p);
        check(view.state == ConnectionState::Busy && view.models.empty() && view.rawModelIds.empty() && view.refusal.has_value() && !view.refusal->retryable,
            "refusal 2: while the mutation is open the view is Busy (the old list is hidden), refusal not retryable");
        scope.reset();
        view = rig.coord->view(p);
        check(view.state == ConnectionState::Stale && view.models.empty() && view.refusal.has_value() && view.refusal->retryable,
            "refusal 2: after the mutation passed the view is Stale and the refusal retryable");
    }
    // (3) not found: a refusal, never a record.
    {
        Rig rig;
        const auto p = rig.catalog.add("p");
        const auto admission = rig.coord->request("no-such-provider");
        check(admission.requestId == 0 && admission.refusal.has_value() && admission.refusal->code == "provider.not_found", "refusal 3: not found");
        const auto view = rig.coord->view("no-such-provider");
        check(view.state == ConnectionState::NotChecked && view.refusal.has_value() && view.refusal->code == "provider.not_found" && !view.refusal->retryable,
            "refusal 3: not_checked with the refusal");
        check(rig.coord->view(p).state == ConnectionState::NotChecked && !rig.coord->view(p).refusal.has_value(), "refusal 3: other providers are unaffected");
        check(rig.log.terminalCount() == 0, "refusal 3: no terminal for an id 0");
    }
    // (4) a storage error is a refusal, not a success and not "no models".
    {
        Rig rig;
        const auto p = rig.catalog.add("p");
        rig.catalog.providers.failReads = true;
        const auto admission = rig.coord->request(p);
        rig.catalog.providers.failReads = false;
        check(admission.requestId == 0 && admission.refusal.has_value() && admission.refusal->code == "provider.storage_error", "refusal 4: storage error");
        const auto view = rig.coord->view(p);
        check(view.state == ConnectionState::NotChecked && view.modelCount == 0 && view.refusal.has_value() && view.refusal->code == "provider.storage_error",
            "refusal 4: the view shows the refusal, not an empty list");
        check(!anyContains(viewStrings(view), "STORAGE-DIAGNOSTIC-TEXT") && !anyContains(rig.log.flat, "STORAGE-DIAGNOSTIC-TEXT"), "refusal 4: the repository text is nowhere");
    }
    // (5) the same provider is being checked and a request is refused.
    {
        Latch gate;
        Rig rig;
        ReleaseOnExit release {{&gate}};
        rig.port.setBehavior([&](int, const ai::application::ModelDiscoveryRequest& request) {
            static_cast<void>(rig.hold(gate, "gate"));
            return okResult(request);
        });
        const auto p = rig.catalog.add("p");
        check(rig.coord->request(p).requestId == 1, "refusal 5: request 1");
        check(rig.port.waitCalls(1), "refusal 5: running");
        std::optional<ai::application::MutationScope> scope;
        check(!rig.catalog.service.openMutationScope(scope, p).has_value(), "refusal 5: scope open");
        check(rig.coord->request(p).requestId == 0, "refusal 5: refused while checking");
        const auto view = rig.coord->view(p);
        check(view.state == ConnectionState::Checking && view.refusal.has_value() && view.refusal->code == "provider.config_busy",
            "refusal 5: still Checking, the refusal is visible next to it");
        check(rig.coord->checkingProvider() == std::optional<std::string>(p) && rig.coord->busy(), "refusal 5: the refusal did not touch the running intent");
        scope.reset();
        gate.set();
        check(idle(rig), "refusal 5: the first request ends");
        flatIs(rig, {"R:" + p + ":provider.config_busy", "T1:stale"}, "refusal 5 (the scope moved the epoch: the report is dropped)");
    }
    // (6) the refusal ring (16) never evicts an outcome.
    {
        Rig rig;
        const auto p = rig.catalog.add("p");
        check(rig.coord->request(p).requestId == 1 && idle(rig), "ring: a report for p");
        for (int i = 0; i < 20; ++i) check(rig.coord->request("x" + std::to_string(i)).requestId == 0, "ring: refusal " + std::to_string(i));
        const auto view = rig.coord->view(p);
        check(view.state == ConnectionState::Report && view.modelCount == 2, "ring: the report of p survived 20 refusals of other ids");
        check(!rig.coord->view("x3").refusal.has_value(), "ring: the oldest refusals were evicted (x3)");
        check(rig.coord->view("x4").refusal.has_value() && rig.coord->view("x19").refusal.has_value(), "ring: the newest 16 are kept (x4..x19)");
    }
    // (7) the request counter limit.
    {
        Coordinator::Options options;
        options.firstRequestId = std::numeric_limits<std::uint64_t>::max();
        Rig rig(std::move(options));
        const auto p = rig.catalog.add("p");
        const auto admission = rig.coord->request(p);
        check(admission.requestId == 0 && admission.refusal.has_value() && admission.refusal->code == "provider.request_id_exhausted", "counter: refused at the limit, no wrap");
        const auto view = rig.coord->view(p);
        check(view.refusal.has_value() && view.refusal->code == "provider.request_id_exhausted" && !view.refusal->retryable, "counter: the view says why");
        check(rig.log.terminalCount() == 0 && rig.port.calls() == 0, "counter: no terminal, nothing sent");
    }
    {
        Coordinator::Options options;
        options.firstRequestId = std::numeric_limits<std::uint64_t>::max() - 1;
        Rig rig(std::move(options));
        const auto p = rig.catalog.add("p");
        check(rig.coord->request(p).requestId == std::numeric_limits<std::uint64_t>::max() - 1 && idle(rig), "counter: the last usable id is accepted");
        check(rig.coord->request(p).requestId == 0, "counter: the next request is refused, the id never wraps to 0 or 1");
        check(rig.coord->view(p).state == ConnectionState::Report, "counter: the earlier report is untouched");
    }
}

void selectDoesNotCancel()
{
    Latch gate;
    Rig rig;
    ReleaseOnExit release {{&gate}};
    rig.port.setBehavior([&](int, const ai::application::ModelDiscoveryRequest& request) {
        static_cast<void>(rig.hold(gate, "gate"));
        return okResult(request);
    });
    const auto p1 = rig.catalog.add("p1");
    const auto p2 = rig.catalog.add("p2");
    check(rig.coord->request(p1).requestId == 1, "select: request");
    check(rig.port.waitCalls(1), "select: running");
    rig.coord->select(p2);
    check(rig.log.notes.back().selectionChanged && rig.log.notes.back().events.empty(), "select: a selection notification without events");
    check(rig.coord->phase() == Phase::Checking && rig.coord->view(p1).state == ConnectionState::Checking && rig.coord->view(p2).state == ConnectionState::NotChecked,
        "select: choosing another provider does not cancel the running check");
    gate.set();
    check(idle(rig), "select: the check of p1 finishes");
    flatIs(rig, {"T1:report"}, "select");
}

// ---- controls of the fixture's own auditor -------------------------------------------------------------------------

void fixtureAuditorControls()
{
    Latch never;   // never released
    Latch ready;
    ready.set();
    const std::stop_source prestopped = [] {
        std::stop_source source;
        source.request_stop();
        return source;
    }();

    // The four outcomes of a wait are told apart, and only TimedOut is a fault.
    {
        FaultLog log;
        check(log.waited(never.wait(30ms), "control: never released") == WaitResult::TimedOut, "auditor control: an unreleasable latch times out");
        check(log.count() == 1 && log.snapshot()[0] == "control: never released", "auditor control: exactly one local record with the exact text");
        FaultLog quiet;
        check(quiet.waited(never.waitOrStop(prestopped.get_token(), 30ms), "q") == WaitResult::Stopped && quiet.count() == 0,
            "auditor control: a pre-requested stop is Stopped and not a fault");
        check(quiet.waited(ready.wait(30ms), "q") == WaitResult::Released && quiet.count() == 0, "auditor control: an ordinary release is Released and not a fault");
        check(quiet.waited(ready.waitOrStop(prestopped.get_token(), 30ms), "q") == WaitResult::Released && quiet.count() == 0,
            "auditor control: a release wins over a stop requested at the same time");
        check(quiet.waited(never.waitOrStop(std::stop_token {}, 30ms), "q") == WaitResult::TimedOut && quiet.count() == 1,
            "auditor control: a stop-aware wait whose stop never comes times out and is a fault");
    }
    // A Post whose block budget runs out is recorded, and Post then goes on as a normal delivery.
    {
        ManualPost post;
        FaultLog postLog;
        Latch neverPost;
        post.setFaultLog(&postLog);
        post.blockOn(&neverPost);
        post.setBlockBudget(30ms);
        const bool accepted = post([] {});
        check(accepted && post.queued() == 1 && post.blockResult() == static_cast<int>(WaitResult::TimedOut),
            "auditor control: after its budget a blocked Post continued, and its result says TimedOut");
        check(postLog.count() == 1 && postLog.snapshot()[0] == "ManualPost: the block latch was not released within the budget",
            "auditor control: the Post budget fault is recorded with the exact text");
    }
    // End to end: a fault written by a WORKER thread is seen by the audit after the join; the audit is idempotent and the
    // process-wide aggregate is not touched by the control.
    {
        Latch neverGate;
        Rig rig;
        rig.port.setBehavior([&](int, const ai::application::ModelDiscoveryRequest& request) {
            rig.hold(neverGate, "control gate", 30ms);   // times out by design
            return okResult(request);
        });
        const std::size_t globalBefore = fixtureFaults().count();
        const auto p = rig.catalog.add("p");
        check(rig.coord->request(p).requestId == 1 && idle(rig), "auditor control: the request with a timing-out port behaviour still finishes");
        FaultLog sink;
        check(rig.audit("auditor control", sink) == 1, "auditor control: the audit after the join found exactly the one fault");
        check(sink.count() == 1 && sink.snapshot()[0] == "auditor control: timed out waiting for latch 'control gate'",
            "auditor control: the audit reported the exact fault into the given sink");
        check(rig.audit("again", sink) == 0 && sink.count() == 1, "auditor control: a second audit reports nothing more");
        check(fixtureFaults().count() == globalBefore, "auditor control: the process-wide aggregate was not touched");
    }
}

void idleEntriesAreSilent()
{
    Rig rig;
    check(!rig.coord->cancel(), "idle: cancel is false");
    rig.coord->pump();
    check(rig.log.notes.empty(), "idle: cancel and pump notify nobody");
    check(rig.coord->phase() == Phase::Idle && !rig.coord->busy() && !rig.coord->checkingProvider().has_value(), "idle: reads");
    rig.coord->revalidate();
    check(rig.log.notes.size() == 1 && rig.log.notes[0].allViewsMayDiffer && rig.log.notes[0].events.empty(), "idle: revalidate says that views may differ, with no events");
}

}  // namespace

int main()
{
    try {
        traceT1_supersedeThenCancelPending();
        traceT2_invalidatePending();
        traceT3_cancelThenRequestSameProvider();
        traceT5_threePending();
        postModeCase(ManualPost::Mode::Reject, "post reject");
        postModeCase(ManualPost::Mode::Throw, "post throw");
        postModeCase(ManualPost::Mode::Inline, "post inline");
        postAcceptedAndLate();
        postForeignThread();
        teardownWithQueuedPoke();
        shutdownWorkerInPort();
        shutdownWorkerInPost_pumpJoins();
        shutdownWorkerInPost_destructor();
        orderTerminalThenRefusal();
        orderTerminalThenThreadStartFailure();
        spawnNonJoinable();
        observerReentrancy();
        observerThrows();
        destroyFromObserver();
        ruleP_afterMutation();
        ruleP_busyAtCompletion();
        pendingStaleAtHandoff();
        independentProviders();
        exceptionAndErrorsFromPort();
        refusalTable();
        selectDoesNotCancel();
        idleEntriesAreSilent();
        fixtureAuditorControls();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        std::cout << "checks=" << checks << " failures=" << failures << '\n';
        return 3;
    }
    // Every fixture fault recorded by an audit (including the teardown audit of every Rig) is a failure.
    const std::vector<std::string> faults = fixtureFaults().take();
    for (const std::string& fault : faults) check(false, "fixture fault: " + fault);
    std::cout << "fixture-faults=" << faults.size() << '\n';
    std::cout << "checks=" << checks << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
