#include "ai/application/providers/OpenAiModelListParser.hpp"

#include <nlohmann/json.hpp>

#include <cstring>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ai::application {

const char* modelListParseStatusToken(ModelListParseStatus status) noexcept
{
    switch (status) {
    case ModelListParseStatus::NotParsed: return "not-parsed";
    case ModelListParseStatus::ModelListOk: return "model-list-ok";
    case ModelListParseStatus::NotJson: return "not-json";
    case ModelListParseStatus::UnexpectedShape: return "unexpected-shape";
    case ModelListParseStatus::BodyTooLarge: return "body-too-large";
    case ModelListParseStatus::ParseLimitReached: return "parse-limit-reached";
    }
    return "unknown";
}

const char* completenessKindToken(CompletenessKind kind) noexcept
{
    switch (kind) {
    case CompletenessKind::Complete: return "complete";
    case CompletenessKind::Incomplete: return "incomplete";
    case CompletenessKind::Unknown: return "unknown";
    }
    return "unknown";
}

const char* completenessReasonToken(CompletenessReason reason) noexcept
{
    switch (reason) {
    case CompletenessReason::None: return "none";
    case CompletenessReason::EntryCap: return "entry-cap";
    case CompletenessReason::ServerSignalsMore: return "server-signals-more";
    case CompletenessReason::MalformedElements: return "malformed-elements";
    case CompletenessReason::AmbiguousPagination: return "ambiguous-pagination";
    case CompletenessReason::ConflictingPagination: return "conflicting-pagination";
    case CompletenessReason::ProfileUnrecognized: return "profile-unrecognized";
    case CompletenessReason::NoList: return "no-list";
    }
    return "unknown";
}

const char* modelPresenceToken(ModelPresence presence) noexcept
{
    switch (presence) {
    case ModelPresence::Listed: return "listed";
    case ModelPresence::NotListed: return "not-listed";
    case ModelPresence::Unknown: return "unknown";
    }
    return "unknown";
}

namespace {

using Json = nlohmann::json;

// Pass 1: a validating SAX handler. It never builds a document, so a hostile nesting depth cannot overflow the native
// stack (the SAX parser keeps its own state vector and this handler stops it at the depth limit), and it sees every key of
// every object, which the DOM would silently collapse (last key wins). It validates the WHOLE body, also the part of the
// data array that the semantic pass never looks at.
//
// Outcomes. Two LOCAL limits stop the parse at once and say nothing about the rest of the text, valid or not: the nesting
// depth, and a number the library cannot hold as a finite double (its out_of_range error 406, e.g. 1e999: the grammar of
// such a number is fine, only this implementation cannot represent it). A duplicate key does NOT stop the parse: the rest
// of the text is still validated, so an ambiguous object that is also syntactically broken is NotJson, not
// UnexpectedShape. Every other library parse error is a syntax error.
class EnvelopeValidator final : public nlohmann::json_sax<Json> {
public:
    // The library's id of the "number overflow" error (out_of_range); the parse errors it reports as syntax errors have
    // other ids (101..115).
    static constexpr int kNumberOverflowErrorId = 406;

    bool nestingLimitReached = false;
    bool numberLimitReached = false;
    bool syntaxError = false;
    bool duplicateKey = false;

    bool null() override { return true; }
    bool boolean(bool) override { return true; }
    bool number_integer(Json::number_integer_t) override { return true; }
    bool number_unsigned(Json::number_unsigned_t) override { return true; }
    bool number_float(Json::number_float_t, const std::string&) override { return true; }
    bool string(std::string&) override { return true; }
    bool binary(Json::binary_t&) override { return true; }

    bool start_object(std::size_t) override
    {
        if (!enter()) {
            return false;
        }
        keys_.emplace_back();
        return true;
    }

    bool key(std::string& name) override
    {
        // The library hands over the DECODED key. A key spelled on the wire with a JSON escape (a backslash, the letter u
        // and four hex digits, for instance the letter i written as an escape, followed by a plain d) is therefore the
        // same key as the plain spelling id, and the second of the two is a duplicate.
        if (!duplicateKey && !keys_.back().insert(name).second) {
            duplicateKey = true;
            keys_.back().clear();  // nothing more to learn; keep the memory small
        }
        return true;
    }

    bool end_object() override
    {
        keys_.pop_back();
        --depth_;
        return true;
    }

    bool start_array(std::size_t) override { return enter(); }

    bool end_array() override
    {
        --depth_;
        return true;
    }

