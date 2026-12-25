// R1-B/C 3d.2: contract tests of the in-memory result store (RoleLoopProbeStore) and of the ticket coordinator (RoleLoopProbeCoordinator).
//
// Part S drives the store directly over the real in-memory catalog: unknown / Running / Fresh views, Planner and Worker kept apart, a gate that
// moves before the publication, after it, while a scope is open, a model that is edited or deleted, settings that change and then return (no
// revival), generations (a late result of an old generation is dropped), the capacity (oldest FINISHED record goes first, a Running one never),
// list() with a resolver that re-enters the store, and a short multi-thread stress.
//
// Part C drives the coordinator with a fake session (manual clock, one manual timer per ticket): one attempt per ticket, the newest request
// retires the older ones before they start and while they run (the runner is used by one ticket at a time, a busy runner does not swallow the
// pending ticket, the late result of a retired ticket never reaches the store), a deadline that passes while a ticket waits for the runner, a stop
// recorded before the deadline, an expired ticket that is never sent, a gate that moves between the acceptance and the start, cancel(), a full
// store, generations that are never reused, timers that are ended, and a short multi-thread stress. Controlled barriers (a gate object the fake
// session waits on) order the races; the only real waiting is on those barriers (with a 60 s cap that only fails the test) and the stress.
//
// No file, no network, no OS credential store, no Qt. Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/inmemory/InMemoryRepositories.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"
#include "ai/application/providers/RoleLoopProbeCoordinator.hpp"
#include "ai/application/providers/RoleLoopProbeDeadline.hpp"
#include "ai/application/providers/RoleLoopProbeRunner.hpp"
#include "ai/application/providers/RoleLoopProbeStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace ai;
using namespace ai::application;
using namespace std::chrono_literals;
using providers::FailedTurnFacts;
using providers::IProviderAgentSession;
using providers::NextTurnToolPolicy;
using providers::ProviderAgentFinishReason;
using providers::ProviderAgentSessionRequest;
using providers::ProviderAgentTurnResponse;
using providers::TurnDispatch;
using TurnResult = common::Result<ProviderAgentTurnResponse>;
using SteadyPoint = std::chrono::steady_clock::time_point;
using json = nlohmann::json;
using ProbeFreshness = RoleLoopProbeFreshness;
using RunStatus = RoleLoopProbeRunStatus;
using ProbeOutcome = RoleLoopProbeOutcome;
using ProbeRole = RoleLoopProbeRole;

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

template <typename T>
T must(const common::Result<T>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code);
    return result.value();
}

void mustVoid(const common::Result<void>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error("setup failed: " + what + ": " + result.error()->code);
}

