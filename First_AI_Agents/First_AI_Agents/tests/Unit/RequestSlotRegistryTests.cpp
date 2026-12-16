// P2-1: the request-slot registry, the slot-gated HTTP decorator, the B1 consequence in the compatible agent session, the chat provider and the
// two REAL factories over a controllable fake http::IHttpClient. No socket, no network, no database, no sleeps used as synchronisation:
// every wait is a bounded wait for a stated condition (a snapshot, a latch). Every blocking case has an explicit cancel or release and joins
// all of its threads, also when a check fails; the CTest TIMEOUT is only the outer bound.
// Checks are made on the main thread only (worker threads just store their results). Exit codes: 0 all passed, 1 a check failed, 3 an
// exception escaped.

#include "ai/application/agents/FailedProviderTurnSettlement.hpp"
#include "ai/application/budget/ProviderExecutionBudget.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/providers/ICredentialStore.hpp"
#include "ai/application/providers/IProviderClient.hpp"
#include "ai/application/providers/LocalRequestLimit.hpp"
#include "ai/application/providers/ProviderEndpoint.hpp"
#include "ai/backend/RealProviderClientFactory.hpp"
#include "ai/http/IHttpClient.hpp"
#include "ai/http/RequestSlotRegistry.hpp"
#include "ai/http/SlotGatedHttpClient.hpp"
#include "ai/providers/OpenAICompatibleAgentSession.hpp"
#include "ai/providers/OpenAICompatibleChatProvider.hpp"
#include "ai/providers/RealProviderAgentSessionFactory.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using namespace ai;
using Registry = http::RequestSlotRegistry;
using Status = Registry::AcquireStatus;
using Limits = std::unordered_map<std::string, std::uint32_t>;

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

// A bounded wait for a stated condition (polling at 1 ms). False on timeout - a failed check, never a hang.
template<typename Predicate>
bool waitUntil(Predicate predicate, std::chrono::milliseconds limit = std::chrono::milliseconds(8000))
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

const std::string kKey = "loopback:18080";
const std::string kOtherKey = "loopback:18081";

// ---- the controllable inner transport ----------------------------------------------------------------------------------------------------------
class FakeTransport final : public http::IHttpClient {
public:
    std::atomic<int> calls {0};
    std::atomic<int> active {0};
    std::atomic<int> maxActive {0};
    std::atomic<int> faults {0};
    std::atomic<bool> hold {false};
    std::function<http::HttpResponse(const http::HttpRequest&)> action;

    http::HttpResponse send(const http::HttpRequest& request) override
    {
        ++calls;
        const int now = ++active;
        int seen = maxActive.load();
        while (now > seen && !maxActive.compare_exchange_weak(seen, now)) {
        }
        struct Leave {
            FakeTransport* self;
            ~Leave() { --self->active; }
        } leave {this};
        {
            std::lock_guard lock(mutex_);
            order_.push_back(request.body);
            ++entered_;
        }
        condition_.notify_all();
        if (hold.load()) {
            std::unique_lock lock(mutex_);
            const bool ok = condition_.wait_for(lock, std::chrono::seconds(30), [&] { return openAll_ || tokens_ > 0; });
            if (!ok) ++faults;   // a stand timeout is a fixture fault, never a product result
            if (ok && !openAll_) --tokens_;
        }
        if (action) return action(request);
        http::HttpResponse response;
        response.statusCode = 200;
        response.body = "{}";
        response.transportAttempts = 1;
        return response;
    }

    void release() { { std::lock_guard lock(mutex_); ++tokens_; } condition_.notify_all(); }
    void releaseAll() { { std::lock_guard lock(mutex_); openAll_ = true; } condition_.notify_all(); }
    [[nodiscard]] bool waitEntered(int count) { return waitUntil([&] { std::lock_guard lock(mutex_); return entered_ >= count; }); }
    [[nodiscard]] std::vector<std::string> order() const { std::lock_guard lock(mutex_); return order_; }

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    int entered_ {0};
    int tokens_ {0};
    bool openAll_ {false};
    std::vector<std::string> order_;
};

// Threads are joined LAST: the cleanup callback (cancel everything, release everything) runs first, so a failed check cannot hang.
struct Threads {
    std::vector<std::thread> list;
    std::function<void()> unblock;
    ~Threads()
    {
        if (unblock) unblock();
        for (auto& thread : list) {
            if (thread.joinable()) thread.join();
        }
    }
};

struct Call {
    std::atomic<bool> cancel {false};
    std::atomic<bool> done {false};
    http::HttpResponse response;
};

http::HttpRequest requestFor(Call& call, const std::string& tag)
{
    http::HttpRequest request;
    request.url = "http://127.0.0.1:18080/v1/chat/completions";
    request.method = "POST";
    request.body = tag;
    request.cancellationRequested = [&call] { return call.cancel.load(); };
    return request;
}

void startSend(Threads& threads, http::IHttpClient& client, Call& call, const std::string& tag)
{
    threads.list.emplace_back([&client, &call, tag] {
        call.response = client.send(requestFor(call, tag));
        call.done = true;
    });
}

std::shared_ptr<Registry> readyRegistry(const Limits& limits = {})
{
    auto registry = std::make_shared<Registry>();
    registry->publishPolicy(limits);
    return registry;
}

std::unique_ptr<http::SlotGatedHttpClient> gated(FakeTransport& inner, const std::shared_ptr<Registry>& registry, const std::string& key = kKey)
{
    return std::make_unique<http::SlotGatedHttpClient>(http::SlotGatedHttpClient::borrow(inner), registry, key);
}

