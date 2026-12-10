#include "ai/application/providers/LocalRequestLimit.hpp"

#include <string>
#include <utility>

namespace ai::application {

bool isValidLocalResourceKey(std::string_view key) noexcept
{
    constexpr std::string_view prefix = "loopback:";
    if (key.size() <= prefix.size() || key.size() > prefix.size() + 5) return false;
    if (key.substr(0, prefix.size()) != prefix) return false;
    const std::string_view digits = key.substr(prefix.size());
    if (digits.front() == '0') return false;   // no leading zero (also rejects port 0)
    unsigned long port = 0;
    for (const char ch : digits) {
        if (ch < '0' || ch > '9') return false;   // also NUL, a sign, whitespace and any trailing junk
        port = port * 10 + static_cast<unsigned long>(ch - '0');
    }
    return port >= 1 && port <= 65535;
}

common::Result<std::string> localResourceKeyFor(const ProviderEndpoint& endpoint)
{
    if (endpoint.addressClass != AddressClass::Loopback || endpoint.port == 0) {
        return common::Result<std::string>::failure(
            common::Error {kLocalLimitInvalidKeyCode, "Only a loopback address has a local request resource"});
    }
    std::string key = "loopback:" + std::to_string(static_cast<unsigned>(endpoint.port));
    if (!isValidLocalResourceKey(key)) {
        return common::Result<std::string>::failure(common::Error {kLocalLimitInvalidKeyCode, "The resource key is not valid"});
    }
    return common::Result<std::string>::ok(std::move(key));
}

bool isValidLocalRequestLimit(std::int64_t value) noexcept
{
    return value >= static_cast<std::int64_t>(kLocalRequestLimitMin) && value <= static_cast<std::int64_t>(kLocalRequestLimitMax);
}

} // namespace ai::application
