#include "ai/providers/ToolArgumentValidation.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// See the header for the supported subset, the closed error codes, the limits and the order of checks. Nothing here touches the file
// system, the network or any global state; every function works only on its arguments.

namespace ai::providers {

namespace {

constexpr const char* kCodeSchemaInvalid = "agent_session.argument_schema_invalid";
constexpr const char* kCodeSchemaUnsupported = "agent_session.argument_schema_unsupported";
constexpr const char* kCodeArgumentsInvalidJson = "agent_session.arguments_invalid_json";
constexpr const char* kCodeArgumentsMismatch = "agent_session.arguments_schema_mismatch";
constexpr const char* kCodeLimitExceeded = "agent_session.argument_validation_limit_exceeded";

// Fixed texts: never any input, tool or property name, JSON path, prompt or secret.
common::Result<void> schemaInvalid()
{
    return common::Result<void>::failure({kCodeSchemaInvalid, "The tool argument schema is not a valid schema"});
}

common::Result<void> schemaUnsupported()
{
    return common::Result<void>::failure({kCodeSchemaUnsupported, "The tool argument schema uses a form that is not supported"});
}

common::Result<void> argumentsInvalidJson()
{
    return common::Result<void>::failure({kCodeArgumentsInvalidJson, "The tool arguments are not a valid JSON document"});
}

common::Result<void> argumentsMismatch()
{
    return common::Result<void>::failure({kCodeArgumentsMismatch, "The tool arguments do not match the argument schema"});
}

common::Result<void> limitExceeded()
{
    return common::Result<void>::failure({kCodeLimitExceeded, "The tool argument validation limit was exceeded"});
}

// ---- the parsed JSON value (own tree: duplicate keys are rejected, never last-key-wins) -------------------------------------------

enum class Kind : std::uint8_t { Null, Bool, Int, UInt, Float, String, Array, Object };

struct Member;

struct Value {
    Kind kind {Kind::Null};
    bool boolean {false};
    std::int64_t integer {0};
    std::uint64_t unsignedInteger {0};
    std::string text;
    std::vector<Value> items;
    std::vector<Member> members;
};

struct Member {
    std::string key;
    Value value;
};

enum class ParseStatus { Ok, Syntax, Limit };

// Builds the tree from SAX events and enforces the node and depth budgets WHILE parsing, before an unbounded tree can exist.
class TreeBuilder final : public nlohmann::json_sax<nlohmann::json> {
public:
    using Base = nlohmann::json_sax<nlohmann::json>;

    TreeBuilder(Value& root, std::size_t maxNodes) : root_(&root), maxNodes_(maxNodes) {}

    [[nodiscard]] ParseStatus status() const noexcept { return status_; }

    bool null() override { return add(Kind::Null) != nullptr; }

    bool boolean(bool value) override
    {
        Value* node = add(Kind::Bool);
        if (node == nullptr) return false;
        node->boolean = value;
        return true;
    }

    bool number_integer(Base::number_integer_t value) override
    {
        Value* node = add(Kind::Int);
        if (node == nullptr) return false;
        node->integer = static_cast<std::int64_t>(value);
        return true;
    }

    bool number_unsigned(Base::number_unsigned_t value) override
    {
        Value* node = add(Kind::UInt);
        if (node == nullptr) return false;
        node->unsignedInteger = static_cast<std::uint64_t>(value);
        return true;
    }

    // Any literal with a fraction or an exponent, and any integer outside the 64-bit ranges: a floating-point value, never an integer.
    bool number_float(Base::number_float_t, const Base::string_t&) override { return add(Kind::Float) != nullptr; }

    bool string(Base::string_t& value) override
    {
        Value* node = add(Kind::String);
        if (node == nullptr) return false;
        node->text.assign(value.data(), value.size());
        return true;
    }

    bool binary(Base::binary_t&) override { return fail(ParseStatus::Syntax); }

    bool start_object(std::size_t) override { return open(Kind::Object); }

    bool key(Base::string_t& value) override
    {
        Frame& frame = frames_.back();
        if (!frame.keys.insert(std::string(value.data(), value.size())).second) return fail(ParseStatus::Syntax);   // duplicate key
        frame.pendingKey.assign(value.data(), value.size());
        return true;
    }

    bool end_object() override
    {
        frames_.pop_back();
        return true;
    }

    bool start_array(std::size_t) override { return open(Kind::Array); }

    bool end_array() override
    {
        frames_.pop_back();
        return true;
    }

    bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&) override
    {
        if (status_ == ParseStatus::Ok) status_ = ParseStatus::Syntax;
        return false;
    }

private:
    struct Frame {
        Value* node {nullptr};
        std::unordered_set<std::string> keys;
        std::string pendingKey;
    };

    bool fail(ParseStatus status)
    {
        if (status_ == ParseStatus::Ok) status_ = status;
        return false;
    }

    bool open(Kind kind)
    {
        Value* node = add(kind);
        if (node == nullptr) return false;
        Frame frame;
        frame.node = node;
        frames_.push_back(std::move(frame));
        return true;
    }

    // The new value would sit at depth frames_.size() + 1 (the root is depth 1).
    Value* add(Kind kind)
    {
        if (frames_.size() + 1 > kToolArgumentMaxDepth || nodes_ >= maxNodes_) {
            fail(ParseStatus::Limit);
            return nullptr;
        }
        ++nodes_;
        Value* slot = nullptr;
        if (frames_.empty()) {
            slot = root_;
        } else {
            Frame& frame = frames_.back();
            Value& parent = *frame.node;
            if (parent.kind == Kind::Array) {
                parent.items.emplace_back();
                slot = &parent.items.back();
            } else {
                parent.members.push_back(Member {std::move(frame.pendingKey), Value {}});
                frame.pendingKey.clear();
                slot = &parent.members.back().value;
            }
        }
        slot->kind = kind;
        return slot;
    }

    Value* root_;
    std::size_t maxNodes_;
    std::size_t nodes_ {0};
    ParseStatus status_ {ParseStatus::Ok};
    std::vector<Frame> frames_;
};

// Size check first, then the event-ordered parse. The tree lives in `out`, which the caller keeps in place afterwards.
ParseStatus parseDocument(std::string_view text, std::size_t maxBytes, std::size_t maxNodes, Value& out)
{
    if (text.size() > maxBytes) return ParseStatus::Limit;
    if (text.empty()) return ParseStatus::Syntax;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB
        && static_cast<unsigned char>(text[2]) == 0xBF) {
        return ParseStatus::Syntax;   // a byte-order mark is not part of a JSON text
    }
    TreeBuilder builder(out, maxNodes);
    bool parsed = false;
    try {
        parsed = nlohmann::json::sax_parse(text.data(), text.data() + text.size(), &builder);
    } catch (const std::bad_alloc&) {
        throw;   // memory exhaustion is never reported as an invalid input
    } catch (const std::exception&) {
        return ParseStatus::Syntax;
    }
    if (builder.status() != ParseStatus::Ok) return builder.status();
    return parsed ? ParseStatus::Ok : ParseStatus::Syntax;
}

// ---- exact 64-bit integers ----------------------------------------------------------------------------------------------------------

struct Num {
    bool negative {false};
    std::uint64_t magnitude {0};
};

std::optional<Num> numberOf(const Value& value)
{
    if (value.kind == Kind::UInt) return Num {false, value.unsignedInteger};
    if (value.kind != Kind::Int) return std::nullopt;
    if (value.integer >= 0) return Num {false, static_cast<std::uint64_t>(value.integer)};
    // |INT64_MIN| does not fit a signed value: negate the value plus one, then add one back in unsigned arithmetic.
    return Num {true, static_cast<std::uint64_t>(-(value.integer + 1)) + 1U};
}

int compareNum(const Num& left, const Num& right)
{
    if (left.negative != right.negative) return left.negative ? -1 : 1;
    if (left.magnitude == right.magnitude) return 0;
    const bool lessMagnitude = left.magnitude < right.magnitude;
    if (left.negative) return lessMagnitude ? 1 : -1;
    return lessMagnitude ? -1 : 1;
}

// ---- the compiled schema ------------------------------------------------------------------------------------------------------------

constexpr unsigned kTypeNull = 1U;
constexpr unsigned kTypeBoolean = 2U;
constexpr unsigned kTypeInteger = 4U;
constexpr unsigned kTypeString = 8U;
constexpr unsigned kTypeArray = 16U;
constexpr unsigned kTypeObject = 32U;

struct Schema {
    bool hasType {false};
    unsigned typeMask {0};
    const Value* constValue {nullptr};
    bool hasEnum {false};
    std::vector<const Value*> enumValues;
    std::unordered_map<std::string_view, std::unique_ptr<Schema>> properties;   // keys view into the schema tree, which outlives this
    std::vector<std::string_view> required;
    bool noAdditionalProperties {false};
    std::unique_ptr<Schema> items;
    std::optional<std::uint64_t> minItems;
    std::optional<std::uint64_t> maxItems;
    std::optional<std::uint64_t> minLength;
    std::optional<std::uint64_t> maxLength;
    std::optional<Num> minimum;
    std::optional<Num> maximum;
};