// ---- the catalog -----------------------------------------------------------------------------------------------------------------------
const std::string kMarker = formatRoleLoopProbeMarker(0x0123456789abcdefULL, 0xfedcba9876543210ULL);
const std::string kContent = std::string(kRoleLoopProbeContentPrefix) + kMarker;
const char* const kReadArguments = R"({"path":"probe/note.txt"})";
constexpr std::chrono::milliseconds kTurnTimeout {30'000};

struct Catalog {
    InMemoryProviderRepository providers;
    InMemoryModelRepository models {providers};
    ProviderCatalogService service {providers, models};
    ProviderId localId;
    ModelId modelA;
    ModelId modelB;

    ModelId addModel(const std::string& apiModelId)
    {
        CreateModelRequest request;
        request.providerId = localId;
        request.apiModelId = apiModelId;
        request.displayName = apiModelId;
        request.contextWindowTokens = 32768;
        request.maxOutputTokens = 4096;
        const ModelId id = must(service.createModel(request), "model " + apiModelId);
        mustVoid(service.setModelAgentToolAdmission(id, true), "grant " + apiModelId);
        return id;
    }

    Catalog()
    {
        localId = must(service.createProvider({"local provider", "local", "http://127.0.0.1:11434/v1", true, std::nullopt}), "provider");
        modelA = addModel("qwen3:8b");
        modelB = addModel("qwen3:14b");
    }

    [[nodiscard]] RoleLoopProbeRequest request(ProbeRole role = ProbeRole::Planner, const std::string& model = {}) const
    {
        RoleLoopProbeRequest value;
        value.role = role;
        value.providerId = localId;
        value.modelId = model.empty() ? modelA : model;
        value.marker = kMarker;
        value.roleTurnTimeout = kTurnTimeout;
        return value;
    }
    [[nodiscard]] RoleLoopProbeKey key(ProbeRole role = ProbeRole::Planner, const std::string& model = {}) const
    {
        return RoleLoopProbeKey {localId, model.empty() ? modelA : model, role};
    }
    void touchModel() { mustVoid(service.setModelEnabled(modelA, true), "touch model"); }
    void touchProvider() { mustVoid(service.setProviderEnabled(localId, true), "touch provider"); }
};

const RoleLoopProbeSettings kSettings {kTurnTimeout, kRoleLoopProbeScenarioVersion};

RoleLoopProbeResult resultOf(ProbeOutcome outcome, ProbeRole role = ProbeRole::Planner, const char* code = "")
{
    RoleLoopProbeResult result;
    result.role = role;
    result.outcome = outcome;
    result.code = code;
    result.requestedOutputTokens = 1000;
    return result;
}

// =====================================================================================================================================
// PART S: the store
// =====================================================================================================================================
struct StoreWorld {
    Catalog catalog;
    RoleLoopProbeStore store;
    explicit StoreWorld(std::size_t capacity = kRoleLoopProbeStoreCapacity) : store(catalog.service, capacity) {}

    [[nodiscard]] RoleLoopProbeBeginStatus begin(const RoleLoopProbeKey& key, std::uint64_t generation)
    {
        return store.begin(key, generation, kSettings, takeRoleLoopProbeGates(catalog.service, catalog.localId));
    }
    // begin + publish of a finished record in one step
    void finished(const RoleLoopProbeKey& key, std::uint64_t generation, ProbeOutcome outcome = ProbeOutcome::Verified)
    {
        static_cast<void>(begin(key, generation));
        static_cast<void>(store.publish(key, generation, resultOf(outcome, key.role)));
    }
};

void storeBasicTests()
{
    {   // unknown key, Running, Fresh
        StoreWorld w;
        const auto none = w.store.snapshot(w.catalog.key(), kSettings);
        check(none.freshness == ProbeFreshness::NotChecked && !none.result.has_value() && !none.verified() && none.key == w.catalog.key(),
            "S1: an unknown key is NotChecked");
        check(w.begin(w.catalog.key(), 1) == RoleLoopProbeBeginStatus::Started, "S1: begin starts");
        const auto running = w.store.snapshot(w.catalog.key(), kSettings);
        check(running.freshness == ProbeFreshness::Running && !running.result.has_value() && running.generation == 1 && !running.verified(),
            "S1: a begun record is Running without a result");
        check(w.store.publish(w.catalog.key(), 1, resultOf(ProbeOutcome::Verified)) == RoleLoopProbePublishStatus::PublishedFresh, "S1: publish with unchanged gates is Fresh");
        const auto fresh = w.store.snapshot(w.catalog.key(), kSettings);
        check(fresh.freshness == ProbeFreshness::Fresh && fresh.verified() && fresh.result.has_value() && fresh.result->requestedOutputTokens == 1000
                && fresh.settings == kSettings && fresh.staleReason == RoleLoopProbeStaleReason::None,
            "S1: the published record is Fresh, Verified, with its requested output limit and settings");
    }
    {   // roles and models are separate
        StoreWorld w;
        w.finished(w.catalog.key(ProbeRole::Planner), 1, ProbeOutcome::Verified);
        w.finished(w.catalog.key(ProbeRole::Worker), 2, ProbeOutcome::FinalRejected);
        w.finished(w.catalog.key(ProbeRole::Planner, w.catalog.modelB), 3, ProbeOutcome::TurnFailed);
        const auto planner = w.store.snapshot(w.catalog.key(ProbeRole::Planner), kSettings);
        const auto worker = w.store.snapshot(w.catalog.key(ProbeRole::Worker), kSettings);
        const auto other = w.store.snapshot(w.catalog.key(ProbeRole::Planner, w.catalog.modelB), kSettings);
        check(planner.verified() && !worker.verified() && worker.result->outcome == ProbeOutcome::FinalRejected && other.result->outcome == ProbeOutcome::TurnFailed,
            "S2: Planner, Worker and another model are stored apart");
        check(planner.generation == 1 && worker.generation == 2 && other.generation == 3 && w.store.size() == 3, "S2: each keeps its generation");
    }
    {   // a gate that moves BEFORE the publication
        StoreWorld w;
        static_cast<void>(w.begin(w.catalog.key(), 1));
        w.catalog.touchModel();
        check(w.store.publish(w.catalog.key(), 1, resultOf(ProbeOutcome::Verified)) == RoleLoopProbePublishStatus::PublishedStale,
            "S3: a gate that moved before the publication makes the record Stale");
        const auto view = w.store.snapshot(w.catalog.key(), kSettings);
        check(view.freshness == ProbeFreshness::Stale && view.staleReason == RoleLoopProbeStaleReason::ConfigChanged && !view.verified(),
            "S3: Stale / ConfigChanged, never verified");
        check(view.result.has_value() && view.result->outcome == ProbeOutcome::ConfigChanged && view.result->overriddenOutcome == ProbeOutcome::Verified
                && view.result->code == "role_probe.stale",
            "S3: a stale Verified is shown as ConfigChanged with the replaced Verified visible");
    }
    {   // a stale record of another outcome is shown as it is
        StoreWorld w;
        static_cast<void>(w.begin(w.catalog.key(), 1));
        w.catalog.touchProvider();
        static_cast<void>(w.store.publish(w.catalog.key(), 1, resultOf(ProbeOutcome::TurnFailed, ProbeRole::Planner, "provider.network_error")));
        const auto view = w.store.snapshot(w.catalog.key(), kSettings);
        check(view.freshness == ProbeFreshness::Stale && view.result->outcome == ProbeOutcome::TurnFailed && view.result->code == "provider.network_error"
                && !view.result->overriddenOutcome.has_value(),
            "S4: a stale refusal keeps its outcome and code for diagnosis");
    }
    {   // a gate that moves AFTER the publication, found by a read and latched
        StoreWorld w;
        w.finished(w.catalog.key(), 1);
        check(w.store.snapshot(w.catalog.key(), kSettings).verified(), "S5: fresh before the edit");
        w.catalog.touchModel();
        const auto stale = w.store.snapshot(w.catalog.key(), kSettings);
        check(stale.freshness == ProbeFreshness::Stale && stale.staleReason == RoleLoopProbeStaleReason::ConfigChanged && !stale.verified()
                && stale.result->outcome == ProbeOutcome::ConfigChanged,
            "S5: an edit after the publication is found at the next read");
        check(w.store.snapshot(w.catalog.key(), kSettings).freshness == ProbeFreshness::Stale, "S5: and stays Stale");
    }
    {   // the provider gate, and a deleted model
        StoreWorld w;
        w.finished(w.catalog.key(), 1);
        w.finished(w.catalog.key(ProbeRole::Planner, w.catalog.modelB), 2);
        w.catalog.touchProvider();
        check(w.store.snapshot(w.catalog.key(), kSettings).freshness == ProbeFreshness::Stale
                && w.store.snapshot(w.catalog.key(ProbeRole::Planner, w.catalog.modelB), kSettings).freshness == ProbeFreshness::Stale,
            "S6: a provider edit makes every record of that provider Stale");
        StoreWorld d;
        d.finished(d.catalog.key(), 1);
        d.finished(d.catalog.key(ProbeRole::Planner, d.catalog.modelB), 2);
        mustVoid(d.catalog.service.deleteModel(d.catalog.modelB), "delete model");
        check(d.store.snapshot(d.catalog.key(ProbeRole::Planner, d.catalog.modelB), kSettings).freshness == ProbeFreshness::Stale,
            "S6: the record of the DELETED model itself becomes Stale");
        check(d.store.snapshot(d.catalog.key(), kSettings).freshness == ProbeFreshness::Stale, "S6: a model deleted through the service makes the other records of the provider Stale");
    }
    {   // a scope that is open at publication and at reading
        StoreWorld w;
        static_cast<void>(w.begin(w.catalog.key(), 1));
        {
            MutationScope scope(w.catalog.service.modelConfigGate(), w.catalog.localId);
            check(w.store.publish(w.catalog.key(), 1, resultOf(ProbeOutcome::Verified)) == RoleLoopProbePublishStatus::PublishedStale,
                "S7: a mutation scope open at the publication -> Stale");
        }
        check(w.store.snapshot(w.catalog.key(), kSettings).freshness == ProbeFreshness::Stale, "S7: closing the scope does not bring it back");
        StoreWorld r;
        r.finished(r.catalog.key(), 1);
        {
            MutationScope scope(r.catalog.service.configGate(), r.catalog.localId);
            check(r.store.snapshot(r.catalog.key(), kSettings).freshness == ProbeFreshness::Stale, "S7: a scope open at a read -> Stale");
        }
        check(r.store.snapshot(r.catalog.key(), kSettings).freshness == ProbeFreshness::Stale, "S7: latched after the scope closed");
    }
    {   // settings: a change makes it Stale and a return to the old value does not revive it
        StoreWorld w;
        w.finished(w.catalog.key(), 1);
        RoleLoopProbeSettings longer = kSettings;
        longer.roleTurnTimeout = kTurnTimeout + 1000ms;
        const auto changed = w.store.snapshot(w.catalog.key(), longer);
        check(changed.freshness == ProbeFreshness::Stale && changed.staleReason == RoleLoopProbeStaleReason::SettingsChanged && !changed.verified(),
            "S8: another role timeout -> Stale / SettingsChanged");
        check(w.store.snapshot(w.catalog.key(), kSettings).freshness == ProbeFreshness::Stale, "S8: the old settings do not bring the record back");
        StoreWorld v;
        v.finished(v.catalog.key(), 1);
        RoleLoopProbeSettings newer = kSettings;
        newer.scenarioVersion = kRoleLoopProbeScenarioVersion + 1;
        check(v.store.snapshot(v.catalog.key(), newer).staleReason == RoleLoopProbeStaleReason::SettingsChanged, "S8: another scenario version -> SettingsChanged");
    }
    {   // an ordinary read of an unchanged record never makes it stale
        StoreWorld w;
        w.finished(w.catalog.key(), 1);
        for (int i = 0; i < 5; ++i) check(w.store.snapshot(w.catalog.key(), kSettings).verified(), "S9: repeated reads of an unchanged record stay Fresh");
    }
    {   // TimedOut and Cancelled are kept like any finished outcome
        StoreWorld w;
        w.finished(w.catalog.key(ProbeRole::Planner), 1, ProbeOutcome::TimedOut);
        w.finished(w.catalog.key(ProbeRole::Worker), 2, ProbeOutcome::Cancelled);
        const auto a = w.store.snapshot(w.catalog.key(ProbeRole::Planner), kSettings);
        const auto b = w.store.snapshot(w.catalog.key(ProbeRole::Worker), kSettings);
        check(a.freshness == ProbeFreshness::Fresh && a.result->outcome == ProbeOutcome::TimedOut && b.freshness == ProbeFreshness::Fresh && b.result->outcome == ProbeOutcome::Cancelled
                && !a.verified() && !b.verified(),
            "S10: TimedOut and Cancelled are stored for diagnosis and are never verified");
    }
}

void storeGenerationTests()
{
    {   // a late result of an old generation is dropped
        StoreWorld w;
        static_cast<void>(w.begin(w.catalog.key(), 1));
        static_cast<void>(w.begin(w.catalog.key(), 2));
        check(w.store.publish(w.catalog.key(), 1, resultOf(ProbeOutcome::Verified)) == RoleLoopProbePublishStatus::Dropped, "S11: the old generation cannot publish");
        check(w.store.snapshot(w.catalog.key(), kSettings).freshness == ProbeFreshness::Running && w.store.snapshot(w.catalog.key(), kSettings).generation == 2,
            "S11: and changes nothing");
        check(w.store.publish(w.catalog.key(), 2, resultOf(ProbeOutcome::FinalRejected)) == RoleLoopProbePublishStatus::PublishedFresh, "S11: the new generation publishes");
        check(w.store.publish(w.catalog.key(), 2, resultOf(ProbeOutcome::Verified)) == RoleLoopProbePublishStatus::Dropped, "S11: a record is published once");
        check(w.store.snapshot(w.catalog.key(), kSettings).result->outcome == ProbeOutcome::FinalRejected, "S11: the first publication stands");
    }
    {   // release: only the Running record of exactly that generation
        StoreWorld w;
        static_cast<void>(w.begin(w.catalog.key(), 1));
        static_cast<void>(w.begin(w.catalog.key(), 2));
        w.store.release(w.catalog.key(), 1);
        check(w.store.snapshot(w.catalog.key(), kSettings).generation == 2, "S12: releasing an old generation changes nothing");
        w.store.release(w.catalog.key(), 2);
        check(w.store.snapshot(w.catalog.key(), kSettings).freshness == ProbeFreshness::NotChecked && w.store.size() == 0, "S12: releasing the Running record erases it");
        w.finished(w.catalog.key(), 3);
        w.store.release(w.catalog.key(), 3);
        check(w.store.snapshot(w.catalog.key(), kSettings).verified(), "S12: a finished record is not released");
        check(w.store.publish(w.catalog.key(), 9, resultOf(ProbeOutcome::Verified)) == RoleLoopProbePublishStatus::Dropped, "S12: publishing for an unknown generation is dropped");
        check(w.store.publish(w.catalog.key(ProbeRole::Worker), 1, resultOf(ProbeOutcome::Verified)) == RoleLoopProbePublishStatus::Dropped, "S12: publishing for an unknown key is dropped");
    }
    {   // a new begin replaces a finished record
        StoreWorld w;
        w.finished(w.catalog.key(), 1);
        static_cast<void>(w.begin(w.catalog.key(), 2));
        const auto view = w.store.snapshot(w.catalog.key(), kSettings);
        check(view.freshness == ProbeFreshness::Running && !view.result.has_value() && w.store.size() == 1, "S13: a new request replaces the finished record of its key");
    }
}

void storeCapacityTests()
{
    {   // the default is 64; the oldest FINISHED record goes first
        StoreWorld w;
        check(w.store.capacity() == 64, "S14: the default capacity is 64");
        std::vector<RoleLoopProbeKey> keys;
        for (int i = 0; i < 65; ++i) {
            keys.push_back(RoleLoopProbeKey {w.catalog.localId, "model-" + std::to_string(i), ProbeRole::Planner});
            w.finished(keys.back(), static_cast<std::uint64_t>(i + 1));
            if (i < 64) check(w.store.size() == static_cast<std::size_t>(i + 1), "S14: grows up to the capacity");
        }
        check(w.store.size() == 64, "S14: never above 64");
        check(w.store.snapshot(keys[0], kSettings).freshness == ProbeFreshness::NotChecked, "S14: the oldest finished record was evicted -> NotChecked");
        bool restPresent = true;
        for (std::size_t i = 1; i < keys.size(); ++i) restPresent = restPresent && w.store.snapshot(keys[i], kSettings).result.has_value();
        check(restPresent, "S14: all the others are still there");
    }
    {   // a Running record is never evicted; Stale ones are evicted by age like any finished one
        StoreWorld w(3);
        const RoleLoopProbeKey k1 {w.catalog.localId, "m1", ProbeRole::Planner};
        const RoleLoopProbeKey k2 {w.catalog.localId, "m2", ProbeRole::Planner};
        const RoleLoopProbeKey k3 {w.catalog.localId, "m3", ProbeRole::Planner};
        const RoleLoopProbeKey k4 {w.catalog.localId, "m4", ProbeRole::Planner};
        static_cast<void>(w.begin(k1, 1));   // Running, the oldest of all
        w.finished(k2, 2);
        w.catalog.touchProvider();            // k2 becomes Stale on its next read (kept until evicted)
        static_cast<void>(w.store.snapshot(k2, kSettings));
        w.finished(k3, 3);
        w.finished(k4, 4);
        check(w.store.snapshot(k1, kSettings).freshness == ProbeFreshness::Running, "S15: the Running record survives although it is the oldest");
        check(w.store.snapshot(k2, kSettings).freshness == ProbeFreshness::NotChecked, "S15: the oldest finished one - a Stale record - was evicted first");
        check(w.store.snapshot(k3, kSettings).result.has_value() && w.store.snapshot(k4, kSettings).result.has_value() && w.store.size() == 3, "S15: the newer ones stay");
    }
    {   // nothing to evict
        StoreWorld w(2);
        const RoleLoopProbeKey k1 {w.catalog.localId, "m1", ProbeRole::Planner};
        const RoleLoopProbeKey k2 {w.catalog.localId, "m2", ProbeRole::Planner};
        const RoleLoopProbeKey k3 {w.catalog.localId, "m3", ProbeRole::Planner};
        static_cast<void>(w.begin(k1, 1));
        static_cast<void>(w.begin(k2, 2));
        check(w.begin(k3, 3) == RoleLoopProbeBeginStatus::Full && w.store.size() == 2 && w.store.snapshot(k3, kSettings).freshness == ProbeFreshness::NotChecked,
            "S16: with only Running records a new key is refused and nothing is stored");
        check(w.begin(k1, 4) == RoleLoopProbeBeginStatus::Started, "S16: an existing key is still replaced");
    }
}

void storeListTests()
{
    StoreWorld w;
    w.finished(w.catalog.key(ProbeRole::Planner), 1);
    w.finished(w.catalog.key(ProbeRole::Worker), 2);
    static_cast<void>(w.begin(w.catalog.key(ProbeRole::Planner, w.catalog.modelB), 3));
    int calls = 0;
    const auto views = w.store.list([&](const RoleLoopProbeKey& key) {
        ++calls;
        static_cast<void>(w.store.size());   // re-enters the store: the resolver runs outside the lock
        RoleLoopProbeSettings settings = kSettings;
        if (key.role == ProbeRole::Worker) settings.roleTurnTimeout += 1ms;   // only the Worker's settings changed
        return settings;
    });
    check(views.size() == 3 && calls == 3, "S17: list covers every record and asks for each key's settings");
    int fresh = 0;
    int stale = 0;
    int running = 0;
    for (const auto& view : views) {
        if (view.freshness == ProbeFreshness::Fresh) ++fresh;
        if (view.freshness == ProbeFreshness::Stale) ++stale;
        if (view.freshness == ProbeFreshness::Running) ++running;
        check(!(view.freshness == ProbeFreshness::Stale && view.verified()), "S17: a Stale view is never verified");
    }
    check(fresh == 1 && stale == 1 && running == 1, "S17: Planner Fresh, Worker Stale (settings), the other Running");
    {   // without a resolver the settings are UNKNOWN: nothing is shown Verified and nothing is latched
        const auto unknown = w.store.list(nullptr);
        bool noneVerified = unknown.size() == 3;
        int unknownStale = 0;
        for (const auto& view : unknown) {
            noneVerified = noneVerified && !view.verified();
            if (view.freshness == ProbeFreshness::Stale && view.staleReason == RoleLoopProbeStaleReason::SettingsChanged) ++unknownStale;
        }
        check(noneVerified && unknownStale == 2, "S17: with no resolver the finished records are listed Stale (settings unknown), never Verified");
        check(w.store.snapshot(w.catalog.key(ProbeRole::Planner), kSettings).verified(), "S17: and that did not latch anything: the Planner record is still Fresh");
    }
    {   // a resolver that re-enters the store and latches the record Stale: list() reads the record again after the resolver returned
        StoreWorld r;
        r.finished(r.catalog.key(ProbeRole::Planner), 1);
        r.finished(r.catalog.key(ProbeRole::Worker), 2);
        const auto latchedViews = r.store.list([&](const RoleLoopProbeKey& key) {
            if (key.role == ProbeRole::Planner) {
                RoleLoopProbeSettings other = kSettings;
                other.roleTurnTimeout += 5ms;
                static_cast<void>(r.store.snapshot(key, other));   // latches the Planner record Stale
            }
            return kSettings;   // ... and then claims that nothing changed
        });
        int latchedFresh = 0;
        int latchedStale = 0;
        for (const auto& view : latchedViews) {
            if (view.key.role == ProbeRole::Planner) {
                check(view.freshness == ProbeFreshness::Stale && !view.verified(), "S17: a record the resolver latched meanwhile is listed Stale, not Verified");
            }
            if (view.freshness == ProbeFreshness::Fresh) ++latchedFresh;
            if (view.freshness == ProbeFreshness::Stale) ++latchedStale;
        }
        check(latchedFresh == 1 && latchedStale == 1, "S17: the other record is unaffected");
    }
    {   // a resolver that replaces or releases a record meanwhile
        StoreWorld r;
        r.finished(r.catalog.key(ProbeRole::Planner), 1);
        r.finished(r.catalog.key(ProbeRole::Worker), 2);
        const auto replacedViews = r.store.list([&](const RoleLoopProbeKey& key) {
            if (key.role == ProbeRole::Planner) static_cast<void>(r.begin(key, 10));   // replaced by a Running record of a new generation
            return kSettings;
        });
        bool replacedSeen = false;
        for (const auto& view : replacedViews) {
            if (view.key.role == ProbeRole::Planner) replacedSeen = view.freshness == ProbeFreshness::Running && view.generation == 10 && !view.result.has_value();
        }
        check(replacedViews.size() == 2 && replacedSeen, "S17: a record replaced by the resolver is listed as it is NOW (Running, generation 10), not as it was copied");
        StoreWorld g;
        static_cast<void>(g.begin(g.catalog.key(ProbeRole::Planner), 1));
        static_cast<void>(g.begin(g.catalog.key(ProbeRole::Worker), 2));
        const auto gone = g.store.list([&](const RoleLoopProbeKey& key) {
            if (key.role == ProbeRole::Planner) g.store.release(g.catalog.key(ProbeRole::Worker), 2);   // the Worker record vanishes before its turn
            return kSettings;
        });
        check(gone.size() == 1 && gone[0].key.role == ProbeRole::Planner, "S17: a record that vanished while the resolver ran is not listed");
    }
    check(w.store.snapshot(w.catalog.key(ProbeRole::Worker), kSettings).freshness == ProbeFreshness::Stale, "S17: the staleness found by list() is latched");
}

void storeStressTests()
{
    // Writers begin / publish / release random generations of a few keys while readers snapshot and list: every view is a consistent one.
    StoreWorld w(4);
    std::atomic<std::uint64_t> generation {0};
    std::atomic<bool> bad {false};
    std::atomic<bool> go {false};
    std::vector<RoleLoopProbeKey> keys;
    for (int i = 0; i < 6; ++i) keys.push_back(RoleLoopProbeKey {w.catalog.localId, "m" + std::to_string(i), ProbeRole::Planner});
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            while (!go) std::this_thread::yield();
            for (int i = 0; i < 300; ++i) {
                const RoleLoopProbeKey& key = keys[static_cast<std::size_t>((i + t) % static_cast<int>(keys.size()))];
                const std::uint64_t g = ++generation;
                static_cast<void>(w.store.begin(key, g, kSettings, takeRoleLoopProbeGates(w.catalog.service, w.catalog.localId)));
                if (i % 3 == 0) w.store.release(key, g);
                else static_cast<void>(w.store.publish(key, g, resultOf(ProbeOutcome::Verified)));
            }
        });
    }
    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&] {
            while (!go) std::this_thread::yield();
            for (int i = 0; i < 300; ++i) {
                for (const auto& view : w.store.list([](const RoleLoopProbeKey&) { return kSettings; })) {
                    const bool resultOk = (view.freshness == ProbeFreshness::Fresh || view.freshness == ProbeFreshness::Stale) == view.result.has_value();
                    if (!resultOk || view.generation == 0 || view.verified() != (view.freshness == ProbeFreshness::Fresh && view.result->verified())) bad = true;
                }
            }
        });
    }
    go = true;
    for (auto& thread : threads) thread.join();
    check(!bad, "S18: under concurrent begin / publish / release / list every view is consistent");
    check(w.store.size() <= 4, "S18: the capacity holds under concurrency");
}

