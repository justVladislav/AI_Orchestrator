// L1-3a: ProviderConfigGate / MutationScope (the change-detection primitive of design section 3.5, rule M).
// Application-only: no Qt, no curl, no SQL, no network, no secrets. Every expected value is written out by hand.
// Same harness as ProviderEndpoint_tests: its own check() with a failure counter and a real non-zero exit code (assert()
// is not used, so the checks cannot disappear in another build type). Multi-thread scenarios are synchronised by stage
// with mutex/condition_variable flags, never by sleeping for an exact time; every wait is bounded, the helper threads
// are always released and joined (RAII), and a process-wide watchdog ends the run with exit code 2 if a gate bug ever
// blocks a direct call (a blocked direct call cannot be timed out from the inside).
//
// Exit codes: 0 all passed, 1 a check failed, 2 watchdog (something blocked).

#include "ai/application/catalog/ProviderCatalogTypes.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using namespace ai::application;
namespace pg = ai::application::provider_gate;
using namespace std::chrono_literals;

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

std::string show(const GateState& state)
{
    return "(" + std::to_string(state.epoch) + "," + std::to_string(state.mutating) + ")";
}

void checkState(const GateState& actual, std::uint64_t epoch, std::uint32_t mutating, const std::string& what)
{
    const GateState expected {epoch, mutating};
    check(actual == expected, what + ": expected " + show(expected) + ", got " + show(actual));
}

// A one-shot event with a bounded wait.
class Flag {
public:
    void set()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            set_ = true;
        }
        cv_.notify_all();
    }
    [[nodiscard]] bool wait(std::chrono::milliseconds limit = 5000ms)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, limit, [this] { return set_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool set_ {false};
};

// Releases the helper threads (so none waits for a flag nobody will set) and joins them, also when a test throws.
class ThreadSet {
public:
    ThreadSet() = default;
    ThreadSet(const ThreadSet&) = delete;
    ThreadSet& operator=(const ThreadSet&) = delete;
    ~ThreadSet()
    {
        for (Flag* flag : releases_) flag->set();
        for (std::thread& thread : threads_) {
            if (thread.joinable()) thread.join();
        }
    }
    void addRelease(Flag& flag) { releases_.push_back(&flag); }
    void start(std::thread thread) { threads_.push_back(std::move(thread)); }

private:
    std::vector<Flag*> releases_;
    std::vector<std::thread> threads_;
};

// ---- initial state, read, arithmetic ------------------------------------------------------------------------------

void testInitialAndReadIdempotence()
{
    ProviderConfigGate gate;
    checkState(gate.read("openai"), 0, 0, "a never-seen provider is (0,0)");
    checkState(gate.read("openai"), 0, 0, "reading again changes nothing");
    checkState(gate.read("openai"), 0, 0, "reading a third time changes nothing");
    checkState(gate.read(""), 0, 0, "the empty id is just another id");
    check(gate.read("a") == gate.read("a"), "two reads with no mutation compare equal");
    check(!(GateState {1, 0} == GateState {0, 0}), "states differing only in the epoch are different");
    check(!(GateState {0, 1} == GateState {0, 0}), "states differing only in the mutating count are different");
    check(!(GateState {1, 0} == GateState {0, 1}), "swapped parts are different");
    check(GateState {3, 2} == GateState {3, 2}, "equal pairs compare equal");
}

