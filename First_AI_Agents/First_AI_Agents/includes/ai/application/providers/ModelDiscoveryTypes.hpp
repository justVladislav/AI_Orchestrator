#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ai::application {

/**
 * Result types of the pure model-list parser (L1-4a, design section 3.4, levels 1-3).
 *
 * Only what a response BODY can decide lives here. Reachability, HTTP status classes, request counters, elapsed time,
 * the server version and the full discovery report belong to the later transport sub-stage (L1-4b); nothing in this
 * header says anything about the network. Every type owns its strings.
 */

// Hard limits of the first version. Protective parameters, not measured server limits.
inline constexpr std::size_t kModelListMaxBodyBytes = 1024 * 1024;  // input bytes accepted by the parser
inline constexpr std::size_t kModelListMaxNesting = 64;             // object/array containers, the root counts as 1
inline constexpr std::size_t kModelListMaxModels = 500;             // accepted UNIQUE models
inline constexpr std::size_t kModelListMaxIdBytes = 256;            // after JSON unescaping
inline constexpr std::size_t kModelListMaxOwnedByBytes = 128;       // after JSON unescaping

// What the parser made of one complete body. These are parser outcomes, deliberately not the future ProtocolVerdict:
// the parser cannot know about HTTP status, truncated transfers or reachability.
enum class ModelListParseStatus {
    NotParsed,           // default state of a result: nothing was parsed
    ModelListOk,         // the envelope is correct; the (possibly empty) valid subset is published
    NotJson,             // an input this profile does not accept as one JSON text: syntax error, trailing content, raw NUL,
                         // leading BOM (strict policy, RFC 8259 would allow ignoring it), invalid UTF-8 ...
    UnexpectedShape,     // JSON, but not a usable envelope, or an ambiguous object (duplicate key)
    BodyTooLarge,        // more than kModelListMaxBodyBytes input bytes; never parsed
    ParseLimitReached    // a LOCAL limit of this parser stopped the parse: nesting deeper than kModelListMaxNesting, or a number
                         // the library cannot hold as a finite double (1e999). It says nothing about the rest of the text,
                         // valid or invalid.
};

// A fixed spelling that is safe for logs and messages. Never contains body content.
[[nodiscard]] const char* modelListParseStatusToken(ModelListParseStatus status) noexcept;

enum class CompletenessKind { Complete, Incomplete, Unknown };

enum class CompletenessReason {
    None,                   // only with Complete
    EntryCap,               // Incomplete: 500 accepted models and an unexamined tail
    ServerSignalsMore,      // Incomplete: has_more true or a non-empty next* marker
    MalformedElements,      // Incomplete: at least one examined element was skipped
    AmbiguousPagination,    // Unknown
    ConflictingPagination,  // Unknown: a next* marker contradicts an explicit has_more=false
    ProfileUnrecognized,    // Unknown: no "object" field
    NoList                  // Unknown: nothing was published
};

// "Complete" means complete by the rules of THIS response only, never a statement about the server's inventory.
struct ListCompleteness {
    CompletenessKind kind = CompletenessKind::Unknown;
    CompletenessReason reason = CompletenessReason::NoList;

    friend bool operator==(const ListCompleteness&, const ListCompleteness&) = default;
};

[[nodiscard]] const char* completenessKindToken(CompletenessKind kind) noexcept;
[[nodiscard]] const char* completenessReasonToken(CompletenessReason reason) noexcept;

// One model the response listed. The id proves nothing about chat, tools or Manifest support.
struct DiscoveredModel {
    std::string apiModelId;
    std::optional<std::string> ownedBy;
};

// entries = size of the data array; examined = elements semantically looked at; accepted = models.size().
// accepted + duplicates + malformed == examined and examined <= entries; the tail past the entry cap is not counted.
struct ModelListCounts {
    std::size_t entries = 0;
    std::size_t examined = 0;
    std::size_t accepted = 0;
    std::size_t duplicates = 0;
    std::size_t malformed = 0;
};

struct ParsedModelList {
    ModelListParseStatus status = ModelListParseStatus::NotParsed;
    bool listPublished = false;
    std::vector<DiscoveredModel> models;
    ListCompleteness completeness;  // Unknown(no-list) until a list is published
    ModelListCounts counts;
    bool entryCapReached = false;
};

enum class ModelPresence { Listed, NotListed, Unknown };

[[nodiscard]] const char* modelPresenceToken(ModelPresence presence) noexcept;

}  // namespace ai::application
