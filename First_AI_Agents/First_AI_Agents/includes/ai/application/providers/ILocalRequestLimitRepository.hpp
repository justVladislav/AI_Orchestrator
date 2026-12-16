#pragma once

#include "ai/common/Result.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace ai::application {

/** One stored limit of one local resource (see LocalRequestLimit.hpp). */
struct LocalRequestLimitRecord {
    std::string resourceKey;
    std::uint32_t maxConcurrent {0};
    std::chrono::system_clock::time_point updatedAt;
};

/**
 * P2-1: the persistence port of the owner's per-resource limits. One authoritative record per resource key. A repository validates what
 * it writes AND what it reads: a stored row that is not a canonical key with a limit 1..32 is an error of the read, never "no limit" and
 * never repaired.
 */
class ILocalRequestLimitRepository {
public:
    virtual ~ILocalRequestLimitRepository() = default;

    [[nodiscard]] virtual common::Result<std::vector<LocalRequestLimitRecord>> listAll() const = 0;
    // insert or replace the record of record.resourceKey
    virtual common::Result<void> upsert(const LocalRequestLimitRecord& record) = 0;
    // true when a record existed and was removed, false when there was none
    virtual common::Result<bool> remove(const std::string& resourceKey) = 0;
};

} // namespace ai::application
