#pragma once

#include "ai/application/providers/ModelDiscoveryTypes.hpp"

#include <string_view>

namespace ai::application {

/**
 * Pure parser of an OpenAI-style "GET /v1/models" response body (design section 3.4, levels 1-3, rules P1-P7).
 *
 * No network, no Qt, no JSON type in this header, no HTTP status: the caller must hand over the COMPLETE body of a
 * transfer that finished with HTTP 200. Whether the transfer was complete cannot be seen from the text; that stays with
 * the transport layer. The parser never sets reachability, request counters or a server version and never claims that the
 * server's inventory is complete.
 */
class OpenAiModelListParser {
public:
    // Whole-body parse. Bad server content is a result (status), never an exception; only an allocation failure
    // propagates as std::bad_alloc. The result owns all its strings.
    [[nodiscard]] static ParsedModelList parse(std::string_view completeBody);

    // Exact byte comparison. Listed: the id is in a published list, any completeness. NotListed: only a published
    // Complete list without the id. Unknown otherwise (including an inconsistent result with listPublished=false).
    [[nodiscard]] static ModelPresence modelPresence(const ParsedModelList& list, std::string_view apiModelId);
};

}  // namespace ai::application