// "invalid" anywhere wins over "unsupported" anywhere; neither depends on the order of keys inside a container.
struct Defects {
    bool invalid {false};
    bool unsupported {false};
};

bool containsFloat(const Value& value)
{
    if (value.kind == Kind::Float) return true;
    for (const Value& item : value.items) {
        if (containsFloat(item)) return true;
    }
    for (const Member& member : value.members) {
        if (containsFloat(member.value)) return true;
    }
    return false;
}

// A non-negative integer count/length bound; fractions, exponents, negatives and values beyond 64 bits are not one.
std::optional<std::uint64_t> countOf(const Value& value)
{
    const auto number = numberOf(value);
    if (!number || number->negative) return std::nullopt;
    return number->magnitude;
}

unsigned typeBitOf(std::string_view name)
{
    if (name == "object") return kTypeObject;
    if (name == "array") return kTypeArray;
    if (name == "string") return kTypeString;
    if (name == "integer") return kTypeInteger;
    if (name == "boolean") return kTypeBoolean;
    if (name == "null") return kTypeNull;
    return 0U;
}

void compileType(const Value& value, Schema& schema, Defects& defects)
{
    std::vector<const Value*> names;
    if (value.kind == Kind::String) {
        names.push_back(&value);
    } else if (value.kind == Kind::Array) {
        if (value.items.empty()) {
            defects.invalid = true;
            return;
        }
        for (const Value& item : value.items) names.push_back(&item);
    } else {
        defects.invalid = true;
        return;
    }
    unsigned mask = 0U;
    std::unordered_set<std::string_view> seen;
    for (const Value* name : names) {
        if (name->kind != Kind::String) {
            defects.invalid = true;
            return;
        }
        if (!seen.insert(std::string_view(name->text)).second) {
            defects.invalid = true;   // a repeated type name
            return;
        }
        const unsigned bit = typeBitOf(name->text);
        if (bit == 0U) {
            defects.unsupported = true;   // an unknown type name, including "number"
        } else {
            mask |= bit;
        }
    }
    schema.hasType = true;
    schema.typeMask = mask;
}

void compileNode(const Value& node, Schema& schema, Defects& defects);

void compileProperties(const Value& value, Schema& schema, Defects& defects)
{
    if (value.kind != Kind::Object) {
        defects.invalid = true;
        return;
    }
    for (const Member& member : value.members) {
        auto child = std::make_unique<Schema>();
        compileNode(member.value, *child, defects);
        if (defects.invalid) return;
        schema.properties.emplace(std::string_view(member.key), std::move(child));
    }
}

void compileRequired(const Value& value, Schema& schema, Defects& defects)
{
    if (value.kind != Kind::Array) {
        defects.invalid = true;
        return;
    }
    std::unordered_set<std::string_view> seen;
    for (const Value& item : value.items) {
        if (item.kind != Kind::String || !seen.insert(std::string_view(item.text)).second) {
            defects.invalid = true;
            return;
        }
        schema.required.emplace_back(item.text);
    }
}

void compileEnum(const Value& value, Schema& schema, Defects& defects)
{
    if (value.kind != Kind::Array || value.items.empty()) {
        defects.invalid = true;
        return;
    }
    for (const Value& item : value.items) {
        if (containsFloat(item)) {
            defects.unsupported = true;
            return;
        }
    }
    schema.hasEnum = true;
    for (const Value& item : value.items) schema.enumValues.push_back(&item);
}

void compileBound(const Value& value, std::optional<std::uint64_t>& target, Defects& defects)
{
    const auto count = countOf(value);
    if (!count) {
        defects.invalid = true;
        return;
    }
    target = *count;
}

void compileNumericBound(const Value& value, std::optional<Num>& target, Defects& defects)
{
    if (value.kind == Kind::Float) {
        defects.unsupported = true;   // a fraction, an exponent or a value beyond 64 bits is never rounded
        return;
    }
    const auto number = numberOf(value);
    if (!number) {
        defects.invalid = true;
        return;
    }
    target = *number;
}