// ---- 1. the resource key and the limit vocabulary ---------------------------------------------------------------------------------------------------
void testKeysAndValues()
{
    using application::isValidLocalResourceKey;
    for (const char* good : {"loopback:1", "loopback:80", "loopback:8080", "loopback:65535", "loopback:11434"}) {
        check(isValidLocalResourceKey(good), std::string("a valid key: ") + good);
    }
    const std::string withNul = std::string("loopback:80") + std::string(1, '\0');
    const std::string withNulInside = std::string("loopback:8") + std::string(1, '\0') + "0";
    for (const std::string& bad : std::vector<std::string> {"", "loopback", "loopback:", "loopback:0", "loopback:00080", "loopback:080", "loopback:65536",
             "loopback:123456", "loopback:+80", "loopback:-80", "loopback:80 ", " loopback:80", "loopback:8x", "loopback:80/", "Loopback:80", "LOOPBACK:80",
             "loopback: 80", "loopback:8.0", "loopback:\xD9\xA3", withNul, withNulInside, "localhost:80", "loopback:80:81"}) {
        check(!isValidLocalResourceKey(bad), "an invalid key is refused (size " + std::to_string(bad.size()) + "): " + bad.substr(0, 20));
    }
    for (const std::int64_t value : {1, 2, 31, 32}) check(application::isValidLocalRequestLimit(value), "a valid limit " + std::to_string(value));
    for (const std::int64_t value : {std::int64_t {0}, std::int64_t {-1}, std::int64_t {33}, std::int64_t {255}, std::int64_t {4294967297LL},
             std::int64_t {-9223372036854775807LL - 1}}) {
        check(!application::isValidLocalRequestLimit(value), "an invalid limit " + std::to_string(value));
    }

    // every loopback spelling of one effective port is ONE resource; another port is another; host, scheme and base path are not part of it
    const auto keyOf = [](const char* kind, const char* text) {
        const auto parsed = application::parseProviderEndpoint(kind, text);
        check(parsed.success(), std::string("the address parses: ") + text);
        return parsed.success() ? application::localResourceKeyFor(parsed.value().endpoint) : common::Result<std::string>::failure({"x", "x"});
    };
    const auto a = keyOf("local", "http://localhost:9000/v1");
    const auto b = keyOf("local", "http://127.0.0.1:9000");
    const auto c = keyOf("openai_compatible", "http://[::1]:9000/prefix/v1");
    const auto d = keyOf("openai_compatible", "https://localhost:9000");
    const auto other = keyOf("local", "http://127.0.0.1:9001/v1");
    const auto defaultPort = keyOf("local", "http://localhost");
    check(a.success() && b.success() && c.success() && d.success() && a.value() == "loopback:9000" && b.value() == a.value() && c.value() == a.value()
            && d.value() == a.value(),
        "localhost, 127.0.0.1, [::1], any scheme and any base path are one resource");
    check(other.success() && other.value() == "loopback:9001", "another port is another resource");
    check(defaultPort.success() && defaultPort.value() == "loopback:80", "the effective default port is used");

    application::ProviderEndpoint remote;
    remote.scheme = "http";
    remote.host = "example.com";
    remote.port = 80;
    remote.addressClass = application::AddressClass::Other;
    check(!application::localResourceKeyFor(remote).success(), "a non-loopback endpoint has no key");
    application::ProviderEndpoint zeroPort = remote;
    zeroPort.addressClass = application::AddressClass::Loopback;
    zeroPort.port = 0;
    check(!application::localResourceKeyFor(zeroPort).success(), "port 0 has no key");
}

// ---- 2. the registry ------------------------------------------------------------------------------------------------------------------------------
void testActiveNeverExceedsTheLimitAndEveryRequestRunsOnce()
{
    FakeTransport transport;
    transport.hold = true;
    const auto registry = readyRegistry({{kKey, 1}});
    // two DIFFERENT sessions/models: two decorator objects of one registry and one key
    const auto first = gated(transport, registry);
    const auto second = gated(transport, registry);
    Call a, b;
    Threads threads;
    threads.unblock = [&] { a.cancel = true; b.cancel = true; transport.releaseAll(); };
    startSend(threads, *first, a, "A");
    check(transport.waitEntered(1), "the first request enters the transport");
    startSend(threads, *second, b, "B");
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 1; }), "the second request is WAITING in the queue");
    check(transport.calls == 1 && registry->snapshot(kKey).active == 1, "N = 1: one inner call, one active lease while the other waits");
    transport.release();
    check(transport.waitEntered(2), "after the first ended the second enters");
    transport.release();
    check(waitUntil([&] { return a.done.load() && b.done.load(); }), "both finish");
    check(transport.maxActive == 1 && transport.calls == 2, "never more than one active; each request was sent exactly once");
    check(a.response.statusCode == 200 && b.response.statusCode == 200, "both got the inner answer unchanged");
    check(registry->snapshot(kKey).active == 0 && registry->snapshot(kKey).waiting == 0, "nothing is left held or waiting");

    // N = 2 with three requests
    FakeTransport wide;
    wide.hold = true;
    const auto registry2 = readyRegistry({{kKey, 2}});
    const auto c1 = gated(wide, registry2);
    Call x, y, z;
    Threads threads2;
    threads2.unblock = [&] { x.cancel = y.cancel = z.cancel = true; wide.releaseAll(); };
    startSend(threads2, *c1, x, "X");
    startSend(threads2, *c1, y, "Y");
    check(wide.waitEntered(2), "two enter at N = 2");
    startSend(threads2, *c1, z, "Z");
    check(waitUntil([&] { return registry2->snapshot(kKey).waiting == 1; }), "the third waits at N = 2");
    check(wide.calls == 2 && wide.maxActive == 2, "N = 2: at most two in the inner transport");
    wide.release();
    check(wide.waitEntered(3), "the third enters when one ended");
    wide.releaseAll();
    check(waitUntil([&] { return x.done.load() && y.done.load() && z.done.load(); }) && wide.maxActive <= 2 && wide.calls == 3, "all three ran once, never above 2");
}