// =====================================================================================================================================
// PART C: the coordinator
// =====================================================================================================================================
class ManualClock final : public IRoleLoopProbeClock {
public:
    ManualClock() : ticks_(std::chrono::duration_cast<std::chrono::steady_clock::duration>(1'000'000ms).count()) {}
    [[nodiscard]] SteadyPoint now() const noexcept override { return SteadyPoint {std::chrono::steady_clock::duration {ticks_.load()}}; }
    void advance(std::chrono::milliseconds by) { ticks_ += std::chrono::duration_cast<std::chrono::steady_clock::duration>(by).count(); }

private:
    std::atomic<std::chrono::steady_clock::rep> ticks_;
};

class ManualTimer final : public IRoleLoopProbeTimer {
public:
    std::atomic<int> armCalls {0};
    std::atomic<int> disarmCalls {0};

    [[nodiscard]] bool arm(SteadyPoint, std::function<void()> onExpire) noexcept override
    {
        ++armCalls;
        const std::lock_guard<std::mutex> lock(mutex_);
        callback_ = std::move(onExpire);
        return true;
    }
    void disarm() noexcept override
    {
        ++disarmCalls;
        const std::lock_guard<std::mutex> lock(mutex_);
        callback_ = nullptr;
    }
    void fire()
    {
        std::function<void()> callback;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            callback = callback_;
        }
        if (callback) callback();
    }