void compileNode(const Value& node, Schema& schema, Defects& defects)
{
    if (defects.invalid) return;
    if (node.kind != Kind::Object) {
        if (node.kind == Kind::Bool) {
            defects.unsupported = true;   // a boolean schema node
        } else {
            defects.invalid = true;
        }
        return;
    }
    for (const Member& member : node.members) {
        if (defects.invalid) return;
        const std::string& key = member.key;
        const Value& value = member.value;
        if (key == "type") {
            compileType(value, schema, defects);
        } else if (key == "const") {
            if (containsFloat(value)) {
                defects.unsupported = true;
            } else {
                schema.constValue = &value;
            }
        } else if (key == "enum") {
            compileEnum(value, schema, defects);
        } else if (key == "properties") {
            compileProperties(value, schema, defects);
        } else if (key == "required") {
            compileRequired(value, schema, defects);
        } else if (key == "additionalProperties") {
            if (value.kind == Kind::Bool) {
                schema.noAdditionalProperties = !value.boolean;
            } else if (value.kind == Kind::Object) {
                defects.unsupported = true;   // a schema-valued additionalProperties
            } else {
                defects.invalid = true;
            }
        } else if (key == "items") {
            if (value.kind == Kind::Object) {
                schema.items = std::make_unique<Schema>();
                compileNode(value, *schema.items, defects);
            } else if (value.kind == Kind::Bool || value.kind == Kind::Array) {
                defects.unsupported = true;   // a boolean schema or a tuple form
            } else {
                defects.invalid = true;
            }
        } else if (key == "minItems") {
            compileBound(value, schema.minItems, defects);
        } else if (key == "maxItems") {
            compileBound(value, schema.maxItems, defects);
        } else if (key == "minLength") {
            compileBound(value, schema.minLength, defects);
        } else if (key == "maxLength") {
            compileBound(value, schema.maxLength, defects);
        } else if (key == "minimum") {
            compileNumericBound(value, schema.minimum, defects);
        } else if (key == "maximum") {
            compileNumericBound(value, schema.maximum, defects);
        } else if (key == "description" || key == "title" || key == "$comment") {
            if (value.kind != Kind::String) defects.invalid = true;
        } else {
            defects.unsupported = true;   // pattern, format, $ref, $defs, allOf/anyOf/oneOf, if/then/else, not, prefixItems, ...
        }
    }
    if (defects.invalid) return;
    if ((schema.minItems && schema.maxItems && *schema.minItems > *schema.maxItems)
        || (schema.minLength && schema.maxLength && *schema.minLength > *schema.maxLength)
        || (schema.minimum && schema.maximum && compareNum(*schema.minimum, *schema.maximum) > 0)) {
        defects.invalid = true;   // an inverted pair
    }
}

// ---- matching -----------------------------------------------------------------------------------------------------------------------

unsigned typeBitOfValue(const Value& value)
{
    switch (value.kind) {
    case Kind::Null: return kTypeNull;
    case Kind::Bool: return kTypeBoolean;
    case Kind::Int:
    case Kind::UInt: return kTypeInteger;
    case Kind::String: return kTypeString;
    case Kind::Array: return kTypeArray;
    case Kind::Object: return kTypeObject;
    case Kind::Float: break;   // a floating-point value is none of the supported types
    }
    return 0U;
}

// Exact JSON equality. Booleans never equal integers, signed and unsigned integers compare by number, objects ignore key order, and a
// floating-point value equals nothing (the schema side never contains one).
bool jsonEqual(const Value& left, const Value& right)
{
    const auto leftNumber = numberOf(left);
    const auto rightNumber = numberOf(right);
    if (leftNumber || rightNumber) {
        return leftNumber && rightNumber && compareNum(*leftNumber, *rightNumber) == 0;
    }
    if (left.kind != right.kind || left.kind == Kind::Float) return false;
    switch (left.kind) {
    case Kind::Null: return true;
    case Kind::Bool: return left.boolean == right.boolean;
    case Kind::String: return left.text == right.text;
    case Kind::Array:
        if (left.items.size() != right.items.size()) return false;
        for (std::size_t index = 0; index < left.items.size(); ++index) {
            if (!jsonEqual(left.items[index], right.items[index])) return false;
        }
        return true;
    case Kind::Object: {
        if (left.members.size() != right.members.size()) return false;
        std::unordered_map<std::string_view, const Value*> byKey;
        byKey.reserve(right.members.size());
        for (const Member& member : right.members) byKey.emplace(std::string_view(member.key), &member.value);
        for (const Member& member : left.members) {
            const auto found = byKey.find(std::string_view(member.key));
            if (found == byKey.end() || !jsonEqual(member.value, *found->second)) return false;
        }
        return true;
    }
    default: break;
    }
    return false;
}