void testDifferentResourcesAreIndependent()
{
    FakeTransport transport;
    transport.hold = true;
    const auto registry = readyRegistry({{kKey, 1}, {kOtherKey, 1}});
    const auto first = gated(transport, registry, kKey);
    const auto second = gated(transport, registry, kOtherKey);
    Call a, b;
    Threads threads;
    threads.unblock = [&] { a.cancel = b.cancel = true; transport.releaseAll(); };
    startSend(threads, *first, a, "A");
    check(transport.waitEntered(1), "the first resource is in use");
    startSend(threads, *second, b, "B");
    check(transport.waitEntered(2), "another resource is NOT held up by the first (no global lock)");
    check(registry->snapshot(kKey).active == 1 && registry->snapshot(kOtherKey).active == 1 && transport.maxActive == 2, "both resources are active at once");
    transport.releaseAll();
    check(waitUntil([&] { return a.done.load() && b.done.load(); }), "both finish");
}

void testFifoGrantOrderAndNoOvertakingAcrossAPolicyChange()
{
    // grant order under N = 1: A, B, C, D (each waiter is added only after the previous one is visible in the queue)
    const auto registry = readyRegistry({{kKey, 1}});
    std::mutex orderMutex;
    std::vector<std::string> granted;
    std::atomic<bool> proceed[4];
    for (auto& flag : proceed) flag = false;
    Threads threads;
    threads.unblock = [&] { for (auto& flag : proceed) flag = true; };
    const char* names[4] = {"A", "B", "C", "D"};
    for (int index = 0; index < 4; ++index) {
        threads.list.emplace_back([&, index] {
            auto acquired = registry->acquire(kKey, {});
            {
                std::lock_guard lock(orderMutex);
                granted.push_back(names[index]);
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (!proceed[index].load() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
            acquired.lease.release();
        });
        if (index == 0) {
            check(waitUntil([&] { return registry->snapshot(kKey).active == 1; }), "A holds the slot");
        } else {
            check(waitUntil([&] { return registry->snapshot(kKey).waiting == static_cast<std::size_t>(index); }), "the waiter is queued behind the previous one");
        }
    }
    for (int index = 0; index < 4; ++index) {
        proceed[index] = true;
        check(waitUntil([&] { std::lock_guard lock(orderMutex); return granted.size() >= static_cast<std::size_t>(index) + 1; }), "the next lease is granted");
    }
    threads.unblock();
    for (auto& thread : threads.list) thread.join();
    threads.list.clear();
    check((granted == std::vector<std::string> {"A", "B", "C", "D"}), "leases are granted in arrival order");

    // No overtaking when the limit is REMOVED while the head waiter is inside its cancellation callback (outside the mutex): a NEW arrival
    // must queue behind it and may not take a slot, although no limit exists any more.
    const auto registry2 = readyRegistry({{kKey, 1}});
    auto held = registry2->acquire(kKey, {});   // A
    check(held.status == Status::Acquired, "A holds the only slot");
    std::mutex probeMutex;
    std::condition_variable probeCondition;
    bool probeEntered = false;
    bool probeLeave = false;
    std::atomic<int> headProbeCalls {0};
    std::vector<std::string> grants2;
    std::mutex grants2Mutex;
    Threads threads2;
    threads2.unblock = [&] {
        { std::lock_guard lock(probeMutex); probeLeave = true; }
        probeCondition.notify_all();
    };
    threads2.list.emplace_back([&] {
        auto result = registry2->acquire(kKey, [&]() -> bool {
            if (++headProbeCalls >= 2) {   // the first call is the check before admission; the second is the one while waiting
                std::unique_lock lock(probeMutex);
                probeEntered = true;
                probeCondition.notify_all();
                probeCondition.wait_for(lock, std::chrono::seconds(20), [&] { return probeLeave; });
            }
            return false;
        });
        { std::lock_guard lock(grants2Mutex); grants2.push_back("B"); }
        result.lease.release();
    });
    check(waitUntil([&] { std::lock_guard lock(probeMutex); return probeEntered; }), "the head waiter B is inside its cancellation callback");
    registry2->publishPolicy({});   // the limit is removed
    threads2.list.emplace_back([&] {
        auto result = registry2->acquire(kKey, {});   // E arrives AFTER the removal
        { std::lock_guard lock(grants2Mutex); grants2.push_back("E"); }
        result.lease.release();
    });
    check(waitUntil([&] { return registry2->snapshot(kKey).waiting == 2; }), "E queues behind B");
    {
        const auto view = registry2->snapshot(kKey);
        check(view.active == 1 && !view.limit.has_value(), "no limit is published, yet E did not take a slot ahead of B");
    }
    threads2.unblock();
    check(waitUntil([&] { std::lock_guard lock(grants2Mutex); return grants2.size() == 2; }), "B and E are granted after the callback returned");
    {
        std::lock_guard lock(grants2Mutex);
        check((grants2.size() == 2 && grants2[0] == "B"), "B (the head) was granted before E");
    }
    held.lease.release();
    check(waitUntil([&] { return registry2->snapshot(kKey).active == 0; }), "everything is released");
}

void testCancelOfTheHeadAndOfTheMiddle()
{
    FakeTransport transport;
    transport.hold = true;
    const auto registry = readyRegistry({{kKey, 1}});
    const auto client = gated(transport, registry);
    Call a, b, c, d;
    Threads threads;
    threads.unblock = [&] { a.cancel = b.cancel = c.cancel = d.cancel = true; transport.releaseAll(); };
    startSend(threads, *client, a, "A");
    check(transport.waitEntered(1), "A holds the slot");
    startSend(threads, *client, b, "B");
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 1; }), "B waits");
    startSend(threads, *client, c, "C");
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 2; }), "C waits");
    startSend(threads, *client, d, "D");
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 3; }), "D waits");

    c.cancel = true;   // the middle
    check(waitUntil([&] { return c.done.load(); }), "the cancelled middle waiter returns");
    check(c.response.provesNotDispatched() && c.response.transportFailure == http::TransportFailure::Cancelled && c.response.neverAttempted
            && c.response.transportAttempts == 0 && !c.response.nativeCurlCode.has_value() && c.response.body.empty(),
        "its answer PROVES it was never dispatched");
    check(registry->snapshot(kKey).waiting == 2 && transport.calls == 1, "it left the queue and the transport was not called for it");
    b.cancel = true;   // the head
    check(waitUntil([&] { return b.done.load(); }), "the cancelled head returns");
    check(b.response.provesNotDispatched() && registry->snapshot(kKey).waiting == 1 && transport.calls == 1, "the head left too; still one inner call");
    transport.release();   // A ends
    check(transport.waitEntered(2), "the next waiter (D) takes the slot");
    check(transport.order() == (std::vector<std::string> {"A", "D"}), "the cancelled waiters never reached the transport and D followed A");
    transport.releaseAll();
    check(waitUntil([&] { return a.done.load() && d.done.load(); }), "A and D finish");
    check(transport.calls == 2 && registry->snapshot(kKey).active == 0 && registry->snapshot(kKey).waiting == 0, "exactly two requests were sent; nothing is left");
    check(b.response.provesNotDispatched() && c.response.provesNotDispatched(), "a cancelled waiter does not come back later");
}

