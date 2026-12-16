#include "ai/application/providers/LocalRequestLimitService.hpp"

#include <utility>

namespace ai::application {

namespace {

common::Error makeError(const char* code, const char* message)
{
    return common::Error {code, message};
}

} // namespace

LocalRequestLimitService::LocalRequestLimitService(
    ILocalRequestLimitRepository& repository, PublishPolicy publish, InvalidatePolicy invalidate, Clock clock)
    : repository_(repository)
    , publish_(std::move(publish))
    , invalidate_(std::move(invalidate))
    , clock_(std::move(clock))
{
    if (!clock_) clock_ = [] { return std::chrono::system_clock::now(); };
}

common::Result<void> LocalRequestLimitService::failClosedLocked(const char* code, const char* message)
{
    inSync_ = false;
    try {
        if (invalidate_) invalidate_();
    } catch (...) {
        // the live policy is then in an unknown state; the service stays out of sync and refuses further commands, which is the safe side
    }
    lastError_ = makeError(code, message);
    return common::Result<void>::failure(*lastError_);
}

common::Result<void> LocalRequestLimitService::publishLocked(Limits next)
{
    try {
        publish_(next);
    } catch (...) {
        return failClosedLocked(kLocalLimitRuntimeSyncFailedCode,
            "The limits were saved but could not be applied to the running queue; new local requests are held until the limits are reloaded");
    }
    current_ = std::move(next);
    inSync_ = true;
    lastError_.reset();
    return common::Result<void>::ok();
}

common::Result<void> LocalRequestLimitService::reloadLocked()
{
    common::Result<std::vector<LocalRequestLimitRecord>> stored = common::Result<std::vector<LocalRequestLimitRecord>>::failure(
        makeError(kLocalLimitStoreFailedCode, "The limits could not be read"));
    try {
        stored = repository_.listAll();
    } catch (...) {
        return failClosedLocked(kLocalLimitStoreFailedCode, "The stored local request limits could not be read; new local requests are held");
    }
    if (!stored.success()) {
        // the repository tells an INVALID stored row apart from an unreadable store; both are fail-closed, with their own code
        if (stored.error().has_value() && stored.error()->code == kLocalLimitStoredInvalidCode) {
            return failClosedLocked(kLocalLimitStoredInvalidCode,
                "A stored local request limit is not valid; new local requests are held until it is corrected");
        }
        return failClosedLocked(kLocalLimitStoreFailedCode, "The stored local request limits could not be read; new local requests are held");
    }
    try {
        Limits next;
        for (const LocalRequestLimitRecord& record : stored.value()) {
            if (!isValidLocalResourceKey(record.resourceKey) || !isValidLocalRequestLimit(static_cast<std::int64_t>(record.maxConcurrent))
                || next.count(record.resourceKey) != 0) {
                return failClosedLocked(kLocalLimitStoredInvalidCode,
                    "A stored local request limit is not valid; new local requests are held until it is corrected");
            }
            next.emplace(record.resourceKey, record.maxConcurrent);
        }
        return publishLocked(std::move(next));
    } catch (...) {
        return failClosedLocked(kLocalLimitRuntimeSyncFailedCode, "The local request limits could not be applied; new local requests are held");
    }
}

common::Result<void> LocalRequestLimitService::reload()
{
    std::lock_guard lock(mutex_);
    return reloadLocked();
}

common::Result<void> LocalRequestLimitService::setLimit(const std::string& resourceKey, std::int64_t value)
{
    if (!isValidLocalResourceKey(resourceKey)) {
        return common::Result<void>::failure(makeError(kLocalLimitInvalidKeyCode, "The local resource key is not valid"));
    }
    if (!isValidLocalRequestLimit(value)) {
        return common::Result<void>::failure(makeError(kLocalLimitInvalidValueCode, "The limit must be a whole number from 1 to 32"));
    }
    std::lock_guard lock(mutex_);
    if (!inSync_) {
        return common::Result<void>::failure(makeError(kLocalLimitPolicyUnavailableCode, "The local request limits are not loaded; reload them first"));
    }
    LocalRequestLimitRecord record;
    record.resourceKey = resourceKey;
    record.maxConcurrent = static_cast<std::uint32_t>(value);
    record.updatedAt = clock_();
    // a failed or refused write changes nothing: the policy that was published before stays in force
    try {
        const common::Result<void> written = repository_.upsert(record);
        if (!written.success()) {
            return common::Result<void>::failure(makeError(kLocalLimitStoreFailedCode, "The limit could not be saved; nothing was changed"));
        }
    } catch (...) {
        return common::Result<void>::failure(makeError(kLocalLimitStoreFailedCode, "The limit could not be saved; nothing was changed"));
    }
    try {
        Limits next = current_;
        next[resourceKey] = record.maxConcurrent;
        return publishLocked(std::move(next));
    } catch (...) {
        return failClosedLocked(kLocalLimitRuntimeSyncFailedCode,
            "The limit was saved but could not be applied to the running queue; new local requests are held until the limits are reloaded");
    }
}

common::Result<void> LocalRequestLimitService::clearLimit(const std::string& resourceKey)
{
    if (!isValidLocalResourceKey(resourceKey)) {
        return common::Result<void>::failure(makeError(kLocalLimitInvalidKeyCode, "The local resource key is not valid"));
    }
    std::lock_guard lock(mutex_);
    if (!inSync_) {
        return common::Result<void>::failure(makeError(kLocalLimitPolicyUnavailableCode, "The local request limits are not loaded; reload them first"));
    }
    bool existed = false;
    try {
        const common::Result<bool> removed = repository_.remove(resourceKey);
        if (!removed.success()) {
            return common::Result<void>::failure(makeError(kLocalLimitStoreFailedCode, "The limit could not be removed; nothing was changed"));
        }
        existed = removed.value();
    } catch (...) {
        return common::Result<void>::failure(makeError(kLocalLimitStoreFailedCode, "The limit could not be removed; nothing was changed"));
    }
    if (!existed && current_.count(resourceKey) == 0) return common::Result<void>::ok();
    try {
        Limits next = current_;
        next.erase(resourceKey);
        return publishLocked(std::move(next));
    } catch (...) {
        return failClosedLocked(kLocalLimitRuntimeSyncFailedCode,
            "The limit was removed but the running queue could not be updated; new local requests are held until the limits are reloaded");
    }
}

common::Result<std::vector<LocalRequestLimitRecord>> LocalRequestLimitService::list() const
{
    try {
        auto stored = repository_.listAll();
        if (!stored.success()) {
            // read-only: the reason is kept apart (an invalid row is not an unavailable store), with a fixed text and no repository detail
            if (stored.error().has_value() && stored.error()->code == kLocalLimitStoredInvalidCode) {
                return common::Result<std::vector<LocalRequestLimitRecord>>::failure(
                    makeError(kLocalLimitStoredInvalidCode, "A stored local request limit is not valid"));
            }
            return common::Result<std::vector<LocalRequestLimitRecord>>::failure(
                makeError(kLocalLimitStoreFailedCode, "The stored local request limits could not be read"));
        }
        return stored;
    } catch (...) {
        return common::Result<std::vector<LocalRequestLimitRecord>>::failure(
            makeError(kLocalLimitStoreFailedCode, "The stored local request limits could not be read"));
    }
}

bool LocalRequestLimitService::policyInSync() const
{
    std::lock_guard lock(mutex_);
    return inSync_;
}

std::optional<common::Error> LocalRequestLimitService::lastError() const
{
    std::lock_guard lock(mutex_);
    return lastError_;
}

} // namespace ai::application
