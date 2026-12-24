#pragma once

// L4-c: a pure, bounded check of the arguments a model returned for a tool call against the tool's own input schema, for the explicit
// SUBSET of JSON Schema that this application's tool definitions use. It is NOT a general JSON Schema validator, NOT a provider-side
// grammar guarantee (AgentToolDefinition::strictInputSchema still means provider-enforced conformance and is unaffected by this
// component) and NOT a replacement for the parsers/validators/gates behind the tools. Success only means "the arguments satisfy the
// supported constraints of this schema".
//
// No Qt, no JSON-library type, no file system, no network, no SQL, no state between calls, the inputs are never modified. The
// implementation keeps the exact original texts untouched: canonicalising, repairing, dropping unknown fields or truncating arguments is
// never done here; preserving the exact arguments stays the caller's duty.
//
// Supported schema keywords (only on schema nodes; a property NAME such as "type", "required" or "$ref" inside "properties" is data):
//   type (object|array|string|integer|boolean|null, or a non-empty array of distinct such names; may be absent),
//   properties, required (distinct strings), additionalProperties (boolean only),
//   items (one object schema), minItems, maxItems, minLength, maxLength (code points), minimum, maximum (exact 64-bit integers),
//   const, enum (non-empty; exact comparison, no floating-point values), and the metadata strings description, title, $comment.
// Numbers: only integers within 64 bits are compared. A JSON number written with a fraction or an exponent (1.0, 1e0, 2.5) or an integer
// beyond the 64-bit ranges is a "floating-point" value: it never satisfies type "integer", and it is REJECTED (arguments_schema_mismatch)
// by any node that sets minimum and/or maximum, whatever its type and whatever its mathematical value (no comparison, no rounding). A node
// with no numeric bound and no forbidding type/const/enum may accept it. "-0" is the integer 0.
// Everything else (pattern, format, $ref, $defs, allOf/anyOf/oneOf, if/then/else, not, boolean schema nodes, schema-valued
// additionalProperties, tuple items, prefixItems, "number", ...) is reported as unsupported, even inside an unused property.
//
// Closed error codes (fixed texts, never containing input, tool or property names, paths, prompts or secrets):
//   agent_session.argument_schema_invalid          the schema text is not valid JSON / not a well-formed schema (including a duplicate key)
//   agent_session.argument_schema_unsupported      a well-formed form outside the supported subset
//   agent_session.arguments_invalid_json           the arguments text is not valid JSON (including invalid UTF-8 and a duplicate key)
//   agent_session.arguments_schema_mismatch        the arguments do not satisfy the schema
//   agent_session.argument_validation_limit_exceeded  one of the limits below was exceeded (schema or arguments)
//
// Order of checks: schema size -> schema parse (events in document order: the FIRST defect found wins: syntax error, duplicate key,
// depth or node limit) -> schema form (any "invalid" defect anywhere wins over any "unsupported" one; independent of key order) ->
// arguments size -> arguments parse (same event rule) -> matching. The limits are enforced WHILE parsing, before an unbounded tree exists.
// They are limits of this pure component, not limits of a Run, and no hard deadline is promised. Memory exhaustion (std::bad_alloc) is
// never reported as an invalid schema/arguments.

#include "ai/common/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ai::providers {

// R1-B: WHY a well-formed arguments document did not satisfy the schema - a closed set of kinds plus a path that is built ONLY from the
// application's own schema (never from the model's data). It is a diagnostic fact, not a second verdict: the verdict stays the one code
// agent_session.arguments_schema_mismatch. Only the FIRST violation found is reported (the order of matching is deterministic).
//   wrong_type            the value's JSON type is not one the schema allows (also a floating-point literal where only integers are allowed)
//   const_mismatch        the value is not the schema's const
//   enum_mismatch         the value is none of the schema's enum values
//   unexpected_property   an object carries a key the schema does not declare while additionalProperties is false; the path names the
//                         PARENT object and never the key, because the key was chosen by the model
//   missing_required      a required property is absent; the path names the property (its name comes from the schema)
//   item_count            an array has fewer than minItems or more than maxItems elements
//   length                a string is shorter than minLength or longer than maxLength
//   number_range          an integer is below minimum or above maximum
//   float_rejected        a floating-point literal reached a node that sets minimum/maximum
// Path grammar: "$" is the root value; "/name" descends into a declared property; "/[]" descends into the elements of an array. A name from
// the schema is reduced to [A-Za-z0-9_.:-] (anything else becomes '?') and the whole path is cut at kToolArgumentViolationPathMaxBytes.
enum class ToolArgumentViolationKind : std::uint8_t {
    None,
    WrongType,
    ConstMismatch,
    EnumMismatch,
    UnexpectedProperty,
    MissingRequired,
    ItemCount,
    Length,
    NumberRange,
    FloatRejected
};

inline constexpr std::size_t kToolArgumentViolationPathMaxBytes = 120;

struct ToolArgumentViolation {
    ToolArgumentViolationKind kind {ToolArgumentViolationKind::None};
    std::string path;
};

// The stable lower-case token of a kind ("none" for None). Never contains input. Defined inline HERE (a pure enum-to-text table) so that the
// Application layer and its tests can print a kind without linking the adapter library that holds the validator itself.
[[nodiscard]] inline const char* toolArgumentViolationName(ToolArgumentViolationKind kind) noexcept
{
    switch (kind) {
    case ToolArgumentViolationKind::None: return "none";
    case ToolArgumentViolationKind::WrongType: return "wrong_type";
    case ToolArgumentViolationKind::ConstMismatch: return "const_mismatch";
    case ToolArgumentViolationKind::EnumMismatch: return "enum_mismatch";
    case ToolArgumentViolationKind::UnexpectedProperty: return "unexpected_property";
    case ToolArgumentViolationKind::MissingRequired: return "missing_required";
    case ToolArgumentViolationKind::ItemCount: return "item_count";
    case ToolArgumentViolationKind::Length: return "length";
    case ToolArgumentViolationKind::NumberRange: return "number_range";
    case ToolArgumentViolationKind::FloatRejected: return "float_rejected";
    }
    return "none";
}

// All comparisons are inclusive. Bytes refer to the complete JSON text. A "node" is every JSON value (container or scalar), including
// the values of schema keywords and the elements of const/enum; an object key is not a node. Depth is the maximal nesting of values from
// the root (a scalar root has depth 1).
inline constexpr std::size_t kToolArgumentSchemaMaxBytes = 256 * 1024;
inline constexpr std::size_t kToolArgumentsMaxBytes = 8 * 1024 * 1024;
inline constexpr std::size_t kToolArgumentMaxDepth = 64;
inline constexpr std::size_t kToolArgumentSchemaMaxNodes = 16384;
inline constexpr std::size_t kToolArgumentDataMaxNodes = 65536;

// Checks the WHOLE schema, including branches and properties that no concrete arguments would touch.
[[nodiscard]] common::Result<void> checkToolArgumentSchema(std::string_view schemaJson);

// Performs the same schema check first, then parses and matches the arguments.
[[nodiscard]] common::Result<void> validateToolArguments(std::string_view schemaJson, std::string_view argumentsJson);

// Same check and the same result as the two-argument form. `violation` (may be null) is cleared first and is filled ONLY when the result is
// agent_session.arguments_schema_mismatch; every other outcome leaves it at None.
[[nodiscard]] common::Result<void> validateToolArguments(
    std::string_view schemaJson, std::string_view argumentsJson, ToolArgumentViolation* violation);

} // namespace ai::providers