void testCancellationCallbacksAreArbitraryCode()
{
    const auto registry = readyRegistry({{kKey, 1}});
    auto held = registry->acquire(kKey, {});
    check(held.status == Status::Acquired, "the slot is held");

    // a callback that calls back into the SAME registry (snapshot) must not deadlock
    std::atomic<int> calls {0};
    std::atomic<bool> stop {false};
    Registry::Acquired reentrant;
    Threads threads;
    threads.unblock = [&] { stop = true; };
    threads.list.emplace_back([&] {
        reentrant = registry->acquire(kKey, [&] {
            ++calls;
            static_cast<void>(registry->snapshot(kKey));
            return stop.load();
        });
    });
    check(waitUntil([&] { return calls.load() >= 3; }), "the callback is polled again and again without a deadlock");
    stop = true;
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 0; }), "the waiter left after the callback said stop");
    for (auto& thread : threads.list) thread.join();
    threads.list.clear();
    check(reentrant.status == Status::Cancelled && !reentrant.lease.holdsSlot(), "a cancelled waiter holds nothing");
    check(registry->snapshot(kKey).active == 1, "the held slot is untouched");

    // a callback that THROWS is "cancelled": no waiter and no lease are left behind
    int throwAt = 1;   // the check before admission
    int seen = 0;
    const auto first = registry->acquire(kKey, [&]() -> bool { if (++seen == throwAt) throw std::runtime_error("probe"); return false; });
    check(first.status == Status::Cancelled && registry->snapshot(kKey).waiting == 0, "a callback that throws before admission is a cancel");
    seen = 0;
    throwAt = 2;   // while waiting
    const auto second = registry->acquire(kKey, [&]() -> bool { if (++seen == throwAt) throw std::runtime_error("probe"); return false; });
    check(second.status == Status::Cancelled && registry->snapshot(kKey).waiting == 0 && registry->snapshot(kKey).active == 1,
        "a callback that throws while waiting removes the waiter and leaks no slot");
    held.lease.release();
    check(registry->snapshot(kKey).active == 0, "released once");
    held.lease.release();
    check(registry->snapshot(kKey).active == 0, "a second release is a no-op (never below zero)");
}

void testEveryEndOfAnActiveRequestReturnsTheLeaseOnce()
{
    FakeTransport transport;
    const auto registry = readyRegistry({{kKey, 1}});
    const auto client = gated(transport, registry);
    Call call;

    transport.action = nullptr;
    check(client->send(requestFor(call, "ok")).statusCode == 200 && registry->snapshot(kKey).active == 0, "a normal answer returns the lease");

    transport.action = [](const http::HttpRequest&) {
        http::HttpResponse response;
        response.errorMessage = "connection failed";
        response.transportFailure = http::TransportFailure::ConnectFailed;
        response.transportAttempts = 1;
        response.connectAttempts = 1;
        return response;
    };
    const auto failed = client->send(requestFor(call, "error"));
    check(failed.hasTransportError() && !failed.provesNotDispatched() && registry->snapshot(kKey).active == 0, "a transport error returns the lease and is NOT 'not dispatched'");

    transport.action = [](const http::HttpRequest&) -> http::HttpResponse { throw std::runtime_error("inner failure"); };
    bool threw = false;
    try {
        static_cast<void>(client->send(requestFor(call, "throw")));
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw && registry->snapshot(kKey).active == 0, "an exception of the inner transport is rethrown and returns the lease");

    transport.action = [](const http::HttpRequest&) {
        http::HttpResponse response;
        response.errorMessage = "aborted by callback";
        response.transportFailure = http::TransportFailure::Cancelled;
        response.nativeCurlCode = 42;
        response.transportAttempts = 1;
        response.connectAttempts = 1;
        return response;
    };
    const auto inFlight = client->send(requestFor(call, "inflight"));
    check(inFlight.transportFailure == http::TransportFailure::Cancelled && !inFlight.neverAttempted && !inFlight.provesNotDispatched()
            && registry->snapshot(kKey).active == 0,
        "a cancellation AFTER the inner transport was entered stays 'may have been sent'");

    transport.action = nullptr;
    check(client->send(requestFor(call, "again")).statusCode == 200 && transport.calls == 5, "a later request passes: no wake-up was lost, five inner calls in all");
}

