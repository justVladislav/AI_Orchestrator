#pragma once

#include "ai/application/catalog/ProviderCatalogService.hpp"
#include "ai/application/providers/ProviderConfigGate.hpp"
#include "ai/application/providers/RoleLoopProbeRunner.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace ai::application {

/**
 * R1-B/C 3d.2: the IN-MEMORY store of role-loop check results. It remembers what the last accepted check of (provider, model, role) found and
 * answers one question for a reader: is that answer still about the configuration that exists NOW? It writes nothing anywhere else (no database,
 * no Run, no budget, no usage), starts no thread and never waits for a network call: every operation takes one short lock and returns copies.
 *
 * ---- the key, and what a record is about ------------------------------------------------------------------------------------------------
 * The key is (providerId, modelId, role): Planner and Worker are stored separately. A record is about the configuration at ACCEPTANCE of the
 * request: the two gate words of the provider (the provider record and the model records, see ProviderCatalogService::configGate() and
 * modelConfigGate()) taken BEFORE the runner read the catalog, plus the settings the gates do not cover (RoleLoopProbeSettings: the role's
 * per-turn timeout and the scenario version). The output limit the first request really asked for is part of the stored result
 * (RoleLoopProbeResult::requestedOutputTokens). No server or model version is known: a record is about the settings and the time of the
 * check, never a proof that the server kept the same weights or template under the same tag.
 *
 * ---- freshness (never stored as "good", always judged now) --------------------------------------------------------------------------------
 *   NotChecked  no record: never checked, or evicted by the capacity limit.
 *   Running     a ticket of this key was accepted and has not published yet; no result is shown for it.
 *   Fresh       a finished record whose gates are unchanged and not busy and whose settings equal the ones the reader passes now.
 *   Stale       the record exists but no longer describes the present: a gate moved or is being mutated (also: the model or the provider was
 *               edited or deleted through the service), or the reader's settings differ, or the gate moved before publication.
 * Stale is LATCHED the first time it is seen (at publication or at any read) and is kept until the record is replaced or evicted, so a setting
 * that returns to its old value, or a gate that is quiet again, never brings a record back to life (the gate epochs never repeat anyway; the
 * latch covers the settings). A Stale view never reports Verified: an outcome Verified is shown as ConfigChanged with overriddenOutcome =
 * Verified and the code role_probe.stale; every other stored outcome (a refusal, a failed turn, TimedOut, Cancelled ...) is shown as it is, for
 * diagnosis. TimedOut and Cancelled are kept like any other finished outcome.
 *
 * ---- generation ---------------------------------------------------------------------------------------------------------------------
 * Every record carries the generation of the ticket that wrote it (RoleLoopProbeCoordinator hands them out, never reused). begin() replaces the
 * record of the key and makes its generation the only one allowed to publish for it; publish() and release() of any other generation change
 * nothing. So the late result of a superseded ticket is dropped whole.
 *
 * ---- capacity -------------------------------------------------------------------------------------------------------------------------
 * At most `capacity` (default 64) records. A new key evicts the OLDEST FINISHED record (Fresh or Stale alike, by publication order); a Running
 * record is never evicted. If nothing can be evicted begin() answers Full and stores nothing.
 *
 * Thread safety: one mutex around plain data; gate words are read through the gates' own atomics. The caller-supplied settings resolver of
 * list() is called OUTSIDE the lock. A reader may latch Stale, so snapshot() and list() are logically const only.
 */

// Part of every freshness verdict that the gates do not cover. Bump when the synthetic scenario changes in a way that makes an old verdict
// meaningless.
inline constexpr std::uint32_t kRoleLoopProbeScenarioVersion = 1;

// The default capacity of the store.
inline constexpr std::size_t kRoleLoopProbeStoreCapacity = 64;

struct RoleLoopProbeKey {
    ProviderId providerId;
    ModelId modelId;
    RoleLoopProbeRole role {RoleLoopProbeRole::Planner};

    [[nodiscard]] bool operator==(const RoleLoopProbeKey&) const noexcept = default;
    [[nodiscard]] bool operator<(const RoleLoopProbeKey& other) const noexcept
    {
        if (providerId != other.providerId) return providerId < other.providerId;
        if (modelId != other.modelId) return modelId < other.modelId;
        return role < other.role;
    }
};

struct RoleLoopProbeSettings {
    std::chrono::milliseconds roleTurnTimeout {0};
    std::uint32_t scenarioVersion {kRoleLoopProbeScenarioVersion};

    [[nodiscard]] bool operator==(const RoleLoopProbeSettings&) const noexcept = default;
};