std::uint64_t codePointCount(const std::string& text)
{
    std::uint64_t count = 0;
    for (const char byte : text) {
        if ((static_cast<unsigned char>(byte) & 0xC0U) != 0x80U) ++count;   // every byte that is not a UTF-8 continuation byte
    }
    return count;
}

// R1-B: the first violation of one matching run. The path is kept ONLY when a caller asked for the detail (out != nullptr); the verdict never
// depends on it. Every segment comes from the schema (a declared property name), never from the model's data.
struct Probe {
    ToolArgumentViolation* out {nullptr};
    std::string path {"$"};
    bool recorded {false};
    bool pathTruncated {false};
};

std::string safeSegment(std::string_view name)
{
    std::string segment;
    segment.reserve(name.size());
    for (const char ch : name) {
        const bool plain = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '.'
            || ch == ':' || ch == '-';
        segment.push_back(plain ? ch : '?');
    }
    return segment;
}

// Appends one "/segment" for the lifetime of the scope and restores BOTH the path and the truncation flag afterwards (a long branch must not
// leave its "..." marker on a later, short path). A schema name is reduced to the closed alphabet; the array marker "[]" is the grammar's own
// token and is appended verbatim (`arrayMarker`). Nothing is built when no detail was requested.
class PathScope {
public:
    PathScope(Probe& probe, std::string_view segment, bool arrayMarker = false)
        : probe_(probe), restoreSize_(probe.path.size()), restoreTruncated_(probe.pathTruncated)
    {
        if (probe_.out == nullptr) return;
        if (probe_.path.size() >= kToolArgumentViolationPathMaxBytes) {
            probe_.pathTruncated = true;
            return;
        }
        probe_.path.push_back('/');
        if (arrayMarker) probe_.path.append(segment);
        else probe_.path += safeSegment(segment);
    }
    ~PathScope()
    {
        probe_.path.resize(restoreSize_);
        probe_.pathTruncated = restoreTruncated_;
    }
    PathScope(const PathScope&) = delete;
    PathScope& operator=(const PathScope&) = delete;

private:
    Probe& probe_;
    std::size_t restoreSize_;
    bool restoreTruncated_;
};

// Records the FIRST violation and returns false so every call site stays `return reject(...)`. `extraSegment` is a schema-declared name
// (a missing required property) appended to the current path for this one record.
bool reject(Probe& probe, ToolArgumentViolationKind kind, std::string_view extraSegment = {})
{
    if (probe.recorded) return false;
    probe.recorded = true;
    if (probe.out == nullptr) return false;
    std::string path = probe.path;
    bool truncated = probe.pathTruncated;
    if (!extraSegment.empty()) {
        // A segment that does not fit is never silently dropped: a parent path that already fills the limit is marked like any cut path.
        if (path.size() < kToolArgumentViolationPathMaxBytes) {
            path.push_back('/');
            path += safeSegment(extraSegment);
        } else {
            truncated = true;
        }
    }
    if (path.size() > kToolArgumentViolationPathMaxBytes || truncated) {
        path.resize(std::min(path.size(), kToolArgumentViolationPathMaxBytes));
        path += "...";
    }
    probe.out->kind = kind;
    probe.out->path = std::move(path);
    return false;
}

bool matches(const Schema& schema, const Value& value, Probe& probe);

bool matchesObject(const Schema& schema, const Value& value, Probe& probe)
{
    for (const Member& member : value.members) {
        const auto property = schema.properties.find(std::string_view(member.key));
        if (property != schema.properties.end()) {
            const PathScope scope(probe, property->first);
            if (!matches(*property->second, member.value, probe)) return false;
        } else if (schema.noAdditionalProperties) {
            return reject(probe, ToolArgumentViolationKind::UnexpectedProperty);   // the PARENT path; the key is the model's own text
        }
    }
    if (!schema.required.empty()) {
        std::unordered_set<std::string_view> present;
        present.reserve(value.members.size());
        for (const Member& member : value.members) present.insert(std::string_view(member.key));
        for (const std::string_view name : schema.required) {
            if (!present.contains(name)) return reject(probe, ToolArgumentViolationKind::MissingRequired, name);   // a missing key is not a present null
        }
    }
    return true;
}