private:
    std::mutex mutex_;
    std::function<void()> callback_;
};

// A barrier the fake session waits on: it ignores stop requests on purpose (a busy runner that keeps the runner after its ticket was retired).
class Latch {
public:
    void markEntered()
    {
        { const std::lock_guard<std::mutex> lock(mutex_); entered_ = true; }
        cv_.notify_all();
    }
    void release()
    {
        { const std::lock_guard<std::mutex> lock(mutex_); released_ = true; }
        cv_.notify_all();
    }
    bool waitEntered()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, 60s, [this] { return entered_; });
    }
    bool waitReleased()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, 60s, [this] { return released_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool entered_ {false};
    bool released_ {false};
};

std::string jsonString(const std::string& text) { return json(text).dump(); }

std::string plannerFinalText(const std::string& objective)
{
    const std::string task = std::string(R"J({"id":"t1","objective":)J") + jsonString(objective)
        + R"J(,"role":"worker","assigneeMemberId":"probe-worker","dependencies":[],"writePaths":[],"baselineRequiredReadPaths":[],)J"
        + R"J("proposedDependencyReadPaths":[],"referencePaths":[],"excludedPaths":[],"deferredPaths":[],"acceptanceCriteria":[],)J"
        + R"J("contextReferences":[],"requestedCapability":"inspect","acceptanceContract":{"schemaVersion":"execution-acceptance.v1",)J"
        + R"J("requirements":[{"id":"r1","description":"probe","requiredOutputs":[],"verificationKind":"inspect_paths",)J"
        + R"J("verificationProfileId":null,"verificationBuildProfileId":null,"verificationTargetId":null,"verificationArguments":[],)J"
        + R"J("required":true,"verificationBootstrapPending":false}]}})J";
    return std::string(R"J({"schemaVersion":"execution-manifest-draft.v1","coordinationTasks":[],"workTasks":[)J") + task
        + R"J(],"requestedMaxParallelism":1,"requestedTokenBudget":null,"requestedCostMicros":null,"bootstrapDeclaration":null})J";
}

AgentToolCall callOf(const std::string& id, const std::string& tool, const std::string& arguments)
{
    AgentToolCall call;
    call.callId = id;
    call.toolName = tool;
    call.argumentsJson = arguments;
    return call;
}

TurnResult answer(ProviderAgentFinishReason reason, std::vector<AgentToolCall> calls = {})
{
    ProviderAgentTurnResponse response;
    response.finishReason = reason;
    response.toolCalls = std::move(calls);
    response.dispatch = TurnDispatch::MaybeSent;
    response.usage.inputTokens = 10;
    response.usage.outputTokens = 5;
    response.usageExplicitlyReported = true;
    return TurnResult::ok(std::move(response));
}

TurnResult goodFirst() { return answer(ProviderAgentFinishReason::ToolUse, {callOf("call-1", kRoleLoopProbeReadToolName, kReadArguments)}); }
TurnResult goodSecond()
{
    return answer(ProviderAgentFinishReason::ToolUse, {callOf("call-2", "submit_execution_manifest_draft", plannerFinalText(kContent))});
}