    bool parse_error(std::size_t, const std::string&, const Json::exception& error) override
    {
        // Only the id is read; neither the message nor the token text of the input is kept.
        if (error.id == kNumberOverflowErrorId) {
            numberLimitReached = true;
        } else {
            syntaxError = true;
        }
        return false;
    }

private:
    bool enter()
    {
        if (++depth_ > kModelListMaxNesting) {
            nestingLimitReached = true;
            return false;
        }
        return true;
    }

    std::size_t depth_ = 0;
    std::vector<std::unordered_set<std::string>> keys_;  // one set per OPEN object, innermost last
};

constexpr unsigned char kDelete = 0x7F;

bool hasControlByte(const std::string& text) noexcept
{
    for (const unsigned char byte : text) {
        if (byte < 0x20 || byte == kDelete) {
            return true;
        }
    }
    return false;
}

// A valid id: a non-empty string, at most 256 bytes after unescaping, no ASCII C0 control byte and no DEL.
const std::string* validId(const Json& element) noexcept
{
    if (!element.is_object()) {
        return nullptr;
    }
    const auto found = element.find("id");
    if (found == element.end() || !found->is_string()) {
        return nullptr;
    }
    const std::string& id = found->get_ref<const std::string&>();
    if (id.empty() || id.size() > kModelListMaxIdBytes || hasControlByte(id)) {
        return nullptr;
    }
    return &id;
}

enum class HasMore { Absent, True, False, Ambiguous };

HasMore hasMoreSignal(const Json& root) noexcept
{
    const auto found = root.find("has_more");
    if (found == root.end()) {
        return HasMore::Absent;
    }
    if (!found->is_boolean()) {
        return HasMore::Ambiguous;  // present and not a boolean, null included
    }
    return found->get<bool>() ? HasMore::True : HasMore::False;
}

struct MarkerSignals {
    bool nonEmpty = false;   // some recognised top-level marker is a non-empty string
    bool ambiguous = false;  // some recognised marker has any other non-null, non-string type
};

MarkerSignals continuationMarkers(const Json& root) noexcept
{
    static constexpr const char* kKeys[] = {"next", "next_page", "next_page_token", "next_cursor"};
    MarkerSignals signals;
    for (const char* key : kKeys) {
        const auto found = root.find(key);
        if (found == root.end() || found->is_null()) {
            continue;
        }
        if (!found->is_string()) {
            signals.ambiguous = true;
        } else if (!found->get_ref<const std::string&>().empty()) {
            signals.nonEmpty = true;
        }
    }
    return signals;
}

// P1..P7 of design section 3.4, strictly top to bottom; the first match wins.
ListCompleteness classifyCompleteness(const Json& root, const ParsedModelList& list)
{
    using Kind = CompletenessKind;
    using Reason = CompletenessReason;

    const HasMore hasMore = hasMoreSignal(root);
    const MarkerSignals markers = continuationMarkers(root);
    const bool cursorFields = root.contains("first_id") || root.contains("last_id");

    if (list.entryCapReached) {  // P1
        return {Kind::Incomplete, Reason::EntryCap};
    }
    if (hasMore == HasMore::True) {  // P2
        return {Kind::Incomplete, Reason::ServerSignalsMore};
    }
    if (markers.nonEmpty) {  // P3
        if (hasMore == HasMore::False) {
            return {Kind::Unknown, Reason::ConflictingPagination};
        }
        return {Kind::Incomplete, Reason::ServerSignalsMore};
    }
    if (list.counts.malformed > 0) {  // P4
        return {Kind::Incomplete, Reason::MalformedElements};
    }
    if (hasMore == HasMore::Ambiguous || markers.ambiguous || (cursorFields && hasMore != HasMore::False)) {  // P5
        return {Kind::Unknown, Reason::AmbiguousPagination};
    }
    if (!root.contains("object")) {  // P6
        return {Kind::Unknown, Reason::ProfileUnrecognized};
    }
    return {Kind::Complete, Reason::None};  // P7
}

ParsedModelList withStatus(ModelListParseStatus status)
{
    ParsedModelList result;
    result.status = status;
    return result;
}

}  // namespace