void testWordArithmetic()
{
    check(pg::kMutatingMax == 65535u, "mutating capacity is 65 535 (16 bits)");
    check(pg::kEpochMax == 281474976710655ull, "epoch capacity is 2^48 - 1");
    check(pg::pack(GateState {0, 0}) == 0u, "pack (0,0)");
    check(pg::pack(GateState {1, 1}) == 65537u, "pack (1,1) = 1*65536 + 1");
    check(pg::pack(GateState {0, 65535}) == 65535u, "pack (0,65535) stays in the low bits");
    check(pg::pack(GateState {pg::kEpochMax, 65535}) == 0xFFFFFFFFFFFFFFFFull, "pack of the maximum is all ones");
    check(pg::unpack(65537u) == (GateState {1, 1}), "unpack 65537 = (1,1)");
    check(pg::unpack(0xFFFFFFFFFFFFFFFFull) == (GateState {pg::kEpochMax, 65535}), "unpack of all ones");
    check(pg::unpack(65536u) == (GateState {1, 0}), "the low 16 bits are the counter, the rest the epoch");

    // open: (epoch+1, mutating+1)
    check(pg::wordAfterOpen(0) == std::optional<std::uint64_t> {65537u}, "open (0,0) -> (1,1)");
    check(pg::wordAfterOpen(pg::pack({1, 1})) == std::optional<std::uint64_t> {pg::pack({2, 2})}, "open (1,1) -> (2,2)");
    // close: (epoch+1, mutating-1)
    check(pg::wordAfterClose(pg::pack({2, 2})) == std::optional<std::uint64_t> {pg::pack({3, 1})}, "close (2,2) -> (3,1)");
    check(pg::wordAfterClose(pg::pack({3, 1})) == std::optional<std::uint64_t> {pg::pack({4, 0})}, "close (3,1) -> (4,0)");
    check(!pg::wordAfterClose(0).has_value(), "close with no open scope is refused (never underflows)");
    check(!pg::wordAfterClose(pg::pack({7, 0})).has_value(), "close at (7,0) is refused");

    // mutating never carries into the epoch
    check(!pg::wordAfterOpen(pg::pack({5, 65535})).has_value(), "open at mutating=65535 is refused, no carry into the epoch");
    check(pg::wordAfterOpen(pg::pack({0, 65534})) == std::optional<std::uint64_t> {pg::pack({1, 65535})},
        "open at mutating=65534 reaches 65535 exactly");

    // epoch never wraps; the headroom for every pending close is reserved at open time (epoch + mutating + 2 <= max)
    const std::uint64_t top = pg::kEpochMax;
    check(pg::wordAfterOpen(pg::pack({top - 2, 0})) == std::optional<std::uint64_t> {pg::pack({top - 1, 1})},
        "open at (max-2,0) is the last allowed open");
    check(pg::wordAfterClose(pg::pack({top - 1, 1})) == std::optional<std::uint64_t> {pg::pack({top, 0})},
        "and its close reaches (max,0)");
    check(!pg::wordAfterOpen(pg::pack({top - 1, 0})).has_value(), "open at (max-1,0) is refused: no room for the close");
    check(!pg::wordAfterOpen(pg::pack({top, 0})).has_value(), "open at (max,0) is refused (saturated)");
    check(!pg::wordAfterOpen(pg::pack({top - 2, 1})).has_value(), "open at (max-2,1) is refused: two closes would not fit");
    check(!pg::wordAfterClose(pg::pack({top, 1})).has_value(), "a state past the invariant never wraps on close");

    // From (max-6,0): exactly three opens fit, the fourth is refused, and all three closes still succeed.
    std::uint64_t word = pg::pack({top - 6, 0});
    int opens = 0;
    while (const auto next = pg::wordAfterOpen(word)) {
        word = *next;
        ++opens;
        if (opens > 10) break;
    }
    check(opens == 3, "exactly three opens fit near the top of the epoch range");
    check(pg::unpack(word) == (GateState {top - 3, 3}), "after the three opens: (max-3,3)");
    int closes = 0;
    while (const auto next = pg::wordAfterClose(word)) {
        word = *next;
        ++closes;
        if (closes > 10) break;
    }
    check(closes == 3, "every reserved close succeeds");
    check(pg::unpack(word) == (GateState {top, 0}), "and the end state is (max,0)");

    static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "the gate word must be a lock-free atomic");
    static_assert(!std::is_copy_constructible_v<MutationScope>, "a scope is not copyable");
    static_assert(!std::is_copy_assignable_v<MutationScope>, "a scope is not copy-assignable");
    static_assert(!std::is_move_constructible_v<MutationScope>, "a scope is not movable (no double close)");
    static_assert(!std::is_move_assignable_v<MutationScope>, "a scope is not move-assignable");
    static_assert(!std::is_copy_constructible_v<ProviderConfigGate>, "a gate is not copyable");
    static_assert(!std::is_move_constructible_v<ProviderConfigGate>, "a gate is not movable (scopes point into it)");
}