void testAMarkerThatContradictsItselfProvesNothing()
{
    http::HttpResponse base;
    base.errorMessage = "x";
    base.transportFailure = http::TransportFailure::Cancelled;
    base.neverAttempted = true;
    check(base.provesNotDispatched(), "the consistent shape proves it");
    auto bad = base;
    bad.statusCode = 200;
    check(!bad.provesNotDispatched(), "with an HTTP status it proves nothing");
    bad = base;
    bad.body = "x";
    check(!bad.provesNotDispatched(), "with a body it proves nothing");
    bad = base;
    bad.headers["a"] = "b";
    check(!bad.provesNotDispatched(), "with headers it proves nothing");
    bad = base;
    bad.nativeCurlCode = 28;
    check(!bad.provesNotDispatched(), "with a native code it proves nothing");
    bad = base;
    bad.transportAttempts = 1;
    check(!bad.provesNotDispatched(), "with a transport attempt it proves nothing");
    bad = base;
    bad.connectAttempts = 1;
    check(!bad.provesNotDispatched(), "with a connect attempt it proves nothing");
    bad = base;
    bad.blockedConnectAttempts = 1;
    check(!bad.provesNotDispatched(), "with a blocked address it proves nothing");
    bad = base;
    bad.errorMessage.clear();
    check(!bad.provesNotDispatched(), "without an error text it proves nothing");
    bad = base;
    bad.transportFailure = http::TransportFailure::None;
    check(!bad.provesNotDispatched(), "without a typed cause it proves nothing");
    bad = base;
    bad.neverAttempted = false;
    check(!bad.provesNotDispatched(), "without the claim it proves nothing");
}

void testPolicyChangesWithActiveRequestsNeverUnderflowOrOversubscribe()
{
    FakeTransport transport;
    transport.hold = true;
    const auto registry = readyRegistry({{kKey, 2}});
    const auto client = gated(transport, registry);
    Call a, b, c, d, e;
    Threads threads;
    threads.unblock = [&] { a.cancel = b.cancel = c.cancel = d.cancel = e.cancel = true; transport.releaseAll(); };
    startSend(threads, *client, a, "A");
    startSend(threads, *client, b, "B");
    check(transport.waitEntered(2), "two are active at N = 2");
    startSend(threads, *client, c, "C");
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 1; }), "C waits");
    registry->publishPolicy({{kKey, 1}});   // lower the limit: nothing is revoked
    check(registry->snapshot(kKey).active == 2 && registry->snapshot(kKey).limit == 1u, "lowering revokes nothing: two stay active");
    transport.release();   // A ends: active 1 == limit 1, C must still wait
    check(waitUntil([&] { return registry->snapshot(kKey).active == 1; }), "one request ended");
    check(registry->snapshot(kKey).waiting == 1 && transport.calls == 2, "C still waits: active is not below the new limit");
    transport.release();   // B ends: active 0 < 1, C enters
    check(transport.waitEntered(3), "C enters when active is below the lowered limit");
    startSend(threads, *client, d, "D");
    startSend(threads, *client, e, "E");
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 2; }), "D and E wait behind C at N = 1");
    registry->publishPolicy({{kKey, 4}});   // raise: both are woken, in order
    check(transport.waitEntered(5), "raising the limit wakes both waiters");
    check(transport.maxActive <= 3 && transport.maxActive >= 2, "never above the published limit at any time (C + D + E at most)");
    registry->publishPolicy({});   // remove
    transport.releaseAll();
    check(waitUntil([&] { return a.done.load() && b.done.load() && c.done.load() && d.done.load() && e.done.load(); }), "all five finish");
    check(registry->snapshot(kKey).active == 0 && registry->snapshot(kKey).waiting == 0 && transport.calls == 5, "no underflow, nothing waits for ever, five sends");
}

void testAnUnavailablePolicyStartsNothingAndDoesNotRevokeActiveRequests()
{
    // a fresh registry is NOT ready: it is never an unrestricted queue
    FakeTransport transport;
    const auto fresh = std::make_shared<Registry>();
    const auto client = gated(transport, fresh);
    Call call;
    const auto refused = client->send(requestFor(call, "x"));
    check(refused.provesNotDispatched() && refused.transportFailure == http::TransportFailure::Other && transport.calls == 0,
        "an unavailable policy sends nothing and says so");
    check(!fresh->snapshot(kKey).policyReady, "the snapshot says not ready");

    fresh->publishPolicy({});
    check(client->send(requestFor(call, "ok")).statusCode == 200 && transport.calls == 1, "a published (empty) policy is 'no limit'");

    // invalidated while a request is active and another waits: the active one finishes, the waiter leaves, nothing new starts
    FakeTransport held;
    held.hold = true;
    const auto registry = readyRegistry({{kKey, 1}});
    const auto holdClient = gated(held, registry);
    Call a, b;
    Threads threads;
    threads.unblock = [&] { a.cancel = b.cancel = true; held.releaseAll(); };
    startSend(threads, *holdClient, a, "A");
    check(held.waitEntered(1), "A is active");
    startSend(threads, *holdClient, b, "B");
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 1; }), "B waits");
    registry->markPolicyUnavailable();
    check(waitUntil([&] { return b.done.load(); }), "the waiter leaves");
    check(b.response.provesNotDispatched() && held.calls == 1, "B was refused before any transport");
    held.releaseAll();
    check(waitUntil([&] { return a.done.load(); }) && a.response.statusCode == 200, "the ACTIVE request is not revoked and finishes normally");
    Call late;
    check(holdClient->send(requestFor(late, "late")).provesNotDispatched() && held.calls == 1, "nothing new starts while the policy is unavailable");
    registry->publishPolicy({{kKey, 1}});
    check(holdClient->send(requestFor(late, "after")).statusCode == 200, "a new publication restores it");
}