struct FakeState {
    std::atomic<int> created {0};
    std::atomic<int> begins {0};
    std::atomic<int> submits {0};
    std::atomic<int> active {0};
    std::atomic<int> maxActive {0};
    std::mutex mutex;
    std::vector<std::string> events;
    // index = the order of beginSession calls, from 0
    std::function<TurnResult(int, std::stop_token)> first = [](int, std::stop_token) { return goodFirst(); };

    void log(const std::string& event)
    {
        const std::lock_guard<std::mutex> lock(mutex);
        events.push_back(event);
    }
    [[nodiscard]] int indexOf(const std::string& event)
    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto found = std::find(events.begin(), events.end(), event);
        return found == events.end() ? -1 : static_cast<int>(found - events.begin());
    }
};

class FakeSession final : public IProviderAgentSession {
public:
    explicit FakeSession(FakeState& state) : state_(state) { ++state_.created; }

    TurnResult beginSession(const ProviderAgentSessionRequest&, std::stop_token stop) override
    {
        const int index = state_.begins++;
        const int now = ++state_.active;
        int seen = state_.maxActive.load();
        while (now > seen && !state_.maxActive.compare_exchange_weak(seen, now)) {}
        TurnResult result = state_.first(index, std::move(stop));
        --state_.active;
        return result;
    }
    TurnResult submitToolResults(std::vector<AgentToolResult>, std::stop_token, std::optional<NextTurnToolPolicy>) override
    {
        ++state_.submits;
        return goodSecond();
    }
    FailedTurnFacts takeFailedTurnFacts() noexcept override { return FailedTurnFacts {}; }

private:
    FakeState& state_;
};

class FakeFactory final : public providers::IProviderAgentSessionFactory {
public:
    explicit FakeFactory(FakeState& state) : state_(state) {}

    // Called first by every createSession; it may throw (a factory that fails in a way the runner does not catch).
    std::function<void()> beforeCreate;

    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(const ProviderId&, const std::string&) override
    {
        if (beforeCreate) beforeCreate();
        return common::Result<std::unique_ptr<IProviderAgentSession>>::ok(std::make_unique<FakeSession>(state_));
    }
    common::Result<std::unique_ptr<IProviderAgentSession>> createSession(
        const ProviderId& providerId, const std::string& kind, const providers::AgentSessionModelRef&) override
    {
        return createSession(providerId, kind);
    }

private:
    FakeState& state_;
};

struct World {
    Catalog catalog;
    FakeState state;
    FakeFactory factory {state};
    RoleLoopProbeRunner runner {catalog.service, factory};
    RoleLoopProbeStore store;
    std::shared_ptr<ManualClock> clock {std::make_shared<ManualClock>()};
    std::mutex timersMutex;
    std::vector<std::shared_ptr<ManualTimer>> timers;
    std::unique_ptr<RoleLoopProbeCoordinator> coordinator;

    explicit World(std::size_t capacity = kRoleLoopProbeStoreCapacity) : store(catalog.service, capacity)
    {
        RoleLoopProbeCoordinatorConfig config;
        config.clock = clock;
        config.queuePoll = 5ms;
        config.timerFactory = [this] {
            auto timer = std::make_shared<ManualTimer>();
            const std::lock_guard<std::mutex> lock(timersMutex);
            timers.push_back(timer);
            return std::static_pointer_cast<IRoleLoopProbeTimer>(timer);
        };
        coordinator = std::make_unique<RoleLoopProbeCoordinator>(catalog.service, runner, store, config);
    }
    [[nodiscard]] RoleLoopProbeView view(const RoleLoopProbeKey& key) const { return store.snapshot(key, kSettings); }
    [[nodiscard]] std::shared_ptr<ManualTimer> timer(std::size_t index)
    {
        const std::lock_guard<std::mutex> lock(timersMutex);
        return index < timers.size() ? timers[index] : nullptr;
    }
};

void coordinatorBasicTests()
{
    {   // a ticket: Running after the acceptance, one attempt, Fresh and Verified after the run
        World w;
        auto ticket = w.coordinator->accept(w.catalog.request());
        check(ticket.valid() && ticket.generation() == 1 && ticket.key() == w.catalog.key(), "C1: a valid ticket of generation 1 for its key");
        check(w.view(w.catalog.key()).freshness == ProbeFreshness::Running, "C1: the acceptance makes the record Running");
        const auto report = w.coordinator->run(ticket);
        check(report.status == RunStatus::Completed && report.generation == 1 && report.result.has_value() && report.result->verified(), "C1: Completed with the runner's result");
        const auto view = w.view(w.catalog.key());
        check(view.verified() && view.generation == 1 && w.state.begins == 1 && w.state.submits == 1, "C1: the store holds the Fresh Verified record, one session, two turns");
        const auto again = w.coordinator->run(ticket);
        check(again.status == RunStatus::AlreadyRun && !again.result.has_value() && w.state.begins == 1, "C2: a second run of the same ticket is refused, the runner is not called again");
        check(!w.coordinator->cancel(ticket), "C2: a finished ticket cannot be cancelled");
    }
    {   // a default handle
        World w;
        RoleLoopProbeTicket none;
        check(!none.valid() && none.generation() == 0 && w.coordinator->run(none).status == RunStatus::NotAccepted && !w.coordinator->cancel(none),
            "C3: a default handle is not a ticket");
    }
    {   // Planner and Worker of one model are separate records
        World w;
        auto planner = w.coordinator->accept(w.catalog.request(ProbeRole::Planner));
        check(w.coordinator->run(planner).status == RunStatus::Completed, "C4: the Planner ticket completes");
        auto worker = w.coordinator->accept(w.catalog.request(ProbeRole::Worker));
        const auto report = w.coordinator->run(worker);   // the fake answers with a Planner final: the Worker check is rejected, not overwritten
        check(report.status == RunStatus::Completed && report.result.has_value() && !report.result->verified(), "C4: the Worker ticket completes with its own outcome");
        check(w.view(w.catalog.key(ProbeRole::Planner)).verified() && !w.view(w.catalog.key(ProbeRole::Worker)).verified() && w.store.size() == 2,
            "C4: the Planner record is not touched by the Worker check");
        check(planner.generation() < worker.generation(), "C4: generations only grow");
    }
    {   // an external stop recorded before the deadline: published as Cancelled without the runner
        World w;
        std::stop_source external;
        auto ticket = w.coordinator->accept(w.catalog.request(), external.get_token());
        external.request_stop();
        const auto report = w.coordinator->run(ticket);
        check(report.status == RunStatus::Completed && report.result->outcome == ProbeOutcome::Cancelled && w.state.created == 0, "C5: an early stop ends the ticket as Cancelled, nothing is created or sent");
        const auto view = w.view(w.catalog.key());
        check(view.freshness == ProbeFreshness::Fresh && view.result->outcome == ProbeOutcome::Cancelled && !view.verified(), "C5: and the Cancelled outcome is stored for diagnosis");
    }
    {   // a stop that is already requested at the acceptance
        World w;
        std::stop_source external;
        external.request_stop();
        auto ticket = w.coordinator->accept(w.catalog.request(), external.get_token());
        const auto report = w.coordinator->run(ticket);
        check(report.status == RunStatus::Completed && report.result->outcome == ProbeOutcome::Cancelled && w.state.created == 0, "C6: a stop requested before the acceptance -> Cancelled");
    }
    {   // an expired deadline that no watchdog announced: the runner itself refuses to start
        World w;
        auto ticket = w.coordinator->accept(w.catalog.request());
        w.clock->advance(kRoleLoopProbeDeadline + 1ms);
        const auto report = w.coordinator->run(ticket);
        check(report.status == RunStatus::Completed && report.result->outcome == ProbeOutcome::TimedOut && w.state.created == 0 && w.state.begins == 0,
            "C7: a ticket whose deadline passed before it started is TimedOut and nothing is sent (the timer never fired)");
        check(w.view(w.catalog.key()).result->outcome == ProbeOutcome::TimedOut, "C7: stored as TimedOut");
    }
    {   // a gate that moves between the acceptance and the start
        World w;
        auto ticket = w.coordinator->accept(w.catalog.request());
        w.catalog.touchModel();
        const auto report = w.coordinator->run(ticket);
        check(report.status == RunStatus::CompletedStale && report.result->outcome == ProbeOutcome::ConfigChanged && report.result->code == "role_probe.config_changed"
                && w.state.created == 0,
            "C8: a gate moved while the ticket waited -> ConfigChanged without a runner call, published Stale");
        const auto view = w.view(w.catalog.key());
        check(view.freshness == ProbeFreshness::Stale && view.staleReason == RoleLoopProbeStaleReason::ConfigChanged && !view.verified(), "C8: the record is Stale");
    }
    {   // a gate that moves during the run is found by the runner and by the publication
        World w;
        w.state.first = [&](int, std::stop_token) {
            w.catalog.touchModel();
            return goodFirst();
        };
        auto ticket = w.coordinator->accept(w.catalog.request());
        const auto report = w.coordinator->run(ticket);
        check(report.status == RunStatus::CompletedStale && report.result->outcome == ProbeOutcome::ConfigChanged && !w.view(w.catalog.key()).verified(),
            "C9: an edit during the run -> ConfigChanged, the record is Stale");
    }
    {   // the store is full of Running records of other keys
        World w(1);
        static_cast<void>(w.store.begin(RoleLoopProbeKey {w.catalog.localId, "other", ProbeRole::Worker}, 999, kSettings, takeRoleLoopProbeGates(w.catalog.service, w.catalog.localId)));
        auto ticket = w.coordinator->accept(w.catalog.request());
        check(ticket.valid() && w.coordinator->run(ticket).status == RunStatus::NotAccepted && w.state.created == 0, "C10: with a full store the ticket is not accepted and nothing runs");
        check(w.store.size() == 1, "C10: the store is unchanged");
    }
}

