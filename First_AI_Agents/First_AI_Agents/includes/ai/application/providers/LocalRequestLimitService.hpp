#pragma once

#include "ai/application/providers/ILocalRequestLimitRepository.hpp"
#include "ai/application/providers/LocalRequestLimit.hpp"
#include "ai/common/Result.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ai::application {

/**
 * P2-1: the ONLY writer of the owner's local request limits, and the one place that keeps the durable store and the live request queue
 * in step. It is application-neutral: the live side is reached through two callbacks given at construction (the composition root binds
 * them to the request registry), so no transport type appears here.
 *
 *  - Every mutation (setLimit, clearLimit, reload) is serialized from the repository write to the publication: two concurrent commands
 *    can never publish in the opposite order of their writes, and a successful answer means the durable store and the live policy hold the
 *    SAME map.
 *  - A refused or failed STORE write changes nothing: the previously published policy stays effective ("local_limit.store_failed").
 *  - A durable write that succeeded but could not be published (the publish callback threw, or the map could not be prepared) answers
 *    "local_limit.runtime_sync_failed", invalidates the live policy (fail-closed: no new local request starts) and refuses further
 *    set/clear ("local_limit.policy_unavailable") until a reload() succeeds. It is never an unrestricted queue and never a silent success.
 *  - reload() reads and validates every stored row and publishes the whole map; a read or validation error invalidates the live policy
 *    ("local_limit.store_failed" / "local_limit.stored_invalid"). At startup nothing is published until the first successful reload().
 *  - A limit is 1..32, a key is a canonical "loopback:<port>"; anything else is refused before the store is touched. Removing a limit is
 *    clearLimit(); 0 is not "remove".
 */
class LocalRequestLimitService final {
public:
    using Limits = std::unordered_map<std::string, std::uint32_t>;
    // Publishes a COMPLETE policy. May throw (nothing was published then). Called under the service's mutex.
    using PublishPolicy = std::function<void(const Limits&)>;
    // Makes the live policy unavailable (fail-closed). Called under the service's mutex; an exception from it is swallowed.
    using InvalidatePolicy = std::function<void()>;
    using Clock = std::function<std::chrono::system_clock::time_point()>;

    LocalRequestLimitService(
        ILocalRequestLimitRepository& repository, PublishPolicy publish, InvalidatePolicy invalidate, Clock clock = {});
    LocalRequestLimitService(const LocalRequestLimitService&) = delete;
    LocalRequestLimitService& operator=(const LocalRequestLimitService&) = delete;

    common::Result<void> reload();
    common::Result<void> setLimit(const std::string& resourceKey, std::int64_t value);
    common::Result<void> clearLimit(const std::string& resourceKey);

    // The durable records (a fresh read; an error is not an empty list).
    [[nodiscard]] common::Result<std::vector<LocalRequestLimitRecord>> list() const;
    // true when the live policy is known to equal the durable store (the last reload/set/clear fully succeeded)
    [[nodiscard]] bool policyInSync() const;
    // the error of the last failed step, cleared by the next success
    [[nodiscard]] std::optional<common::Error> lastError() const;

private:
    common::Result<void> reloadLocked();
    common::Result<void> failClosedLocked(const char* code, const char* message);
    common::Result<void> publishLocked(Limits next);

    ILocalRequestLimitRepository& repository_;
    PublishPolicy publish_;
    InvalidatePolicy invalidate_;
    Clock clock_;

    mutable std::mutex mutex_;
    Limits current_;
    bool inSync_ {false};
    std::optional<common::Error> lastError_;
};

} // namespace ai::application