// ---- single thread: scopes ----------------------------------------------------------------------------------------

void testSingleScope()
{
    ProviderConfigGate gate;
    {
        MutationScope scope(gate, "p");
        checkState(gate.read("p"), 1, 1, "inside the scope: opening bumped the epoch and the counter");
        checkState(gate.read("p"), 1, 1, "reading inside the scope changes nothing");
    }
    checkState(gate.read("p"), 2, 0, "after the scope: the epoch moved again, nobody mutating");
    checkState(gate.read("p"), 2, 0, "re-reading the same id does not reset the epoch");
    {
        MutationScope again(gate, "p");
        checkState(gate.read("p"), 3, 1, "a second scope continues from the old epoch");
    }
    checkState(gate.read("p"), 4, 0, "and ends at epoch 4");
}

void testSnapshotInvalidatedBySilentScope()
{
    // The primitive only: two reads around a scope that changed nothing at all still differ.
    ProviderConfigGate gate;
    const GateState g0 = gate.read("p");
    checkState(g0, 0, 0, "g0");
    {
        MutationScope scope(gate, "p");   // no side effect at all
    }
    const GateState g1 = gate.read("p");
    checkState(g1, 2, 0, "g1");
    check(!(g0 == g1), "a scope that changed nothing still makes the earlier state differ");
    check(g1.mutating == 0 && g0.mutating == 0, "both reads show 'idle': only the epoch tells them apart");
}

void testNesting()
{
    ProviderConfigGate gate;
    checkState(gate.read("p"), 0, 0, "start");
    {
        MutationScope outer(gate, "p");
        checkState(gate.read("p"), 1, 1, "outer opened");
        {
            MutationScope inner(gate, "p");
            checkState(gate.read("p"), 2, 2, "inner opened");
        }
        checkState(gate.read("p"), 3, 1, "inner closed: the outer period is NOT idle");
        check(gate.read("p").mutating == 1, "mutating is still 1 while the outer scope lives");
    }
    checkState(gate.read("p"), 4, 0, "outer closed: idle at epoch 4");

    // Three levels.
    {
        MutationScope a(gate, "q");
        MutationScope b(gate, "q");
        MutationScope c(gate, "q");
        checkState(gate.read("q"), 3, 3, "three nested scopes");
    }
    checkState(gate.read("q"), 6, 0, "all closed: epoch 6");
}

int earlyReturn(ProviderConfigGate& gate, bool early)
{
    MutationScope scope(gate, "p");
    if (early) {
        return 1;
    }
    return 2;
}

void testEarlyReturnAndException()
{
    ProviderConfigGate gate;
    check(earlyReturn(gate, true) == 1, "early return value");
    checkState(gate.read("p"), 2, 0, "an early return closed the scope");
    check(earlyReturn(gate, false) == 2, "normal return value");
    checkState(gate.read("p"), 4, 0, "a normal return closed the scope");

    bool caught = false;
    try {
        MutationScope scope(gate, "p");
        checkState(gate.read("p"), 5, 1, "open before the throw");
        throw std::runtime_error("mutation failed");
    } catch (const std::runtime_error&) {
        caught = true;
        checkState(gate.read("p"), 6, 0, "the exception unwind closed the scope exactly once");
    }
    check(caught, "the exception reached the catch");

    // The inner scope of a nest unwinds while the outer is still alive.
    try {
        MutationScope outer(gate, "p");
        try {
            MutationScope inner(gate, "p");
            throw std::runtime_error("inner failed");
        } catch (const std::runtime_error&) {
            checkState(gate.read("p"), 9, 1, "inner unwound, outer still open");
        }
    } catch (...) {
        check(false, "no exception should leave the outer scope");
    }
    checkState(gate.read("p"), 10, 0, "outer closed normally after the inner unwind");
}