void coordinatorSupersedeTests()
{
    {   // the newest request retires the pending one before it starts
        World w;
        auto a = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelA));
        auto b = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelB));
        check(a.generation() == 1 && b.generation() == 2, "C11: generations are drawn at the acceptance");
        check(w.view(w.catalog.key(ProbeRole::Planner, w.catalog.modelA)).freshness == ProbeFreshness::NotChecked, "C11: the retired ticket's state is released at once");
        const auto reportA = w.coordinator->run(a);
        check(reportA.status == RunStatus::Superseded && !reportA.result.has_value() && w.state.begins == 0, "C11: the retired ticket never starts");
        const auto reportB = w.coordinator->run(b);
        check(reportB.status == RunStatus::Completed && w.view(w.catalog.key(ProbeRole::Planner, w.catalog.modelB)).verified(), "C11: the newest ticket runs");
        auto c = w.coordinator->accept(w.catalog.request());
        check(c.generation() == 3, "C11: a generation is never reused");
    }
    {   // the same key: the old ticket's release does not touch the new Running record
        World w;
        auto a = w.coordinator->accept(w.catalog.request());
        auto b = w.coordinator->accept(w.catalog.request());
        const auto view = w.view(w.catalog.key());
        check(view.freshness == ProbeFreshness::Running && view.generation == b.generation(), "C12: the newer ticket of the same key keeps its Running record");
        check(w.coordinator->run(a).status == RunStatus::Superseded && w.coordinator->run(b).status == RunStatus::Completed, "C12: only the newer one completes");
    }
    {   // an executing ticket is retired: it keeps the runner until it returns, the next ticket starts only after that, the late result is dropped
        World w;
        Latch gate;
        w.state.first = [&](int index, std::stop_token) {
            if (index == 0) {
                w.state.log("A-enter");
                gate.markEntered();
                static_cast<void>(gate.waitReleased());   // ignores the stop request: the runner stays busy
                w.state.log("A-return");
            } else {
                w.state.log("B-begin");
            }
            return goodFirst();
        };
        auto a = w.coordinator->accept(w.catalog.request());
        RoleLoopProbeRunReport reportA;
        std::thread threadA([&] { reportA = w.coordinator->run(a); });
        check(gate.waitEntered(), "C13: setup: the first ticket entered the runner");
        auto b = w.coordinator->accept(w.catalog.request());
        check(w.view(w.catalog.key()).freshness == ProbeFreshness::Running && w.view(w.catalog.key()).generation == b.generation(), "C13: the newer ticket owns the record");
        RoleLoopProbeRunReport reportB;
        std::thread threadB([&] { reportB = w.coordinator->run(b); });
        gate.release();
        threadA.join();
        threadB.join();
        check(reportA.status == RunStatus::Superseded && !reportA.result.has_value(), "C13: the retired ticket's late result is dropped");
        check(reportB.status == RunStatus::Completed && reportB.result->verified(), "C13: the newest ticket completes");
        check(w.state.indexOf("A-return") >= 0 && w.state.indexOf("B-begin") > w.state.indexOf("A-return"), "C13: the runner is used by the next ticket only after the previous call returned");
        check(w.state.maxActive == 1, "C13: never two tickets inside the runner at once");
        const auto view = w.view(w.catalog.key());
        check(view.verified() && view.generation == b.generation(), "C13: the store holds the newest ticket's result, not the retired one's");
    }
    {   // a ticket waiting behind a busy runner whose deadline passes: it is published as TimedOut without the runner
        World w;
        Latch gate;
        w.state.first = [&](int index, std::stop_token) {
            if (index == 0) {
                gate.markEntered();
                static_cast<void>(gate.waitReleased());
            } else {
                w.state.log("B-begin");
            }
            return goodFirst();
        };
        auto a = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelA));
        RoleLoopProbeRunReport reportA;
        std::thread threadA([&] { reportA = w.coordinator->run(a); });
        check(gate.waitEntered(), "C14: setup: the first ticket entered the runner");
        auto b = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelB));
        RoleLoopProbeRunReport reportB;
        std::thread threadB([&] { reportB = w.coordinator->run(b); });
        w.clock->advance(kRoleLoopProbeDeadline + 1ms);
        const auto timerB = w.timer(1);
        check(timerB != nullptr, "C14: setup: the second ticket has its own timer");
        if (timerB) timerB->fire();   // the watchdog of the WAITING ticket
        threadB.join();               // returns while the runner is still busy with A
        check(reportB.status == RunStatus::Completed && reportB.result->outcome == ProbeOutcome::TimedOut && w.state.indexOf("B-begin") < 0 && w.state.begins == 1,
            "C14: the deadline counts from the acceptance, the wait included: published as TimedOut, the runner was never called for it");
        check(w.view(w.catalog.key(ProbeRole::Planner, w.catalog.modelB)).result->outcome == ProbeOutcome::TimedOut, "C14: stored as TimedOut");
        gate.release();
        threadA.join();
        check(reportA.status == RunStatus::Superseded, "C14: the first ticket was retired by the second");
        check(w.state.maxActive == 1, "C14: one ticket in the runner at a time");
    }
    {   // the same wait with a SILENT watchdog: the deadline is enforced from the clock while the first ticket still holds the runner
        World w;
        Latch gate;
        w.state.first = [&](int index, std::stop_token) {
            if (index == 0) {
                gate.markEntered();
                static_cast<void>(gate.waitReleased());
            } else {
                w.state.log("B-begin");
            }
            return goodFirst();
        };
        auto a = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelA));
        RoleLoopProbeRunReport reportA;
        std::thread threadA([&] { reportA = w.coordinator->run(a); });
        check(gate.waitEntered(), "C14b: setup: the first ticket entered the runner");
        auto b = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelB));
        RoleLoopProbeRunReport reportB;
        std::thread threadB([&] { reportB = w.coordinator->run(b); });
        w.clock->advance(kRoleLoopProbeDeadline + 1ms);   // NOTHING fires the second ticket's timer
        threadB.join();                                   // returns although the runner is still blocked by the first ticket
        check(reportB.status == RunStatus::Completed && reportB.result->outcome == ProbeOutcome::TimedOut && w.state.begins == 1 && w.state.indexOf("B-begin") < 0,
            "C14b: a ticket behind a busy runner is TimedOut at its deadline although its watchdog never fired; the runner was not called");
        check(w.timer(1) && w.timer(1)->armCalls == 1, "C14b: its watchdog was armed (and stayed silent)");
        gate.release();
        threadA.join();
        check(reportA.status == RunStatus::Superseded, "C14b: the first ticket was retired by the second");
    }
    {   // a ticket that waits and is cancelled by the caller's own stop, silent watchdog as well
        World w;
        Latch gate;
        w.state.first = [&](int index, std::stop_token) {
            if (index == 0) {
                gate.markEntered();
                static_cast<void>(gate.waitReleased());
            }
            return goodFirst();
        };
        auto a = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelA));
        RoleLoopProbeRunReport reportA;
        std::thread threadA([&] { reportA = w.coordinator->run(a); });
        check(gate.waitEntered(), "C14c: setup: the first ticket entered the runner");
        std::stop_source external;
        auto b = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelB), external.get_token());
        RoleLoopProbeRunReport reportB;
        std::thread threadB([&] { reportB = w.coordinator->run(b); });
        external.request_stop();
        threadB.join();
        check(reportB.status == RunStatus::Completed && reportB.result->outcome == ProbeOutcome::Cancelled && w.state.begins == 1,
            "C14c: the caller's stop ends a waiting ticket as Cancelled, the runner is not called");
        gate.release();
        threadA.join();
    }
    {   // an interrupted ticket stays registered until it is published: a newer request retires it, its result never reaches the store
        World w;
        auto expired = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelA));
        w.clock->advance(kRoleLoopProbeDeadline + 1ms);
        auto newer = w.coordinator->accept(w.catalog.request(ProbeRole::Planner, w.catalog.modelB));
        const auto reportOld = w.coordinator->run(expired);
        check(reportOld.status == RunStatus::Superseded && !reportOld.result.has_value()
                && w.view(w.catalog.key(ProbeRole::Planner, w.catalog.modelA)).freshness == ProbeFreshness::NotChecked,
            "C14d: an expired ticket that a newer request retired publishes nothing");
        const auto reportNew = w.coordinator->run(newer);
        check(reportNew.status == RunStatus::Completed || reportNew.status == RunStatus::CompletedStale, "C14d: the newer ticket is processed");
    }
    {   // cancel(): a pending ticket, then an executing one
        World w;
        auto a = w.coordinator->accept(w.catalog.request());
        check(w.coordinator->cancel(a) && !w.coordinator->cancel(a), "C15: a pending ticket is cancelled once");
        check(w.view(w.catalog.key()).freshness == ProbeFreshness::NotChecked && w.store.size() == 0, "C15: its state is released");
        const auto report = w.coordinator->run(a);
        check(report.status == RunStatus::Abandoned && w.state.begins == 0, "C15: run() of a cancelled ticket does nothing");

        Latch gate;
        w.state.first = [&](int, std::stop_token) {
            gate.markEntered();
            static_cast<void>(gate.waitReleased());
            return goodFirst();
        };
        auto b = w.coordinator->accept(w.catalog.request());
        RoleLoopProbeRunReport reportB;
        std::thread thread([&] { reportB = w.coordinator->run(b); });
        check(gate.waitEntered(), "C15: setup: the ticket entered the runner");
        check(w.coordinator->cancel(b), "C15: an executing ticket can be cancelled");
        gate.release();
        thread.join();
        check(reportB.status == RunStatus::Abandoned && !reportB.result.has_value() && w.view(w.catalog.key()).freshness == ProbeFreshness::NotChecked,
            "C15: its late result is dropped and nothing is stored");
    }
}