bool matchesArray(const Schema& schema, const Value& value, Probe& probe)
{
    const std::uint64_t size = value.items.size();
    if (schema.minItems && size < *schema.minItems) return reject(probe, ToolArgumentViolationKind::ItemCount);
    if (schema.maxItems && size > *schema.maxItems) return reject(probe, ToolArgumentViolationKind::ItemCount);
    if (schema.items) {
        for (const Value& item : value.items) {
            const PathScope scope(probe, "[]", true);
            if (!matches(*schema.items, item, probe)) return false;
        }
    }
    return true;
}

bool matches(const Schema& schema, const Value& value, Probe& probe)
{
    if (schema.hasType && (schema.typeMask & typeBitOfValue(value)) == 0U) return reject(probe, ToolArgumentViolationKind::WrongType);
    if (schema.constValue != nullptr && !jsonEqual(*schema.constValue, value)) return reject(probe, ToolArgumentViolationKind::ConstMismatch);
    if (schema.hasEnum) {
        bool found = false;
        for (const Value* candidate : schema.enumValues) {
            if (jsonEqual(*candidate, value)) {
                found = true;
                break;
            }
        }
        if (!found) return reject(probe, ToolArgumentViolationKind::EnumMismatch);
    }
    // The remaining constraints apply only to the value's actual type.
    switch (value.kind) {
    case Kind::Object: return matchesObject(schema, value, probe);
    case Kind::Array: return matchesArray(schema, value, probe);
    case Kind::String: {
        const std::uint64_t length = codePointCount(value.text);
        if (schema.minLength && length < *schema.minLength) return reject(probe, ToolArgumentViolationKind::Length);
        if (schema.maxLength && length > *schema.maxLength) return reject(probe, ToolArgumentViolationKind::Length);
        return true;
    }
    case Kind::Int:
    case Kind::UInt: {
        const Num number = *numberOf(value);
        if (schema.minimum && compareNum(number, *schema.minimum) < 0) return reject(probe, ToolArgumentViolationKind::NumberRange);
        if (schema.maximum && compareNum(number, *schema.maximum) > 0) return reject(probe, ToolArgumentViolationKind::NumberRange);
        return true;
    }
    case Kind::Float:
        // Conservative boundary: a floating-point literal (fraction, exponent, integer beyond 64 bits) never satisfies a node that sets a
        // numeric bound. It is neither compared nor rounded; a node without a bound and without a forbidding type/const/enum accepts it.
        if (schema.minimum || schema.maximum) return reject(probe, ToolArgumentViolationKind::FloatRejected);
        return true;
    default: break;
    }
    return true;
}

// Schema size/parse/form. On success `schema` points into `tree`, which the caller must keep alive and in place.
common::Result<void> prepareSchema(std::string_view schemaJson, Value& tree, Schema& schema)
{
    switch (parseDocument(schemaJson, kToolArgumentSchemaMaxBytes, kToolArgumentSchemaMaxNodes, tree)) {
    case ParseStatus::Ok: break;
    case ParseStatus::Limit: return limitExceeded();
    case ParseStatus::Syntax: return schemaInvalid();
    }
    Defects defects;
    compileNode(tree, schema, defects);
    if (defects.invalid) return schemaInvalid();
    if (defects.unsupported) return schemaUnsupported();
    return common::Result<void>::ok();
}

} // namespace

common::Result<void> checkToolArgumentSchema(std::string_view schemaJson)
{
    Value tree;
    Schema schema;
    return prepareSchema(schemaJson, tree, schema);
}

common::Result<void> validateToolArguments(std::string_view schemaJson, std::string_view argumentsJson)
{
    return validateToolArguments(schemaJson, argumentsJson, nullptr);
}

common::Result<void> validateToolArguments(
    std::string_view schemaJson, std::string_view argumentsJson, ToolArgumentViolation* violation)
{
    if (violation != nullptr) *violation = {};
    Value schemaTree;
    Schema schema;
    auto prepared = prepareSchema(schemaJson, schemaTree, schema);
    if (!prepared.success()) return prepared;

    Value arguments;
    switch (parseDocument(argumentsJson, kToolArgumentsMaxBytes, kToolArgumentDataMaxNodes, arguments)) {
    case ParseStatus::Ok: break;
    case ParseStatus::Limit: return limitExceeded();
    case ParseStatus::Syntax: return argumentsInvalidJson();
    }
    Probe probe;
    probe.out = violation;
    return matches(schema, arguments, probe) ? common::Result<void>::ok() : argumentsMismatch();
}

} // namespace ai::providers