void testIndependentIds()
{
    ProviderConfigGate gate;
    {
        MutationScope scope(gate, "a");
        checkState(gate.read("a"), 1, 1, "a is mutating");
        checkState(gate.read("b"), 0, 0, "b is untouched");
        MutationScope other(gate, "b");
        checkState(gate.read("b"), 1, 1, "b is mutating independently");
        checkState(gate.read("a"), 1, 1, "a is not affected by b's scope");
    }
    checkState(gate.read("a"), 2, 0, "a closed");
    checkState(gate.read("b"), 2, 0, "b closed");
    checkState(gate.read("c"), 0, 0, "an unrelated id stayed initial");
}

void testActiveScopeSurvivesRegistryGrowth()
{
    ProviderConfigGate gate;
    {
        MutationScope held(gate, "held");
        // Force the registry to grow and rehash many times while the scope is alive.
        for (int i = 0; i < 5000; ++i) {
            MutationScope other(gate, "other-" + std::to_string(i));
        }
        checkState(gate.read("held"), 1, 1, "the live scope is unaffected by new registry entries");
        checkState(gate.read("other-0"), 2, 0, "an early other id is intact after growth");
        checkState(gate.read("other-4999"), 2, 0, "the last other id is intact");
    }
    checkState(gate.read("held"), 2, 0, "the scope held across the growth closed correctly (no stale handle)");
}

void testRangeExhaustionIsRefusedAndRecoverable()
{
    // 65 535 scopes is the capacity of the counter: cheap (atomics only), unlike exhausting the epoch.
    ProviderConfigGate gate;
    std::vector<std::unique_ptr<MutationScope>> scopes;
    scopes.reserve(65535);
    for (int i = 0; i < 65535; ++i) {
        scopes.push_back(std::make_unique<MutationScope>(gate, "full"));
    }
    checkState(gate.read("full"), 65535, 65535, "65 535 open scopes");
    bool refused = false;
    try {
        MutationScope tooMany(gate, "full");
    } catch (const std::overflow_error&) {
        refused = true;
    }
    check(refused, "the 65 536th scope is refused with std::overflow_error");
    checkState(gate.read("full"), 65535, 65535, "a refused open changed nothing");
    checkState(gate.read("other"), 0, 0, "other ids are unaffected");
    {
        MutationScope fine(gate, "other");   // another provider still works
        checkState(gate.read("other"), 1, 1, "another provider can still open");
    }
    scopes.clear();   // closes all 65 535
    checkState(gate.read("full"), 131070, 0, "after closing all: epoch 2*65535, idle, no carry or underflow");
    {
        MutationScope again(gate, "full");
        checkState(gate.read("full"), 131071, 1, "and the id is usable again");
    }
}

// ---- two threads --------------------------------------------------------------------------------------------------

void testOverlappingScopesOfOneId()
{
    ProviderConfigGate gate;
    Flag openedA, openedB, releaseA, releaseB, closedA, closedB;
    std::atomic<bool> workerFailed {false};
    ThreadSet threads;
    threads.addRelease(releaseA);
    threads.addRelease(releaseB);

    const auto worker = [&](Flag& opened, Flag& release, Flag& closed) {
        try {
            {
                MutationScope scope(gate, "p");
                opened.set();
                if (!release.wait(10000ms)) workerFailed = true;
            }
            closed.set();
        } catch (...) {
            workerFailed = true;
            opened.set();
            closed.set();
        }
    };
    threads.start(std::thread(worker, std::ref(openedA), std::ref(releaseA), std::ref(closedA)));
    threads.start(std::thread(worker, std::ref(openedB), std::ref(releaseB), std::ref(closedB)));

    check(openedA.wait(), "scope A opened (bounded wait)");
    check(openedB.wait(), "scope B opened (bounded wait)");
    checkState(gate.read("p"), 2, 2, "both overlapping scopes are open: mutating is 2");

    releaseA.set();
    check(closedA.wait(), "scope A closed");
    checkState(gate.read("p"), 3, 1, "after A closed: mutating 1, still not idle");

    releaseB.set();
    check(closedB.wait(), "scope B closed");
    checkState(gate.read("p"), 4, 0, "after both: idle at epoch 4");
    check(!workerFailed.load(), "no helper thread reported a failure or a missed release");
}