void runnerGateTests()
{
    {   // the runner compares the epochs of the acceptance with its own first reading BEFORE it reads the catalog
        World w;
        const RoleLoopProbeGateSnapshot accepted = takeRoleLoopProbeGates(w.catalog.service, w.catalog.localId);
        std::stop_source none;
        const auto same = w.runner.run(w.catalog.request(), none.get_token(), nullptr, &accepted);
        check(same.verified() && w.state.created == 1, "G1: unchanged epochs -> the run proceeds as usual");
        w.catalog.touchModel();
        const int createdBefore = w.state.created;
        const auto moved = w.runner.run(w.catalog.request(), none.get_token(), nullptr, &accepted);
        check(moved.outcome == ProbeOutcome::ConfigChanged && moved.code == "role_probe.config_changed" && w.state.created == createdBefore && !moved.turns[0].attempted,
            "G1: an edit after the acceptance -> ConfigChanged before anything is read or created");
        const RoleLoopProbeGateSnapshot current = takeRoleLoopProbeGates(w.catalog.service, w.catalog.localId);
        check(w.runner.run(w.catalog.request(), none.get_token(), nullptr, &current).verified(), "G1: with the current epochs it runs again");
    }
    {   // a provider edit and a mutation in progress count as well
        World w;
        const RoleLoopProbeGateSnapshot accepted = takeRoleLoopProbeGates(w.catalog.service, w.catalog.localId);
        std::stop_source none;
        w.catalog.touchProvider();
        check(w.runner.run(w.catalog.request(), none.get_token(), nullptr, &accepted).outcome == ProbeOutcome::ConfigChanged, "G2: a provider edit -> ConfigChanged");
        const RoleLoopProbeGateSnapshot quiet = takeRoleLoopProbeGates(w.catalog.service, w.catalog.localId);
        {
            MutationScope scope(w.catalog.service.modelConfigGate(), w.catalog.localId);
            const auto busy = w.runner.run(w.catalog.request(), none.get_token(), nullptr, &quiet);
            check(busy.outcome == ProbeOutcome::ConfigChanged && w.state.created == 0, "G2: a mutation in progress -> ConfigChanged, nothing created");
        }
    }
    {   // the deadline's own decision still outranks it, and a run without expected epochs behaves as before
        World w;
        const RoleLoopProbeGateSnapshot accepted = takeRoleLoopProbeGates(w.catalog.service, w.catalog.localId);
        w.catalog.touchModel();
        std::stop_source external;
        external.request_stop();
        check(w.runner.run(w.catalog.request(), external.get_token(), nullptr, &accepted).outcome == ProbeOutcome::Cancelled, "G3: a stop outranks the moved epochs");
        std::stop_source none;
        check(w.runner.run(w.catalog.request(), none.get_token()).verified(), "G3: without expected epochs the run is unchanged");
    }
}

void coordinatorExceptionTests()
{
    // The session factory throws AFTER the ticket was accepted and the runner started (step 4, past the interruption check at the start). The end
    // is decided by the deadline layer, exactly as for every other end: report and store must agree.
    {   // the budget ran out while the factory worked, then it threw -> TimedOut
        World w;
        w.factory.beforeCreate = [&] {
            w.clock->advance(kRoleLoopProbeDeadline + 1ms);
            throw std::runtime_error("factory failed");
        };
        auto ticket = w.coordinator->accept(w.catalog.request());
        const auto report = w.coordinator->run(ticket);
        const auto view = w.view(w.catalog.key());
        check(report.status == RunStatus::Completed && report.result.has_value() && report.result->outcome == ProbeOutcome::TimedOut && w.state.begins == 0,
            "X1: a throwing factory after the deadline -> the report says TimedOut");
        check(view.freshness == ProbeFreshness::Fresh && view.result.has_value() && view.result->outcome == ProbeOutcome::TimedOut && !view.verified(),
            "X1: and the store says TimedOut as well");
    }
    {   // the caller's stop came (before the deadline) while the factory worked, then it threw -> Cancelled
        World w;
        std::stop_source external;
        w.factory.beforeCreate = [&] {
            external.request_stop();
            throw std::runtime_error("factory failed");
        };
        auto ticket = w.coordinator->accept(w.catalog.request(), external.get_token());
        const auto report = w.coordinator->run(ticket);
        const auto view = w.view(w.catalog.key());
        check(report.status == RunStatus::Completed && report.result.has_value() && report.result->outcome == ProbeOutcome::Cancelled && w.state.begins == 0,
            "X2: a throwing factory after an early stop -> the report says Cancelled");
        check(view.freshness == ProbeFreshness::Fresh && view.result.has_value() && view.result->outcome == ProbeOutcome::Cancelled && !view.verified(),
            "X2: and the store says Cancelled as well");
    }
    {   // nothing interrupted the ticket -> NotStarted with the exception code
        World w;
        w.factory.beforeCreate = [] { throw std::runtime_error("factory failed"); };
        auto ticket = w.coordinator->accept(w.catalog.request());
        const auto report = w.coordinator->run(ticket);
        const auto view = w.view(w.catalog.key());
        check(report.status == RunStatus::Completed && report.result.has_value() && report.result->outcome == ProbeOutcome::NotStarted
                && report.result->code == "role_probe.runner_exception" && w.state.begins == 0,
            "X3: a throwing factory without an interruption -> NotStarted, role_probe.runner_exception");
        check(view.freshness == ProbeFreshness::Fresh && view.result.has_value() && view.result->outcome == ProbeOutcome::NotStarted
                && view.result->code == "role_probe.runner_exception" && !view.verified(),
            "X3: and the store says the same");
        // the coordinator is still usable afterwards
        w.factory.beforeCreate = nullptr;
        auto next = w.coordinator->accept(w.catalog.request());
        check(w.coordinator->run(next).status == RunStatus::Completed && w.view(w.catalog.key()).verified(), "X3: the next ticket runs normally and verifies");
    }
}