enum class RoleLoopProbeFreshness : std::uint8_t { NotChecked, Running, Fresh, Stale };
enum class RoleLoopProbeStaleReason : std::uint8_t { None, ConfigChanged, SettingsChanged };

struct RoleLoopProbeView {
    RoleLoopProbeKey key;
    RoleLoopProbeFreshness freshness {RoleLoopProbeFreshness::NotChecked};
    RoleLoopProbeStaleReason staleReason {RoleLoopProbeStaleReason::None};
    std::uint64_t generation {0};
    RoleLoopProbeSettings settings;           // the settings the record was made for
    std::optional<RoleLoopProbeResult> result; // absent for NotChecked and Running; for Stale already demoted (see the class comment)

    // True only for a Fresh record whose outcome is Verified. Never true for Stale, Running or NotChecked.
    [[nodiscard]] bool verified() const noexcept
    {
        return freshness == RoleLoopProbeFreshness::Fresh && result.has_value() && result->verified();
    }
};

enum class RoleLoopProbeBeginStatus : std::uint8_t { Started, Full };

enum class RoleLoopProbePublishStatus : std::uint8_t {
    Dropped,        // no Running record of that key and generation: superseded, released, or evicted. Nothing changed.
    PublishedFresh, // stored; the gates were unchanged at publication
    PublishedStale  // stored for diagnosis, already Stale (a gate moved or is busy)
};

class RoleLoopProbeStore {
public:
    // `catalog` must outlive the store (its gates are read). `capacity` is clamped to at least 1.
    explicit RoleLoopProbeStore(const ProviderCatalogService& catalog, std::size_t capacity = kRoleLoopProbeStoreCapacity);

    RoleLoopProbeStore(const RoleLoopProbeStore&) = delete;
    RoleLoopProbeStore& operator=(const RoleLoopProbeStore&) = delete;

    // ---- the ticket side (RoleLoopProbeCoordinator) -----------------------------------------------------------------------------------
    // Replaces the record of `key` by a Running one of `generation`, remembering `gates` (taken at acceptance, before any catalog read) and the
    // settings. May evict the oldest finished record of ANOTHER key. Full when nothing can be evicted (the old record stays).
    [[nodiscard]] RoleLoopProbeBeginStatus begin(
        const RoleLoopProbeKey& key, std::uint64_t generation, const RoleLoopProbeSettings& settings, const RoleLoopProbeGateSnapshot& gates);

    // Erases the record only when it is the Running one of exactly this generation (a ticket that gives up before it published).
    void release(const RoleLoopProbeKey& key, std::uint64_t generation);

    // Stores `result` when the record is the Running one of exactly this generation, comparing the gates NOW with the ones remembered at
    // acceptance in the same step (Stale if they differ or are busy). Anything else is dropped whole.
    [[nodiscard]] RoleLoopProbePublishStatus publish(const RoleLoopProbeKey& key, std::uint64_t generation, RoleLoopProbeResult result);

    // ---- the reader side ----------------------------------------------------------------------------------------------------------------
    // The view of `key` as it is now, judged against `current` (the settings the caller would use for a new check). Never waits for a check.
    [[nodiscard]] RoleLoopProbeView snapshot(const RoleLoopProbeKey& key, const RoleLoopProbeSettings& current) const;

    using SettingsResolver = std::function<RoleLoopProbeSettings(const RoleLoopProbeKey&)>;
    // Every record, in key order. `resolve` gives the current settings of each key; it is called outside the lock, and the record is read again
    // after it returned (the resolver may re-enter the store). Without a resolver the settings are UNKNOWN: finished records are listed Stale
    // (SettingsChanged) and never Verified, and nothing is latched.
    [[nodiscard]] std::vector<RoleLoopProbeView> list(const SettingsResolver& resolve) const;

    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    struct Record {
        std::uint64_t generation {0};
        bool running {true};
        bool stale {false};
        RoleLoopProbeStaleReason staleReason {RoleLoopProbeStaleReason::None};
        std::uint64_t order {0};   // publication order of a finished record (the eviction key); begin order while Running
        RoleLoopProbeSettings settings;
        RoleLoopProbeGateSnapshot gates;
        std::optional<RoleLoopProbeResult> result;
    };

    [[nodiscard]] RoleLoopProbeView judge(
        const RoleLoopProbeKey& key, Record record, const std::optional<RoleLoopProbeSettings>& current) const;

    const ProviderCatalogService& catalog_;
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    mutable std::map<RoleLoopProbeKey, Record> records_;
    std::uint64_t nextOrder_ {1};
};

} // namespace ai::application
