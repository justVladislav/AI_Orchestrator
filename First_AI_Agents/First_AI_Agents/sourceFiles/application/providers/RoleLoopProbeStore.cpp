#include "ai/application/providers/RoleLoopProbeStore.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace ai::application {

namespace {

// A Stale view never reports Verified: the stored outcome Verified is shown as ConfigChanged and the replaced Verified stays visible. Every
// other stored outcome is shown unchanged, for diagnosis.
void demoteForStaleView(RoleLoopProbeResult& result)
{
    if (result.outcome != RoleLoopProbeOutcome::Verified) return;
    if (!result.overriddenOutcome.has_value()) {
        result.overriddenOutcome = RoleLoopProbeOutcome::Verified;
        result.overriddenCode.clear();
    }
    result.outcome = RoleLoopProbeOutcome::ConfigChanged;
    result.code = "role_probe.stale";
}

} // namespace

RoleLoopProbeStore::RoleLoopProbeStore(const ProviderCatalogService& catalog, std::size_t capacity)
    : catalog_(catalog)
    , capacity_(std::max<std::size_t>(capacity, 1))
{
}

RoleLoopProbeBeginStatus RoleLoopProbeStore::begin(
    const RoleLoopProbeKey& key, std::uint64_t generation, const RoleLoopProbeSettings& settings, const RoleLoopProbeGateSnapshot& gates)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    auto found = records_.find(key);
    if (found == records_.end() && records_.size() >= capacity_) {
        // The oldest FINISHED record (Fresh or Stale) goes first; a Running one never does.
        auto victim = records_.end();
        for (auto it = records_.begin(); it != records_.end(); ++it) {
            if (it->second.running) continue;
            if (victim == records_.end() || it->second.order < victim->second.order) victim = it;
        }
        if (victim == records_.end()) return RoleLoopProbeBeginStatus::Full;
        records_.erase(victim);
    }
    Record record;
    record.generation = generation;
    record.running = true;
    record.order = nextOrder_++;
    record.settings = settings;
    record.gates = gates;
    if (found == records_.end()) records_.emplace(key, std::move(record));
    else found->second = std::move(record);
    return RoleLoopProbeBeginStatus::Started;
}

void RoleLoopProbeStore::release(const RoleLoopProbeKey& key, std::uint64_t generation)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto found = records_.find(key);
    if (found != records_.end() && found->second.running && found->second.generation == generation) records_.erase(found);
}

RoleLoopProbePublishStatus RoleLoopProbeStore::publish(const RoleLoopProbeKey& key, std::uint64_t generation, RoleLoopProbeResult result)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto found = records_.find(key);
    if (found == records_.end() || !found->second.running || found->second.generation != generation) {
        return RoleLoopProbePublishStatus::Dropped;
    }
    Record& record = found->second;
    // The gates are compared in the same step that stores the result: a change between the runner's return and here makes the record Stale.
    const bool unchanged = roleLoopProbeGatesUnchanged(record.gates, takeRoleLoopProbeGates(catalog_, key.providerId));
    record.running = false;
    record.order = nextOrder_++;
    record.result = std::move(result);
    if (!unchanged) {
        record.stale = true;
        record.staleReason = RoleLoopProbeStaleReason::ConfigChanged;
        return RoleLoopProbePublishStatus::PublishedStale;
    }
    return RoleLoopProbePublishStatus::PublishedFresh;
}

RoleLoopProbeView RoleLoopProbeStore::judge(
    const RoleLoopProbeKey& key, Record record, const std::optional<RoleLoopProbeSettings>& current) const
{
    RoleLoopProbeView view;
    view.key = key;
    view.generation = record.generation;
    view.settings = record.settings;
    if (record.running) {
        view.freshness = RoleLoopProbeFreshness::Running;
        return view;
    }

    bool latch = false;
    if (!record.stale) {
        // Outside the lock: the gates are atomics, and nothing here waits for a check.
        if (!roleLoopProbeGatesUnchanged(record.gates, takeRoleLoopProbeGates(catalog_, key.providerId))) {
            record.stale = true;
            record.staleReason = RoleLoopProbeStaleReason::ConfigChanged;
            latch = true;
        } else if (!current.has_value() || !(record.settings == *current)) {
            // Unknown settings are not trusted: the record is shown Stale, but only a KNOWN difference is latched (a caller that forgot to say what
            // its settings are must not be able to invalidate a record for everybody).
            record.stale = true;
            record.staleReason = RoleLoopProbeStaleReason::SettingsChanged;
            latch = current.has_value();
        }
    }
    if (latch) {
        // Latch it, unless the record was replaced meanwhile: a later record must not inherit the verdict of an older one.
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = records_.find(key);
        if (found != records_.end() && !found->second.running && found->second.generation == record.generation && !found->second.stale) {
            found->second.stale = true;
            found->second.staleReason = record.staleReason;
        }
    }

    view.result = std::move(record.result);
    if (record.stale) {
        view.freshness = RoleLoopProbeFreshness::Stale;
        view.staleReason = record.staleReason;
        if (view.result.has_value()) demoteForStaleView(*view.result);
    } else {
        view.freshness = RoleLoopProbeFreshness::Fresh;
    }
    return view;
}

RoleLoopProbeView RoleLoopProbeStore::snapshot(const RoleLoopProbeKey& key, const RoleLoopProbeSettings& current) const
{
    Record copy;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = records_.find(key);
        if (found == records_.end()) {
            RoleLoopProbeView none;
            none.key = key;
            return none;
        }
        copy = found->second;
    }
    return judge(key, std::move(copy), current);
}

std::vector<RoleLoopProbeView> RoleLoopProbeStore::list(const SettingsResolver& resolve) const
{
    std::vector<RoleLoopProbeKey> keys;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        keys.reserve(records_.size());
        for (const auto& entry : records_) keys.push_back(entry.first);
    }
    std::vector<RoleLoopProbeView> views;
    views.reserve(keys.size());
    for (const RoleLoopProbeKey& key : keys) {
        // The resolver runs outside the lock and may re-enter the store (even latch this very record). So the record is read AGAIN after it
        // returned - generation, Running flag and stale flag included - and the view is judged from that fresh copy. A record that vanished
        // meanwhile (evicted, released) is not listed.
        std::optional<RoleLoopProbeSettings> current;
        if (resolve) current = resolve(key);
        Record copy;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            const auto found = records_.find(key);
            if (found == records_.end()) continue;
            copy = found->second;
        }
        views.push_back(judge(key, std::move(copy), current));
    }
    return views;
}

std::size_t RoleLoopProbeStore::size() const
{
    const std::lock_guard<std::mutex> lock(mutex_);
    return records_.size();
}

} // namespace ai::application