void coordinatorOwnershipTests()
{
    {   // a ticket of another coordinator is not accepted and is not touched
        World w;
        RoleLoopProbeStore otherStore {w.catalog.service};
        RoleLoopProbeCoordinator other {w.catalog.service, w.runner, otherStore};
        auto ticket = w.coordinator->accept(w.catalog.request());
        check(other.run(ticket).status == RunStatus::NotAccepted && !other.cancel(ticket), "O1: another coordinator neither runs nor cancels the ticket");
        check(w.view(w.catalog.key()).freshness == ProbeFreshness::Running && otherStore.size() == 0 && w.state.begins == 0, "O1: nothing was started, no record anywhere else");
        check(w.coordinator->run(ticket).status == RunStatus::Completed && w.view(w.catalog.key()).verified(), "O1: the owner still runs the ticket");
    }
    {   // a ticket of a coordinator that no longer exists
        World w;
        RoleLoopProbeStore deadStore {w.catalog.service};
        auto dead = std::make_unique<RoleLoopProbeCoordinator>(w.catalog.service, w.runner, deadStore);
        auto ticket = dead->accept(w.catalog.request());
        dead.reset();
        check(ticket.valid() && w.coordinator->run(ticket).status == RunStatus::NotAccepted && !w.coordinator->cancel(ticket) && w.state.begins == 0,
            "O2: a ticket of a destroyed coordinator is refused");
        check(deadStore.size() == 0, "O2: and the destroyed coordinator's store was cleaned when it went");
    }
}

void coordinatorLifecycleTests()
{
    {   // the watchdog ends with the TICKET, not with the last copy of its handle
        World w;
        std::vector<RoleLoopProbeTicket> kept;
        for (int i = 0; i < 3; ++i) {
            kept.push_back(w.coordinator->accept(w.catalog.request()));
            static_cast<void>(w.coordinator->run(kept.back()));
            const auto timer = w.timer(static_cast<std::size_t>(i));
            check(timer && timer->armCalls == 1 && timer->disarmCalls == 1, "L1: a finished ticket's watchdog is ended while its handle is still held");
        }
        auto pending = w.coordinator->accept(w.catalog.request());
        auto newest = w.coordinator->accept(w.catalog.request());   // retires `pending`
        check(w.timer(3) && w.timer(3)->disarmCalls == 1, "L1: a retired ticket's watchdog is ended at once, its handle is still held");
        static_cast<void>(w.coordinator->run(newest));
        check(w.timer(4) && w.timer(4)->disarmCalls == 1 && w.timers.size() == 5, "L1: the newest ticket's too, after it finished");
        check(pending.valid() && kept.size() == 3, "L1: the handles are still held");
        bool exactlyOnce = true;
        for (const auto& timer : w.timers) exactlyOnce = exactlyOnce && timer->armCalls == 1 && timer->disarmCalls == 1;
        pending = RoleLoopProbeTicket {};
        newest = RoleLoopProbeTicket {};
        kept.clear();
        for (const auto& timer : w.timers) exactlyOnce = exactlyOnce && timer->disarmCalls == 1;
        check(exactlyOnce, "L1: each watchdog was armed once and ended exactly once, before and after the handles went");
    }
    {   // a dropped ticket that never ran releases its record and its place
        World w;
        {
            auto dropped = w.coordinator->accept(w.catalog.request());
            check(w.view(w.catalog.key()).freshness == ProbeFreshness::Running, "L2: setup: the record is Running");
        }
        check(w.view(w.catalog.key()).freshness == ProbeFreshness::NotChecked && w.store.size() == 0, "L2: the record of a dropped ticket is released");
        check(w.timer(0) && w.timer(0)->disarmCalls == 1, "L2: and its watchdog is ended");
        auto next = w.coordinator->accept(w.catalog.request());
        check(w.coordinator->run(next).status == RunStatus::Completed, "L2: the next ticket runs normally");
    }
    {   // copies share one lease: the ticket is abandoned only when the LAST copy goes
        World w;
        auto ticket = w.coordinator->accept(w.catalog.request());
        auto copy = ticket;
        ticket = RoleLoopProbeTicket {};
        check(w.view(w.catalog.key()).freshness == ProbeFreshness::Running && copy.valid(), "L3: one copy gone, the ticket lives");
        copy = RoleLoopProbeTicket {};
        check(w.view(w.catalog.key()).freshness == ProbeFreshness::NotChecked, "L3: the last copy gone, the ticket is abandoned");
    }
    {   // a finished ticket's copy holds nothing: dropping it changes no record
        World w;
        auto ticket = w.coordinator->accept(w.catalog.request());
        static_cast<void>(w.coordinator->run(ticket));
        auto copy = ticket;
        ticket = RoleLoopProbeTicket {};
        copy = RoleLoopProbeTicket {};
        check(w.view(w.catalog.key()).verified(), "L4: dropping the handles of a finished ticket leaves its record alone");
    }
    {   // the destructor retires what is left and does not wait; surviving handles touch nothing
        World w;
        auto ticket = w.coordinator->accept(w.catalog.request());
        w.coordinator.reset();
        check(w.view(w.catalog.key()).freshness == ProbeFreshness::NotChecked, "L5: the destructor released the pending ticket's state");
        check(ticket.valid() && w.timer(0) && w.timer(0)->disarmCalls == 1, "L5: its watchdog was ended and the handle stays a valid value");
        ticket = RoleLoopProbeTicket {};
        check(w.timer(0)->disarmCalls == 1, "L5: dropping the handle afterwards changes nothing");
    }
}

void coordinatorStressTests()
{
    // Several threads accept and run tickets of two keys with real timers: the runner is never used twice at once, every call ends with a
    // status, and the store ends consistent (at most one record per key, never Running after everyone returned unless it is the newest).
    Catalog catalog;
    FakeState state;
    FakeFactory factory {state};
    RoleLoopProbeRunner runner {catalog.service, factory};
    RoleLoopProbeStore store {catalog.service};
    RoleLoopProbeCoordinator coordinator {catalog.service, runner, store};
    std::atomic<bool> go {false};
    std::atomic<int> completed {0};
    std::atomic<int> dropped {0};
    std::atomic<bool> odd {false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            while (!go) std::this_thread::yield();
            for (int i = 0; i < 15; ++i) {
                auto ticket = coordinator.accept(catalog.request(ProbeRole::Planner, (i + t) % 2 == 0 ? catalog.modelA : catalog.modelB));
                const auto report = coordinator.run(ticket);
                switch (report.status) {
                case RunStatus::Completed:
                case RunStatus::CompletedStale:
                    ++completed;
                    if (!report.result.has_value()) odd = true;
                    break;
                case RunStatus::Superseded:
                    ++dropped;
                    if (report.result.has_value()) odd = true;
                    break;
                default:
                    odd = true;
                    break;
                }
            }
        });
    }
    go = true;
    for (auto& thread : threads) thread.join();
    check(!odd, "C18: every call ended with Completed or Superseded and the result matched the status");
    check(completed + dropped == 60 && completed >= 1, "C18: all 60 tickets are accounted for, at least one completed");
    check(state.maxActive <= 1, "C18: the runner was never used by two tickets at once");
    check(store.size() <= 2, "C18: at most one record per key");
}

} // namespace

int main()
{
    try {
        storeBasicTests();
        storeGenerationTests();
        storeCapacityTests();
        storeListTests();
        storeStressTests();
        coordinatorBasicTests();
        coordinatorSupersedeTests();
        runnerGateTests();
        coordinatorExceptionTests();
        coordinatorOwnershipTests();
        coordinatorLifecycleTests();
        coordinatorStressTests();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    }
    std::cout << "RoleLoopProbeStore_tests: " << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