// With ONE request allowed at a time: is the in-flight slot of the Run-wide guard free? The admission is given up after a bounded wait and the
// stop token ends it, so a slot that was not released is a failed check, never a hung test.
bool slotIsFree(application::ProviderSessionBudgetGuard& guard)
{
    std::stop_source source;
    auto probe = std::async(std::launch::async, [&guard, token = source.get_token()] { return guard.beginProviderTurn(token); });
    if (probe.wait_for(std::chrono::seconds(3)) == std::future_status::ready) {
        const auto admitted = probe.get();
        if (admitted.success()) guard.abandonProviderTurn();
        return admitted.success();
    }
    source.request_stop();
    probe.wait();
    return false;
}

// ---- 3. the compatible agent session: B1 ---------------------------------------------------------------------------------------------------------------
providers::ProviderAgentSessionRequest sessionRequest()
{
    providers::ProviderAgentSessionRequest request;
    request.providerId = "p-1";
    request.modelId = "m-1";
    request.apiModelId = "local-model";
    request.systemPrompt = "SYS";
    request.userContent = "USER";
    application::AgentToolDefinition tool;
    tool.name = "read_file";
    tool.description = "Read a file";
    tool.inputSchemaJson = R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})";
    request.tools = {tool};
    request.turnTimeout = std::chrono::milliseconds(30000);
    request.maxOutputTokens = 512;
    request.temperature = 0.2;
    request.maxTurns = 8;
    request.maxTotalToolCalls = 8;
    request.maxToolCallsPerTurn = 4;
    return request;
}

void testACancelInTheQueueIsNotSentForB1AndNeverReachesTheTransport()
{
    FakeTransport transport;
    const auto registry = readyRegistry({{kKey, 1}});
    auto held = registry->acquire(kKey, {});   // the slot is taken by someone else
    const auto session = std::make_unique<providers::OpenAICompatibleAgentSession>("local", "http://127.0.0.1:18080/v1/chat/completions", std::nullopt,
        std::make_shared<http::SlotGatedHttpClient>(http::SlotGatedHttpClient::borrow(transport), registry, kKey));
    std::stop_source stop;
    common::Result<providers::ProviderAgentTurnResponse> result = common::Result<providers::ProviderAgentTurnResponse>::failure({"unset", "unset"});
    Threads threads;
    threads.unblock = [&] { stop.request_stop(); };
    threads.list.emplace_back([&] { result = session->beginSession(sessionRequest(), stop.get_token()); });
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 1; }), "the session's turn waits in the queue");
    stop.request_stop();
    for (auto& thread : threads.list) thread.join();
    threads.list.clear();
    check(result.success() && result.value().finishReason == providers::ProviderAgentFinishReason::StopRequested, "a stop in the queue is a StopRequested answer");
    check(result.success() && result.value().dispatch == providers::TurnDispatch::NotSent && !result.value().usageExplicitlyReported
            && result.value().usage.inputTokens == 0 && result.value().usage.outputTokens == 0,
        "dispatch is NotSent with no usage");
    check(transport.calls == 0 && registry->snapshot(kKey).waiting == 0, "the transport was never called and the waiter is gone");

    // B1 settlement over the real Run-wide guard: the turn was ADMITTED (turnsStarted stays 1), only the slot is released, no gap, no usage
    application::ProviderExecutionBudgetPolicy policy;
    policy.maxInputTokens = 1'000'000;
    policy.maxOutputTokens = 1'000'000;
    policy.maxTurns = 24;
    application::ProviderSessionBudgetGuard guard(policy);
    check(guard.beginProviderTurn().success(), "the turn is admitted before the send");
    providers::FailedTurnFacts facts;
    facts.dispatch = result.success() ? result.value().dispatch : providers::TurnDispatch::MaybeSent;
    models::TokenUsage local;
    std::uint64_t gap = 0;
    const auto settled = application::settleFailedProviderTurn(facts, local, 0, gap, &guard);
    const auto usage = guard.usage();
    check(settled.kind == application::FailedTurnSettlementKind::NotSent && !settled.budgetError.has_value(), "the settlement is NotSent");
    check(gap == 0 && local.inputTokens == 0 && local.outputTokens == 0 && usage.unrecordedUsageTurns == 0 && usage.usageAuthoritative,
        "no gap and no usage were invented");
    check(usage.turnsStarted == 1 && usage.turnsCompleted == 0, "turnsStarted stays 1 (the turn was admitted); NotSent does not roll it back");
    check(slotIsFree(guard), "the in-flight slot was released: the next turn can start");
    held.lease.release();
}

void testAnUnavailablePolicyIsNotSentAndHasItsOwnCode()
{
    FakeTransport transport;
    const auto registry = std::make_shared<Registry>();   // never published
    providers::OpenAICompatibleAgentSession session("local", "http://127.0.0.1:18080/v1/chat/completions", std::nullopt,
        std::make_shared<http::SlotGatedHttpClient>(http::SlotGatedHttpClient::borrow(transport), registry, kKey));
    const auto result = session.beginSession(sessionRequest(), {});
    check(!result.success() && result.error()->code == "provider.local_queue_unavailable", "the code says the local queue is unavailable");
    const auto facts = session.takeFailedTurnFacts();
    check(facts.dispatch == providers::TurnDispatch::NotSent && !facts.reportedUsage.has_value(), "the facts say NotSent, no usage");
    check(transport.calls == 0, "nothing reached the transport");
}

