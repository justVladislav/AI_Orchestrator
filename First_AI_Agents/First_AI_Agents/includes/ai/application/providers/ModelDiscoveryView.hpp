#pragma once

#include "ai/application/providers/ModelDiscoveryReport.hpp"
#include "ai/common/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ai::application {

/**
 * L1-5b (design section 60.1): the SAFE projection of one model-discovery outcome. Pure data and pure functions: no Qt,
 * no threads, no I/O, no secret.
 *
 * Two classes of text are kept apart on purpose:
 *  - diagnostic / secret text (Error::message of the port, an exception's what(), a response body, a header, a credential
 *    reference, a secret) NEVER appears in a view: errors become a code from a CLOSED set plus a fixed sentence;
 *  - server / address data (model ids, owned_by, the checked URL, a redirect origin) are the point of the report. The exact
 *    id bytes live only in `rawModelIds` (for byte comparison in C++, never for drawing); everything meant to be shown is a
 *    sanitised `*Display` string (see sanitizeForDisplay).
 */

/// What a view says about one provider. Checking/Cancelling/Busy/NotChecked are produced by the coordinator; the projection
/// itself only yields Report or Error.
enum class ConnectionState {
    NotChecked,
    Checking,
    Cancelling,
    Report,
    Error,
    Stale,
    Busy,
    Cancelled,
};

[[nodiscard]] const char* connectionStateToken(ConnectionState state) noexcept;

struct ConnectionRefusalView {
    std::string code;        // from the closed set
    bool retryable = false;  // true when a retry may now succeed (config_busy / config_changed and no mutation is open)
};

struct ModelRowView {
    std::string display;                      // sanitised, <= 128 bytes
    std::optional<std::string> ownedByDisplay; // sanitised, <= 128 bytes
};

struct ConnectionOutcomeView {
    ConnectionState state = ConnectionState::NotChecked;
    std::uint64_t requestId = 0;                 // the accepted request this record belongs to (0: none)
    std::optional<ConnectionRefusalView> refusal; // the last admission refusal of this provider, independent of `state`

    // Error
    std::string errorCode;   // closed set; empty unless state == Error
    std::string errorText;   // fixed sentence for errorCode

    // Report (empty / default in every other state)
    std::string reachability;
    std::string verdict;
    std::optional<std::string> transportCause;
    int httpStatus = 0;
    std::string safeMessage;
    bool listPublished = false;
    std::string completenessKind;
    std::string completenessReason;
    std::size_t modelCount = 0;
    std::vector<ModelRowView> models;
    std::vector<std::string> rawModelIds;   // C++ only: exact bytes, same order as `models`
    std::optional<std::string> checkedUrlDisplay;
    std::optional<std::string> redirectOriginDisplay;
    int requestsSubmitted = 0;
    long long elapsedMs = 0;
};

/// The closed set of error codes a view may carry.
inline constexpr const char* kErrorProviderNotFound = "provider.not_found";
inline constexpr const char* kErrorConfigBusy = "provider.config_busy";
inline constexpr const char* kErrorConfigChanged = "provider.config_changed";
inline constexpr const char* kErrorUnsupportedKind = "provider.unsupported_kind";
inline constexpr const char* kErrorCredentialUnavailable = "credential.unavailable";
inline constexpr const char* kErrorCredentialMissing = "credential.missing";
inline constexpr const char* kErrorCredentialInvalid = "credential.invalid";
inline constexpr const char* kErrorRuntimeUnavailable = "provider_runtime.unavailable";
inline constexpr const char* kErrorStorage = "provider.storage_error";
inline constexpr const char* kErrorThreadStartFailed = "provider.thread_start_failed";
inline constexpr const char* kErrorRequestIdExhausted = "provider.request_id_exhausted";
inline constexpr const char* kErrorUnexpected = "provider.unexpected_failure";

/// Maps ANY code to the closed set: the listed codes pass unchanged; a code starting with "persistence." or "storage."
/// becomes provider.storage_error; everything else (including the empty string) becomes provider.unexpected_failure.
[[nodiscard]] std::string closedErrorCode(std::string_view code);

/// The fixed sentence for a code of the closed set (any other input gets the sentence of provider.unexpected_failure).
[[nodiscard]] const char* closedErrorText(std::string_view closedCode) noexcept;

/// Display form of untrusted text (section 60.1). Input: UTF-8 bytes. Every byte that does not start a well-formed
/// sequence yields ONE U+FFFD (EF BF BD) and decoding resumes at the next byte. Code points U+0000-U+001F, U+007F,
/// U+0080-U+009F, U+061C, U+200E, U+200F, U+2028, U+2029, U+202A-U+202E, U+2066-U+2069 and U+FEFF are replaced by U+FFFD.
/// The result is at most 128 bytes INCLUDING a truncation marker: a longer text keeps the longest prefix of whole code
/// points of at most 125 bytes followed by the three ASCII bytes "...". Empty stays empty.
[[nodiscard]] std::string sanitizeForDisplay(std::string_view utf8);

/// A Report or Error view of one port result. Never copies Error::message or any other free text of a failure.
[[nodiscard]] ConnectionOutcomeView projectDiscoveryResult(const common::Result<ModelDiscoveryReport>& result);

/// An Error view for a code (mapped through closedErrorCode) with its fixed sentence.
[[nodiscard]] ConnectionOutcomeView makeErrorView(std::string_view code);

} // namespace ai::application