void testHeldScopeDoesNotBlockReadsOrOtherScopes()
{
    ProviderConfigGate gate;
    Flag opened, release, closed;
    std::atomic<bool> workerFailed {false};
    ThreadSet threads;
    threads.addRelease(release);
    threads.start(std::thread([&] {
        try {
            {
                MutationScope held(gate, "p");
                opened.set();
                if (!release.wait(10000ms)) workerFailed = true;
            }
            closed.set();
        } catch (...) {
            workerFailed = true;
            opened.set();
            closed.set();
        }
    }));

    check(opened.wait(), "the holder opened its scope");
    // Direct calls on this thread while the other thread holds a scope: they must simply complete.
    checkState(gate.read("p"), 1, 1, "read of the same id while a scope is held");
    checkState(gate.read("elsewhere"), 0, 0, "read of another id while a scope is held");
    {
        MutationScope sameId(gate, "p");
        checkState(gate.read("p"), 2, 2, "a new scope of the same id opens while another is held (nested/overlapping)");
        MutationScope otherId(gate, "elsewhere");
        checkState(gate.read("elsewhere"), 1, 1, "a scope of another id opens too");
    }
    checkState(gate.read("p"), 3, 1, "ours closed, the holder's is still open");
    checkState(gate.read("elsewhere"), 2, 0, "elsewhere idle again");

    release.set();
    check(closed.wait(), "the holder closed");
    checkState(gate.read("p"), 4, 0, "idle at epoch 4");
    check(!workerFailed.load(), "the holder thread did not fail");
}

void testStateChangesBetweenTwoReadsAcrossThreads()
{
    // Deterministic: a state read, then a scope opened and closed on ANOTHER thread, then a second read.
    ProviderConfigGate gate;
    const GateState before = gate.read("p");
    std::thread other([&] {
        MutationScope scope(gate, "p");
    });
    other.join();
    const GateState after = gate.read("p");
    checkState(before, 0, 0, "before");
    checkState(after, 2, 0, "after");
    check(!(before == after), "the pair differs between two reads although nothing is mutating at either moment");
}

// ---- watchdog -----------------------------------------------------------------------------------------------------

class Watchdog {
public:
    explicit Watchdog(std::chrono::seconds limit)
        : thread_([this, limit] {
              std::unique_lock<std::mutex> lock(mutex_);
              if (!cv_.wait_for(lock, limit, [this] { return done_; })) {
                  std::cerr << "WATCHDOG: the test run blocked for " << limit.count() << " s\n";
                  std::cerr.flush();
                  std::_Exit(2);
              }
          })
    {
    }
    ~Watchdog()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ {false};
    std::thread thread_;
};

} // namespace

int main()
{
    Watchdog watchdog(60s);

    testInitialAndReadIdempotence();
    testWordArithmetic();
    testSingleScope();
    testSnapshotInvalidatedBySilentScope();
    testNesting();
    testEarlyReturnAndException();
    testIndependentIds();
    testActiveScopeSurvivesRegistryGrowth();
    testRangeExhaustionIsRefusedAndRecoverable();
    testOverlappingScopesOfOneId();
    testHeldScopeDoesNotBlockReadsOrOtherScopes();
    testStateChangesBetweenTwoReadsAcrossThreads();

    std::cout << "ProviderConfigGate_tests: " << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