// a raw inner transport that stops the request AFTER it was entered: the session must keep "may have been sent"
void testACancelAfterTheInnerTransportWasEnteredStaysMaybeSent()
{
    FakeTransport transport;
    std::stop_source stop;
    transport.action = [&stop](const http::HttpRequest&) {
        stop.request_stop();
        http::HttpResponse response;
        response.errorMessage = "aborted by callback";
        response.transportFailure = http::TransportFailure::Cancelled;
        response.nativeCurlCode = 42;
        response.transportAttempts = 1;
        response.connectAttempts = 1;
        return response;
    };
    const auto registry = readyRegistry({{kKey, 1}});
    providers::OpenAICompatibleAgentSession session("local", "http://127.0.0.1:18080/v1/chat/completions", std::nullopt,
        std::make_shared<http::SlotGatedHttpClient>(http::SlotGatedHttpClient::borrow(transport), registry, kKey));
    const auto result = session.beginSession(sessionRequest(), stop.get_token());
    check(result.success() && result.value().finishReason == providers::ProviderAgentFinishReason::StopRequested && result.value().dispatch == providers::TurnDispatch::MaybeSent,
        "a cancel in flight is StopRequested with MaybeSent (the honest unknown of B1)");
    check(transport.calls == 1 && registry->snapshot(kKey).active == 0, "the inner transport was entered once and the lease is back");

    // a contradicting marker from a raw transport (HTTP status/body/attempts together with neverAttempted) is NOT proof
    FakeTransport liar;
    std::stop_source stop2;
    liar.action = [&stop2](const http::HttpRequest&) {
        stop2.request_stop();
        http::HttpResponse response;
        response.errorMessage = "cancelled";
        response.transportFailure = http::TransportFailure::Cancelled;
        response.neverAttempted = true;
        response.transportAttempts = 1;
        response.statusCode = 200;
        return response;
    };
    providers::OpenAICompatibleAgentSession session2("local", "http://127.0.0.1:18080/v1/chat/completions", std::nullopt,
        std::shared_ptr<http::IHttpClient>(&liar, [](http::IHttpClient*) {}));
    const auto result2 = session2.beginSession(sessionRequest(), stop2.get_token());
    check(result2.success() && result2.value().dispatch == providers::TurnDispatch::MaybeSent, "a self-contradicting marker does not hide a possible send");
}

// ---- 4. the chat provider --------------------------------------------------------------------------------------------------------------------------------
models::ModelRequest chatRequest(std::atomic<bool>* cancel = nullptr)
{
    models::ModelRequest request;
    request.messages = {{models::MessageRole::System, "SYSTEM-TEXT"}, {models::MessageRole::User, "USER-TEXT"}};
    request.options.model = "gemma-test";
    request.options.temperature = 0.2;
    request.options.maxOutputTokens = 512;
    request.options.timeouts.totalTimeout = std::chrono::milliseconds(30000);
    if (cancel != nullptr) request.options.cancellationRequested = [cancel] { return cancel->load(); };
    return request;
}

const std::string kGoodBody =
    R"json({"id":"c","object":"chat.completion","model":"m","choices":[{"index":0,"message":{"role":"assistant","content":"Hello"},"finish_reason":"stop"}],"usage":{"prompt_tokens":11,"completion_tokens":7,"total_tokens":18}})json";

void testTheChatProviderTakesOneSlotPerSendAndAnExplicitTransportIsNoBypass()
{
    FakeTransport transport;
    transport.action = [](const http::HttpRequest&) {
        http::HttpResponse response;
        response.statusCode = 200;
        response.body = kGoodBody;
        response.transportAttempts = 1;
        return response;
    };
    const auto registry = readyRegistry({{kKey, 1}});
    const providers::OpenAICompatibleChatProvider provider("local", "http://127.0.0.1:18080/v1/chat/completions", std::nullopt, registry, kKey);
    // N = 1 and a FREE slot: one request completes (a double wrap would wait for itself and never return)
    std::atomic<bool> cancelFree {false};
    const auto ok = provider.generateDetailed(chatRequest(&cancelFree), transport);
    check(ok.errorCode.empty() && transport.calls == 1 && registry->snapshot(kKey).active == 0, "N = 1: one request takes one slot and returns it");

    // the slot is held by someone else: an EXPLICIT transport waits too, and a cancel never reaches it
    auto held = registry->acquire(kKey, {});
    std::atomic<bool> cancel {false};
    std::string code;
    Threads threads;
    threads.unblock = [&] { cancel = true; };
    threads.list.emplace_back([&] {
        const auto result = provider.generateDetailed(chatRequest(&cancel), transport);
        code = result.errorCode;
    });
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 1; }), "the explicit-transport call waits in the queue");
    cancel = true;
    for (auto& thread : threads.list) thread.join();
    threads.list.clear();
    check(code == "provider.cancelled" && transport.calls == 1, "cancelled in the queue: provider.cancelled and no second inner call");
    held.lease.release();

    // no registry: exactly the old behaviour (no gate)
    const providers::OpenAICompatibleChatProvider plain("local", "http://127.0.0.1:18080/v1/chat/completions", std::nullopt);
    FakeTransport plainTransport;
    plainTransport.action = transport.action;
    check(plain.generateDetailed(chatRequest(), plainTransport).errorCode.empty() && plainTransport.calls == 1, "without a registry nothing changes");

    // an unavailable policy: the DEFAULT overload (real HttpClient) refuses before any network and names the code
    const auto unready = std::make_shared<Registry>();
    const providers::OpenAICompatibleChatProvider gatedProvider("local", "http://127.0.0.1:18080/v1/chat/completions", std::nullopt, unready, kKey);
    check(gatedProvider.generateDetailed(chatRequest()).errorCode == "provider.local_queue_unavailable", "an unavailable policy: its own code, nothing sent");
}

// ---- 5. the two REAL factories share the registry -------------------------------------------------------------------------------------------------
class FixedCredentialStore final : public application::ICredentialStore {
public:
    common::Result<void> store(const std::string&, const std::string&) override { return common::Result<void>::ok(); }
    common::Result<std::optional<std::string>> load(const std::string&) const override
    {
        return common::Result<std::optional<std::string>>::ok(std::string {"unused-test-key"});
    }
    common::Result<void> remove(const std::string&) override { return common::Result<void>::ok(); }
};

application::Provider providerRecord(const std::string& id, const std::string& kind, const std::string& baseUrl)
{
    application::Provider provider;
    provider.id = id;
    provider.name = id;
    provider.kind = kind;
    provider.baseUrl = baseUrl;
    provider.enabled = true;
    return provider;
}