ParsedModelList OpenAiModelListParser::parse(std::string_view body)
{
    // The size guard comes first: it protects this pure API from anything the caller hands over, before any parsing.
    if (body.size() > kModelListMaxBodyBytes) {
        return withStatus(ModelListParseStatus::BodyTooLarge);
    }

    // The whole length-aware text must be one JSON text. A raw NUL anywhere is refused (an escaped \u0000 inside a
    // string is valid JSON and is handled as an invalid id later). A leading UTF-8 BOM is refused too: this is a strict
    // policy of THIS parser, not a requirement of the standard (RFC 8259 section 8.1 forbids a generator to add a BOM but
    // lets a parser ignore it, and the vendored library would skip it silently). The status NotJson then means "not an
    // input this profile accepts", not a proof that the rest of the text is bad JSON; a compatible server that sends a
    // BOM is rejected, which is a stated compatibility boundary.
    if (!body.empty() && std::memchr(body.data(), '\0', body.size()) != nullptr) {
        return withStatus(ModelListParseStatus::NotJson);
    }
    if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF && static_cast<unsigned char>(body[1]) == 0xBB &&
        static_cast<unsigned char>(body[2]) == 0xBF) {
        return withStatus(ModelListParseStatus::NotJson);
    }

    const char* const first = body.data();
    const char* const last = body.data() + body.size();

    EnvelopeValidator validator;
    const bool valid = Json::sax_parse(first, last, &validator, Json::input_format_t::json, /*strict=*/true,
                                       /*ignore_comments=*/false);
    if (validator.nestingLimitReached || validator.numberLimitReached) {
        return withStatus(ModelListParseStatus::ParseLimitReached);
    }
    if (!valid || validator.syntaxError) {
        return withStatus(ModelListParseStatus::NotJson);
    }
    if (validator.duplicateKey) {
        return withStatus(ModelListParseStatus::UnexpectedShape);
    }

    // Pass 2: the text is now known to be one syntactically valid document with unique keys and at most 64 containers
    // deep, so the DOM build is bounded and unambiguous and pass 1 has already met every library error that this text can
    // raise; the mapping below only keeps the two kinds apart should that ever change. Only the library's own errors are
    // caught here (no message or token text is read); an allocation failure is not "not JSON" and propagates.
    Json root;
    try {
        root = Json::parse(first, last, nullptr, /*allow_exceptions=*/true, /*ignore_comments=*/false);
    } catch (const Json::exception& error) {
        return withStatus(error.id == EnvelopeValidator::kNumberOverflowErrorId ? ModelListParseStatus::ParseLimitReached
                                                                                  : ModelListParseStatus::NotJson);
    }

    if (!root.is_object()) {
        return withStatus(ModelListParseStatus::UnexpectedShape);
    }
    const auto data = root.find("data");
    if (data == root.end() || !data->is_array()) {
        return withStatus(ModelListParseStatus::UnexpectedShape);
    }
    const auto object = root.find("object");
    if (object != root.end() && !(object->is_string() && object->get_ref<const std::string&>() == "list")) {
        return withStatus(ModelListParseStatus::UnexpectedShape);
    }

    ParsedModelList result;
    result.status = ModelListParseStatus::ModelListOk;
    result.listPublished = true;
    result.counts.entries = data->size();

    std::unordered_set<std::string> seen;
    for (const Json& element : *data) {
        if (result.models.size() == kModelListMaxModels) {
            // Accepted models are at the cap and an element is left over: the tail is not examined, whatever it holds.
            result.entryCapReached = true;
            break;
        }
        ++result.counts.examined;

        const std::string* id = validId(element);
        if (id == nullptr) {
            ++result.counts.malformed;
            continue;
        }
        if (!seen.insert(*id).second) {
            ++result.counts.duplicates;
            continue;
        }

        DiscoveredModel model;
        model.apiModelId = *id;
        const auto owner = element.find("owned_by");
        if (owner != element.end() && owner->is_string() &&
            owner->get_ref<const std::string&>().size() <= kModelListMaxOwnedByBytes) {
            model.ownedBy = owner->get_ref<const std::string&>();
        }
        result.models.push_back(std::move(model));
    }
    result.counts.accepted = result.models.size();
    result.completeness = classifyCompleteness(root, result);
    return result;
}

ModelPresence OpenAiModelListParser::modelPresence(const ParsedModelList& list, std::string_view apiModelId)
{
    if (!list.listPublished) {
        return ModelPresence::Unknown;
    }
    for (const DiscoveredModel& model : list.models) {
        if (std::string_view(model.apiModelId) == apiModelId) {
            return ModelPresence::Listed;
        }
    }
    if (list.completeness.kind == CompletenessKind::Complete) {
        return ModelPresence::NotListed;
    }
    return ModelPresence::Unknown;
}

}  // namespace ai::application