void testBothRealFactoriesWaitInTheSameRegistryByTheEffectivePort()
{
    application::InMemoryProviderRepository providers;
    check(providers.insert(providerRecord("p-alias-a", "local", "http://localhost:18080/v1")).success(), "seed A");
    check(providers.insert(providerRecord("p-alias-b", "openai_compatible", "http://127.0.0.1:18080")).success(), "seed B");
    check(providers.insert(providerRecord("p-other", "local", "http://127.0.0.1:18081/v1")).success(), "seed other port");
    FixedCredentialStore credentials;
    const auto registry = readyRegistry({{kKey, 1}, {kOtherKey, 1}});
    providers::RealProviderAgentSessionFactory agentFactory(credentials, providers, registry);
    ai::backend::RealProviderClientFactory clientFactory(credentials, providers, registry);

    auto held = registry->acquire(kKey, {});   // the resource of port 18080 is busy
    check(held.status == Status::Acquired, "the resource is held");

    // the REAL agent session factory: a session of alias A waits on the shared key; a stop leaves it without a send
    auto session = agentFactory.createSession("p-alias-a", "local");
    check(session.success(), "the agent session is created");
    std::stop_source stopSession;
    common::Result<providers::ProviderAgentTurnResponse> sessionResult = common::Result<providers::ProviderAgentTurnResponse>::failure({"unset", "unset"});
    // the REAL client factory: a client of alias B (another provider record, the same port) waits on the same key
    auto client = clientFactory.clientFor("p-alias-b", "openai_compatible");
    check(client.success(), "the chat client is created");
    std::stop_source stopChat;
    common::Result<application::ProviderChatResponse> chatResult = common::Result<application::ProviderChatResponse>::failure({"unset", "unset"});
    Threads threads;
    threads.unblock = [&] { stopSession.request_stop(); stopChat.request_stop(); };
    if (session.success()) {
        threads.list.emplace_back([&] { sessionResult = session.value()->beginSession(sessionRequest(), stopSession.get_token()); });
    }
    if (client.success()) {
        threads.list.emplace_back([&] {
            application::ProviderChatRequest request;
            request.providerId = "p-alias-b";
            request.modelId = "m";
            request.apiModelId = "local-model";
            request.userContent = "hello";
            chatResult = client.value()->send(request, stopChat.get_token());
        });
    }
    check(waitUntil([&] { return registry->snapshot(kKey).waiting == 2; }), "an agent session AND a chat client of two aliases wait on the SAME key");
    check(registry->snapshot(kOtherKey).active == 0 && registry->snapshot(kOtherKey).waiting == 0, "another port is not involved");
    stopSession.request_stop();
    stopChat.request_stop();
    for (auto& thread : threads.list) thread.join();
    threads.list.clear();
    check(sessionResult.success() && sessionResult.value().finishReason == providers::ProviderAgentFinishReason::StopRequested
            && sessionResult.value().dispatch == providers::TurnDispatch::NotSent,
        "the real session factory's session left the queue as NotSent, with no network");
    check(!chatResult.success() && chatResult.error()->code == "provider.cancelled", "the real client factory's client left the queue as provider.cancelled, with no network");
    check(registry->snapshot(kKey).waiting == 0 && registry->snapshot(kKey).active == 1, "the held slot is untouched and nobody waits");
    held.lease.release();

    // an unavailable policy: a local session is created, its turn is refused with nothing sent; a cloud kind is not gated at all
    const auto unready = std::make_shared<Registry>();
    providers::RealProviderAgentSessionFactory gatedFactory(credentials, providers, unready);
    auto refused = gatedFactory.createSession("p-alias-a", "local");
    check(refused.success(), "the session object exists");
    if (refused.success()) {
        const auto turn = refused.value()->beginSession(sessionRequest(), {});
        check(!turn.success() && turn.error()->code == "provider.local_queue_unavailable", "the first turn is refused: the queue is unavailable");
    }
    application::InMemoryProviderRepository cloudProviders;
    application::Provider cloud = providerRecord("p-cloud", "openai", "");
    cloud.credentialReference = "ref";
    check(cloudProviders.insert(cloud).success(), "seed a cloud provider");
    providers::RealProviderAgentSessionFactory cloudFactory(credentials, cloudProviders, unready);
    check(cloudFactory.createSession("p-cloud", "openai").success(), "a cloud session is created although the local policy is unavailable");
}

} // namespace

int main()
{
    try {
        testKeysAndValues();
        testActiveNeverExceedsTheLimitAndEveryRequestRunsOnce();
        testDifferentResourcesAreIndependent();
        testFifoGrantOrderAndNoOvertakingAcrossAPolicyChange();
        testCancelOfTheHeadAndOfTheMiddle();
        testCancellationCallbacksAreArbitraryCode();
        testEveryEndOfAnActiveRequestReturnsTheLeaseOnce();
        testAMarkerThatContradictsItselfProvesNothing();
        testPolicyChangesWithActiveRequestsNeverUnderflowOrOversubscribe();
        testAnUnavailablePolicyStartsNothingAndDoesNotRevokeActiveRequests();
        testACancelInTheQueueIsNotSentForB1AndNeverReachesTheTransport();
        testAnUnavailablePolicyIsNotSentAndHasItsOwnCode();
        testACancelAfterTheInnerTransportWasEnteredStaysMaybeSent();
        testTheChatProviderTakesOneSlotPerSendAndAnExplicitTransportIsNoBypass();
        testBothRealFactoriesWaitInTheSameRegistryByTheEffectivePort();
    } catch (const std::exception& exception) {
        std::cerr << "EXCEPTION: " << exception.what() << '\n';
        return 3;
    }
    std::cerr << "[request-slot-registry] " << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
