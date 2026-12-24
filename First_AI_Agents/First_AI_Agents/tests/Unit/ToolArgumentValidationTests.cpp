// L4-c: contract tests of the pure tool-argument validator (ai::providers::checkToolArgumentSchema / validateToolArguments).
// No Qt, no HTTP, no SQLite, no file system, no threads, no sleeps. Every schema, argument text and expected result below is a LITERAL
// written here, never produced by walking the schema with the code under test. Non-ASCII text is written as explicit UTF-8 byte escapes
// and the JSON escape character is spelled by value (kBs) so the source does not depend on the compiler's source charset. The real
// product tool definitions are only BUILT in memory (no Planner/runner/session is started); their payloads are literals as well.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/application/agents/AgentToolTurnLoopRunner.hpp"
#include "ai/application/execution/ExecutionManifestDraftParser.hpp"
#include "ai/application/execution/ExecutionManifestPlanner.hpp"
#include "ai/application/workspace/ToolRegistry.hpp"
#include "ai/providers/ToolArgumentValidation.hpp"

#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace ai;
using providers::checkToolArgumentSchema;
using providers::validateToolArguments;

constexpr const char* kInvalid = "agent_session.argument_schema_invalid";
constexpr const char* kUnsupported = "agent_session.argument_schema_unsupported";
constexpr const char* kBadJson = "agent_session.arguments_invalid_json";
constexpr const char* kMismatch = "agent_session.arguments_schema_mismatch";
constexpr const char* kLimit = "agent_session.argument_validation_limit_exceeded";

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

const std::string kBs(1, '\x5C');   // the JSON escape character, spelled by value
const std::string kQuote(1, '"');

// UTF-8 text as explicit bytes (a hex escape is never followed by a hex digit here).
const std::string kCyr3 = "\xD0\x9F\xD1\x80\xD0\xB8";   // three Cyrillic letters, 6 bytes
const std::string kEAcute = "\xC3\xA9";                  // U+00E9, 1 code point
const std::string kEmoji = "\xF0\x9F\x98\x80";           // U+1F600, 1 code point, 4 bytes
const std::string kCombining = "e\xCC\x81";              // e + U+0301, 2 code points

std::string codeOf(const common::Result<void>& result)
{
    return result.success() ? std::string {} : result.error()->code;
}

std::string messageOf(const common::Result<void>& result)
{
    return result.success() ? std::string {} : result.error()->message;
}

// One validation with the expected code ("" = success). The inputs are copied first and compared afterwards: they are never modified.
void expect(const std::string& schema, const std::string& arguments, const std::string& code, const std::string& what)
{
    const std::string schemaBefore = schema;
    const std::string argumentsBefore = arguments;
    const auto result = validateToolArguments(schema, arguments);
    check(codeOf(result) == code, what + " [expected '" + code + "', got '" + codeOf(result) + "']");
    check(schema == schemaBefore && arguments == argumentsBefore, what + " [inputs unchanged]");
}

void ok(const std::string& schema, const std::string& arguments, const std::string& what) { expect(schema, arguments, "", what); }
void rejects(const std::string& schema, const std::string& arguments, const std::string& what) { expect(schema, arguments, kMismatch, what); }

void schemaCode(const std::string& schema, const std::string& code, const std::string& what)
{
    const std::string before = schema;
    const auto result = checkToolArgumentSchema(schema);
    check(codeOf(result) == code, what + " [check: expected '" + code + "', got '" + codeOf(result) + "']");
    check(schema == before, what + " [schema unchanged]");
    // validateToolArguments performs the same schema check first: the schema code wins over any arguments (here valid ones, "{}").
    if (!code.empty()) check(codeOf(validateToolArguments(schema, "{}")) == code, what + " [validate reports the same schema code]");
}

std::string str(const std::string& body) { return kQuote + body + kQuote; }

std::string repeat(const std::string& unit, std::size_t count)
{
    std::string text;
    text.reserve(unit.size() * count);
    for (std::size_t index = 0; index < count; ++index) text += unit;
    return text;
}

std::string padTo(std::string text, std::size_t size)
{
    if (text.size() < size) text.append(size - text.size(), ' ');
    return text;
}

// Replaces exactly one occurrence (the check fails when the fixture text drifted).
std::string replaceOnce(std::string text, const std::string& from, const std::string& to)
{
    const auto position = text.find(from);
    check(position != std::string::npos, "fixture contains '" + from + "'");
    if (position != std::string::npos) text.replace(position, from.size(), to);
    return text;
}

// ---- G1: objects, required, additionalProperties, nullable ----------------------------------------------------------------------------
void objectTests()
{
    const std::string strictObject =
        R"J({"type":"object","properties":{"a":{"type":"string"},"b":{"type":"integer"}},"required":["a"],"additionalProperties":false})J";
    ok(strictObject, R"J({"a":"x"})J", "object: only the required property");
    ok(strictObject, R"J({"a":"x","b":1})J", "object: required and optional");
    ok(strictObject, R"J({"b":1,"a":"x"})J", "object: member order is irrelevant");
    rejects(strictObject, "{}", "object: required property missing");
    rejects(strictObject, R"J({"b":1})J", "object: required missing, optional present");
    rejects(strictObject, R"J({"a":"x","c":1})J", "object: extra property with additionalProperties=false");
    rejects(strictObject, R"J({"a":null})J", "object: null is not a string");
    rejects(strictObject, R"J({"a":"x","b":null})J", "object: an optional integer is not nullable by omission");
    rejects(strictObject, R"J({"a":"x","b":"1"})J", "object: wrong optional type");
    rejects(strictObject, "[]", "object: an array is not an object");
    rejects(strictObject, str("x"), "object: a string is not an object");
    rejects(strictObject, "null", "object: null is not an object");

    const std::string looseObject = R"J({"type":"object","properties":{"a":{"type":"string"}}})J";
    ok(looseObject, "{}", "object: declared properties are not required automatically");
    ok(looseObject, R"J({"a":"x","zz":[1,2]})J", "object: extras are allowed when additionalProperties is absent");
    rejects(looseObject, R"J({"a":1})J", "object: a declared property is still typed without being required");
    ok(R"J({"type":"object","additionalProperties":true})J", R"J({"k":1})J", "object: additionalProperties=true allows extras");
    rejects(R"J({"type":"object","additionalProperties":false})J", R"J({"k":1})J", "object: additionalProperties=false with no properties");
    ok(R"J({"type":"object","additionalProperties":false})J", "{}", "object: an empty object satisfies a closed empty schema");

    const std::string nullableString =
        R"J({"type":"object","properties":{"a":{"type":["string","null"]}},"required":["a"],"additionalProperties":false})J";
    ok(nullableString, R"J({"a":null})J", "nullable: a present null");
    ok(nullableString, R"J({"a":"x"})J", "nullable: a string");
    rejects(nullableString, "{}", "nullable: a missing key is not a present null");
    rejects(nullableString, R"J({"a":1})J", "nullable: an integer");

    const std::string nullableObject =
        R"J({"type":["object","null"],"properties":{"x":{"type":"string"}},"required":["x"],"additionalProperties":false})J";
    ok(nullableObject, "null", "nullable object: null is not checked as an object");
    ok(nullableObject, R"J({"x":"1"})J", "nullable object: an object");
    rejects(nullableObject, "{}", "nullable object: an object missing its required key");
    rejects(nullableObject, R"J({"x":"1","y":1})J", "nullable object: an object with an extra key");
    rejects(nullableObject, str("s"), "nullable object: a string");
    rejects(nullableObject, "[]", "nullable object: an array");

    // Constraints apply only to the value's actual type (type/const/enum stay independent).
    const std::string untyped = R"J({"required":["a"],"minLength":3,"minItems":2,"minimum":5})J";
    ok(untyped, R"J({"a":1})J", "untyped: an object with the required key");
    ok(untyped, "true", "untyped: a boolean ignores all of them");
    ok(untyped, "null", "untyped: null ignores all of them");
    ok(untyped, str("abc"), "untyped: a string of exactly minLength");
    rejects(untyped, str("ab"), "untyped: a string below minLength");
    ok(untyped, "[1,2]", "untyped: an array of exactly minItems");
    rejects(untyped, "[1]", "untyped: an array below minItems");
    ok(untyped, "5", "untyped: an integer equal to minimum");
    rejects(untyped, "4", "untyped: an integer below minimum");
    rejects(untyped, "2.5", "untyped: a floating-point value is refused by a node with a numeric bound (R1, see floatBoundTests)");

    // Property NAMES equal to schema keywords stay data names.
    const std::string keywordNames =
        R"J({"type":"object","properties":{"type":{"type":"string"},"$ref":{"type":"integer"},"description":{"type":"boolean"},"required":{"type":"boolean"},"enum":{"type":"null"},"properties":{"type":"array"}},"required":["type","$ref"],"additionalProperties":false})J";
    schemaCode(keywordNames, "", "keyword-named properties: the schema is supported");
    ok(keywordNames, R"J({"type":"x","$ref":1,"description":true,"required":false,"enum":null,"properties":[]})J", "keyword-named properties: all present");
    ok(keywordNames, R"J({"type":"x","$ref":1})J", "keyword-named properties: only the required ones");
    rejects(keywordNames, R"J({"type":1,"$ref":1})J", "keyword-named properties: 'type' is typed as data");
    rejects(keywordNames, R"J({"type":"x"})J", "keyword-named properties: '$ref' is required");
    rejects(keywordNames, R"J({"type":"x","$ref":1,"pattern":"a"})J", "keyword-named properties: an unlisted name is extra data");

    // Nested forms: every element is checked, not only the first.
    const std::string nested =
        R"J({"type":"object","properties":{"list":{"type":"array","items":{"type":"object","properties":{"id":{"type":"integer","minimum":1},"tags":{"type":"array","items":{"type":"string","maxLength":3}}},"required":["id"],"additionalProperties":false}}},"required":["list"],"additionalProperties":false})J";
    ok(nested, R"J({"list":[]})J", "nested: an empty list");
    ok(nested, R"J({"list":[{"id":1,"tags":["abc"]},{"id":2}]})J", "nested: valid elements");
    rejects(nested, R"J({"list":[{"id":1},{"id":0}]})J", "nested: the LAST element is below the minimum");
    rejects(nested, R"J({"list":[{"id":1,"tags":["ab","abcd"]}]})J", "nested: the second tag is too long");
    rejects(nested, R"J({"list":[{"id":1,"extra":true}]})J", "nested: an extra field of an element");
    rejects(nested, R"J({"list":[{"tags":[]}]})J", "nested: an element missing its id");
    rejects(nested, "{}", "nested: the list is missing");
}

// ---- G1: arrays ----------------------------------------------------------------------------------------------------------------------
void arrayTests()
{
    const std::string bounded = R"J({"type":"array","items":{"type":"integer"},"minItems":1,"maxItems":3})J";
    rejects(bounded, "[]", "array: below minItems");
    ok(bounded, "[1]", "array: exactly minItems");
    ok(bounded, "[1,2,3]", "array: exactly maxItems");
    rejects(bounded, "[1,2,3,4]", "array: above maxItems");
    rejects(bounded, R"J([1,"x"])J", "array: the second element has the wrong type");
    rejects(bounded, R"J([1,2,"x"])J", "array: the last element has the wrong type");
    rejects(bounded, R"J(["x"])J", "array: the only element has the wrong type");
    rejects(bounded, "[[1]]", "array: an element that is an array");
    rejects(bounded, str("x"), "array: a string is not an array");
    ok(R"J({"type":"array","minItems":0,"maxItems":0})J", "[]", "array: minItems=maxItems=0 accepts an empty array");
    rejects(R"J({"type":"array","minItems":0,"maxItems":0})J", "[1]", "array: maxItems=0 rejects one element");
    ok(R"J({"type":"array"})J", R"J([1,"a",null,{},[]])J", "array: no items schema leaves elements unconstrained");

    const std::string matrix = R"J({"type":"array","items":{"type":"array","items":{"type":"boolean"}}})J";
    ok(matrix, "[[true],[false,true],[]]", "array: nested arrays");
    rejects(matrix, "[[true],[1]]", "array: a bad leaf in the second row");
    rejects(matrix, "[true]", "array: a row that is not an array");
}

// ---- G1: type unions, enum/const without type, the empty schema ------------------------------------------------------------------------
void typeAndEnumTests()
{
    for (const char* data : {"1", "1.5", "\"s\"", "true", "null", "[]", "{}", R"J({"a":[1]})J"}) {
        ok("{}", data, std::string("empty schema accepts ") + data);
    }
    const std::string anyEnum = R"J({"enum":["a",1,null,true,[1,2],{"k":"v"}]})J";
    for (const char* data : {"\"a\"", "1", "null", "true", "[1,2]", R"J({"k":"v"})J"}) ok(anyEnum, data, std::string("enum member ") + data);
    for (const char* data : {"\"b\"", "2", "false", "[2,1]", R"J({"k":"w"})J", "0", "[]", "{}", "[1]"}) rejects(anyEnum, data, std::string("enum non-member ") + data);

    rejects(R"J({"enum":[1]})J", "true", "enum: true is not 1");
    rejects(R"J({"enum":[true]})J", "1", "enum: 1 is not true");
    rejects(R"J({"enum":[0]})J", "false", "enum: false is not 0");
    rejects(R"J({"enum":[false]})J", "0", "enum: 0 is not false");
    rejects(R"J({"enum":[null]})J", "0", "enum: 0 is not null");
    rejects(R"J({"enum":[null]})J", str(""), "enum: an empty string is not null");
    rejects(R"J({"const":"1"})J", "1", "const: the string \"1\" is not the integer 1");

    const std::string constObject = R"J({"const":{"a":1,"b":[1,2],"c":{"x":null}}})J";
    ok(constObject, R"J({"a":1,"b":[1,2],"c":{"x":null}})J", "const object: identical");
    ok(constObject, R"J({"c":{"x":null},"b":[1,2],"a":1})J", "const object: member order is irrelevant");
    rejects(constObject, R"J({"a":1,"b":[2,1],"c":{"x":null}})J", "const object: array order matters");
    rejects(constObject, R"J({"a":1,"b":[1,2]})J", "const object: a missing member");
    rejects(constObject, R"J({"a":1,"b":[1,2],"c":{"x":null},"d":1})J", "const object: an extra member");
    rejects(constObject, R"J({"a":1,"b":[1,2],"c":{"x":0}})J", "const object: a different nested value");
    rejects(constObject, "[]", "const object: another kind");
    const std::string constArray = R"J({"const":[1,"a"]})J";
    ok(constArray, R"J([1,"a"])J", "const array: identical");
    rejects(constArray, R"J(["a",1])J", "const array: reordered");
    rejects(constArray, "[1]", "const array: shorter");
    ok(R"J({"const":null})J", "null", "const null");
    rejects(R"J({"const":null})J", "false", "const null versus false");
    rejects(R"J({"type":"string","const":1})J", "1", "const and type are independent: the type rejects");
    rejects(R"J({"type":"string","const":1})J", str("1"), "const and type are independent: the const rejects");
    ok(R"J({"const":"manifest-task-verification.v1"})J", str("manifest-task-verification.v1"), "const without a type");

    const std::string union3 = R"J({"type":["string","null","integer"]})J";
    ok(union3, str("x"), "union: string");
    ok(union3, "null", "union: null");
    ok(union3, "5", "union: integer");
    rejects(union3, "true", "union: boolean");
    rejects(union3, "1.5", "union: floating-point");
    rejects(union3, "[]", "union: array");
    rejects(union3, "{}", "union: object");
    ok(R"J({"type":["object","array"]})J", "[]", "union: object|array accepts an array");
    rejects(R"J({"type":"boolean"})J", "0", "boolean is not an integer");
    rejects(R"J({"type":"integer"})J", "true", "an integer type rejects true");
    rejects(R"J({"type":"null"})J", "0", "null type rejects 0");
}

// ---- G2: Unicode code points ---------------------------------------------------------------------------------------------------------
std::string lengthSchema(int minLength, int maxLength)
{
    return R"J({"type":"string","minLength":)J" + std::to_string(minLength) + R"J(,"maxLength":)J" + std::to_string(maxLength) + "}";
}

void unicodeTests()
{
    ok(lengthSchema(3, 3), str("abc"), "length: ASCII exactly 3");
    rejects(lengthSchema(4, 9), str("abc"), "length: ASCII below min");
    rejects(lengthSchema(0, 2), str("abc"), "length: ASCII above max");

    ok(lengthSchema(3, 3), str(kCyr3), "length: Cyrillic is 3 code points although 6 bytes");
    rejects(lengthSchema(4, 9), str(kCyr3), "length: Cyrillic below min 4");
    rejects(lengthSchema(0, 2), str(kCyr3), "length: Cyrillic above max 2");
    ok(lengthSchema(1, 1), str(kEAcute), "length: U+00E9 is one code point");
    rejects(lengthSchema(2, 2), str(kEAcute), "length: U+00E9 is not two");
    ok(lengthSchema(1, 1), str(kEmoji), "length: an emoji is one code point (not 4 bytes, not 2 UTF-16 units)");
    ok(lengthSchema(1, 1), str(kBs + "ud83d" + kBs + "ude00"), "length: an escaped surrogate pair is one code point");
    ok(lengthSchema(4, 4), str(repeat(kEmoji, 4)), "length: four emoji are four code points");
    rejects(lengthSchema(0, 3), str(repeat(kEmoji, 4)), "length: four emoji exceed max 3");
    ok(lengthSchema(2, 2), str(kCombining), "length: a combining sequence is NOT normalised (two code points)");
    rejects(lengthSchema(1, 1), str(kCombining), "length: a combining sequence is not one");
    ok(lengthSchema(1, 1), str(kBs + "u0000"), "length: an escaped NUL is an ordinary code point");
    ok(lengthSchema(3, 3), str("a" + kBs + "u0000" + "b"), "length: an embedded escaped NUL counts");
    ok(lengthSchema(1, 1), str(kBs + "u00e9"), "length: an escaped U+00E9 is one code point");
    ok(lengthSchema(0, 0), str(""), "length: the empty string at max 0");
    rejects(lengthSchema(1, 5), str(""), "length: the empty string below min 1");

    // Malformed UTF-8 and lone surrogates are errors of the arguments input, also inside keys.
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"lone lead byte", "\xC3\x28"}, {"0xFF", "\xFF"}, {"overlong NUL", "\xC0\x80"}, {"encoded surrogate", "\xED\xA0\x80"},
        {"truncated sequence", "\xE2\x82"}, {"stray continuation", "\x80"}};
    for (const auto& item : bad) {
        expect("{}", "{\"a\":\"" + item.second + "\"}", kBadJson, "malformed UTF-8 in a value: " + item.first);
        expect("{}", "{\"" + item.second + "\":1}", kBadJson, "malformed UTF-8 in a key: " + item.first);
        schemaCode("{\"const\":\"" + item.second + "\"}", kInvalid, "malformed UTF-8 in a schema value: " + item.first);
        schemaCode("{\"properties\":{\"" + item.second + "\":{}}}", kInvalid, "malformed UTF-8 in a schema key: " + item.first);
    }
    expect("{}", str(kBs + "ud800"), kBadJson, "a lone high surrogate escape");
    expect("{}", str(kBs + "udc00"), kBadJson, "a lone low surrogate escape");
}

// ---- G2: integers ---------------------------------------------------------------------------------------------------------------------
void integerTests()
{
    const std::string integerType = R"J({"type":"integer"})J";
    for (const char* data : {"0", "-1", "1", "-9223372036854775808", "9223372036854775807", "9223372036854775808", "18446744073709551615",
                             "9007199254740991", "9007199254740992", "9007199254740993"}) {
        ok(integerType, data, std::string("integer accepts ") + data);
    }
    for (const char* data : {"1.0", "1e0", "1E0", "0.0", "1.5", "-1.0", "1e2", "18446744073709551616", "-9223372036854775809", "123456789012345678901234567890"}) {
        rejects(integerType, data, std::string("integer rejects floating-point/overflowing ") + data);
    }
    for (const char* data : {"\"1\"", "true", "false", "null", "[]", "{}", "[1]"}) rejects(integerType, data, std::string("integer rejects ") + data);

    // Exact bounds around 2^53: a comparison through double would get these wrong.
    const std::string minAbove = R"J({"type":"integer","minimum":9007199254740993})J";
    rejects(minAbove, "9007199254740992", "minimum 2^53+1 rejects 2^53");
    ok(minAbove, "9007199254740993", "minimum 2^53+1 accepts 2^53+1");
    ok(minAbove, "9007199254740994", "minimum 2^53+1 accepts 2^53+2");
    const std::string maxBelow = R"J({"type":"integer","maximum":9007199254740992})J";
    ok(maxBelow, "9007199254740992", "maximum 2^53 accepts 2^53");
    rejects(maxBelow, "9007199254740993", "maximum 2^53 rejects 2^53+1");

    // Signed/unsigned comparison without overflow.
    const std::string minUnsigned = R"J({"type":"integer","minimum":9223372036854775808})J";
    rejects(minUnsigned, "9223372036854775807", "minimum 2^63 rejects INT64_MAX");
    ok(minUnsigned, "9223372036854775808", "minimum 2^63 accepts 2^63");
    rejects(minUnsigned, "-1", "minimum 2^63 rejects -1");
    rejects(minUnsigned, "-9223372036854775808", "minimum 2^63 rejects INT64_MIN");
    const std::string maxSigned = R"J({"type":"integer","maximum":9223372036854775807})J";
    ok(maxSigned, "9223372036854775807", "maximum INT64_MAX accepts INT64_MAX");
    rejects(maxSigned, "9223372036854775808", "maximum INT64_MAX rejects 2^63");
    ok(maxSigned, "-9223372036854775808", "maximum INT64_MAX accepts INT64_MIN");
    const std::string fullRange = R"J({"type":"integer","minimum":-9223372036854775808,"maximum":18446744073709551615})J";
    ok(fullRange, "-9223372036854775808", "full range accepts INT64_MIN");
    ok(fullRange, "18446744073709551615", "full range accepts UINT64_MAX");
    ok(fullRange, "0", "full range accepts 0");
    rejects(fullRange, "-9223372036854775809", "full range rejects below INT64_MIN (floating-point)");
    rejects(fullRange, "18446744073709551616", "full range rejects above UINT64_MAX (floating-point)");
    const std::string negativeRange = R"J({"type":"integer","minimum":-5,"maximum":-3})J";
    ok(negativeRange, "-4", "negative range: inside");
    ok(negativeRange, "-5", "negative range: lower edge");
    ok(negativeRange, "-3", "negative range: upper edge");
    rejects(negativeRange, "-6", "negative range: below");
    rejects(negativeRange, "-2", "negative range: above");
    rejects(negativeRange, "0", "negative range: zero");
    const std::string nullableMin = R"J({"type":["integer","null"],"minimum":1})J";
    ok(nullableMin, "null", "nullable integer: null ignores the minimum");
    ok(nullableMin, "1", "nullable integer: the minimum");
    rejects(nullableMin, "0", "nullable integer: below the minimum");
    rejects(nullableMin, "1.0", "nullable integer: a floating-point value");
    ok(R"J({"const":9223372036854775807})J", "9223372036854775807", "const INT64_MAX");
    rejects(R"J({"const":9007199254740993})J", "9007199254740992", "const 2^53+1 versus 2^53");
    ok(R"J({"const":18446744073709551615})J", "18446744073709551615", "const UINT64_MAX");
    ok(R"J({"enum":[-9223372036854775808,0]})J", "-9223372036854775808", "enum INT64_MIN");
    rejects(R"J({"const":1})J", "1.0", "a floating-point 1.0 is not the integer 1");
    rejects(R"J({"enum":[1]})J", "1e0", "a floating-point 1e0 is not the integer 1");

    // Floating-point schema values in const/enum, floating-point or non-numeric bounds.
    schemaCode(R"J({"const":1.5})J", kUnsupported, "const with a fraction is unsupported");
    schemaCode(R"J({"enum":[1,2.0]})J", kUnsupported, "enum with 2.0 is unsupported");
    schemaCode(R"J({"const":{"a":[1e2]}})J", kUnsupported, "a floating-point value deep inside const is unsupported");
    schemaCode(R"J({"const":18446744073709551616})J", kUnsupported, "const beyond 64 bits is unsupported");
    schemaCode(R"J({"minimum":1.5})J", kUnsupported, "fractional minimum is unsupported");
    schemaCode(R"J({"maximum":1.0})J", kUnsupported, "1.0 maximum is unsupported");
    schemaCode(R"J({"minimum":1e2})J", kUnsupported, "exponent minimum is unsupported");
    schemaCode(R"J({"maximum":18446744073709551616})J", kUnsupported, "maximum beyond 64 bits is unsupported");
    schemaCode(R"J({"minimum":"1"})J", kInvalid, "string minimum is invalid");
    schemaCode(R"J({"minimum":null})J", kInvalid, "null minimum is invalid");
    schemaCode(R"J({"maximum":true})J", kInvalid, "boolean maximum is invalid");
    schemaCode(R"J({"minimum":5,"maximum":4})J", kInvalid, "inverted minimum/maximum is invalid");
    schemaCode(R"J({"minimum":9223372036854775808,"maximum":-1})J", kInvalid, "inverted unsigned/negative pair is invalid");
    schemaCode(R"J({"minimum":5,"maximum":5})J", "", "minimum equal to maximum is valid");
    schemaCode(R"J({"minItems":-1})J", kInvalid, "negative minItems is invalid");
    schemaCode(R"J({"minItems":1.0})J", kInvalid, "minItems 1.0 is invalid");
    schemaCode(R"J({"maxItems":"3"})J", kInvalid, "string maxItems is invalid");
    schemaCode(R"J({"minLength":1.5})J", kInvalid, "fractional minLength is invalid");
    schemaCode(R"J({"maxLength":-2})J", kInvalid, "negative maxLength is invalid");
    schemaCode(R"J({"minLength":18446744073709551616})J", kInvalid, "minLength beyond 64 bits is invalid");
    schemaCode(R"J({"minItems":2,"maxItems":1})J", kInvalid, "inverted item bounds are invalid");
    schemaCode(R"J({"minLength":3,"maxLength":2})J", kInvalid, "inverted length bounds are invalid");
    schemaCode(R"J({"minLength":0,"maxLength":0,"minItems":0,"maxItems":0})J", "", "zero bounds are valid");
    schemaCode(R"J({"maxLength":18446744073709551615})J", "", "UINT64_MAX maxLength is valid");
}

// ---- R1: a floating-point literal never passes a numeric bound ------------------------------------------------------------------------
void floatBoundTests()
{
    // every spelling that the parser classifies as floating-point (fraction, exponent, beyond 64 bits, tiny exponent)
    const std::vector<std::string> floats = {"2.5", "7.5", "6.0", "5.0", "1e1", "1E1", "6e0", "7.25e0", "18446744073709551616", "-9223372036854775809",
                                             "123456789012345678901234567890", "1e-5", "1e-400", "0.0", "-0.5"};
    const std::vector<std::pair<std::string, std::string>> bounded = {
        {"minimum only", R"J({"minimum":5})J"},
        {"maximum only", R"J({"maximum":10})J"},
        {"both", R"J({"minimum":5,"maximum":10})J"},
        {"integer type with both", R"J({"type":"integer","minimum":5,"maximum":10})J"},
        {"union type with a bound", R"J({"type":["integer","null"],"minimum":0})J"},
        {"zero bounds", R"J({"minimum":0,"maximum":0})J"}};
    for (const auto& schema : bounded) {
        for (const std::string& value : floats) rejects(schema.second, value, "float " + value + " refused at the root: " + schema.first);
    }
    // a value that mathematically lies inside the bounds is refused too (an unsupported numeric form, not a comparison)
    rejects(R"J({"minimum":5,"maximum":10})J", "7.5", "inside the bounds, still refused");
    rejects(R"J({"minimum":5,"maximum":10})J", "7.0", "7.0 inside the bounds, still refused");
    rejects(R"J({"minimum":5,"maximum":10})J", "7e0", "7e0 inside the bounds, still refused");
    // the integer neighbours are still compared exactly
    ok(R"J({"minimum":5,"maximum":10})J", "7", "control: 7 inside");
    rejects(R"J({"minimum":5,"maximum":10})J", "4", "control: 4 below");
    rejects(R"J({"minimum":5,"maximum":10})J", "11", "control: 11 above");

    // nested: a property and array items
    const std::string nested =
        R"J({"type":"object","properties":{"n":{"minimum":1},"list":{"type":"array","items":{"maximum":9}},"deep":{"type":"object","properties":{"v":{"minimum":0,"maximum":100}}}}})J";
    ok(nested, R"J({"n":3,"list":[1,2,9],"deep":{"v":50}})J", "nested: integers pass");
    rejects(nested, R"J({"n":3.5})J", "nested: a float property with a minimum");
    rejects(nested, R"J({"list":[1,2.5]})J", "nested: a float in the LAST item with a maximum");
    rejects(nested, R"J({"list":[1e0]})J", "nested: an exponent item with a maximum");
    rejects(nested, R"J({"deep":{"v":50.0}})J", "nested: 50.0 two levels down");
    ok(nested, R"J({"unknown":2.5})J", "nested: a float under an unlisted (extra) property has no bound");
    ok(nested, R"J({"n":3,"extra":[1.5,2.5]})J", "nested: floats in an unconstrained extra property");

    // controls that keep the contract: no bound -> a valid float is acceptable; no coercion of non-numbers
    for (const std::string& value : floats) {
        ok("{}", value, "control: the empty schema accepts " + value);
        ok(R"J({"minLength":3,"minItems":2})J", value, "control: non-numeric constraints do not touch " + value);
        rejects(R"J({"type":"integer"})J", value, "control: type integer still refuses " + value);
    }
    const std::string stringBound = R"J({"minimum":5,"maximum":10})J";
    ok(stringBound, str("x"), "control: a string with only numeric bounds and no type is not forced to integer");
    ok(stringBound, "true", "control: true is not forced to integer");
    ok(stringBound, "null", "control: null is not forced to integer");
    ok(stringBound, "[]", "control: an array is not forced to integer");
    ok(stringBound, "{}", "control: an object is not forced to integer");
    rejects(R"J({"type":"string","minimum":5})J", "2.5", "control: the forbidding type still rejects a float");
    rejects(R"J({"type":"string","minimum":5})J", "7", "control: the forbidding type still rejects an integer");
    rejects(R"J({"const":"x","minimum":5})J", "2.5", "control: a float is rejected by the bound and by the const");
    rejects(R"J({"enum":["a"],"maximum":5})J", "2.5", "control: a float is rejected by the enum too");

    // "-0" and "0" are the same integer
    ok(R"J({"type":"integer"})J", "-0", "-0 is an integer");
    ok(R"J({"type":"integer","minimum":0,"maximum":0})J", "-0", "-0 satisfies minimum 0 and maximum 0");
    ok(R"J({"type":"integer","minimum":0,"maximum":0})J", "0", "0 satisfies minimum 0 and maximum 0");
    ok(R"J({"const":0})J", "-0", "const 0 equals -0");
    ok(R"J({"const":-0})J", "0", "const -0 equals 0");
    ok(R"J({"enum":[5,0]})J", "-0", "enum [5,0] contains -0");
    ok(R"J({"minimum":-0})J", "0", "minimum -0 is the integer 0");
    rejects(R"J({"type":"integer","minimum":1})J", "-0", "-0 is below minimum 1");
    rejects(R"J({"type":"integer","maximum":-1})J", "-0", "-0 is above maximum -1");
    rejects(R"J({"type":"integer"})J", "-0.0", "-0.0 is floating-point");
    rejects(R"J({"type":"integer"})J", "0e0", "0e0 is floating-point");

    // unreadable / non-finite literals stay JSON errors, schema defects keep their priority
    expect("{}", "1e999", kBadJson, "1e999 is not a readable number");
    expect("{}", "-1e999", kBadJson, "-1e999 is not a readable number");
    expect(R"J({"minimum":5})J", "1e999", kBadJson, "1e999 against a bound is invalid JSON, not a mismatch");
    expect(R"J({"minimum":1.5})J", "7", kUnsupported, "a floating schema bound is still unsupported");
    expect(R"J({"minimum":5,"maximum":1})J", "2.5", kInvalid, "an inverted pair is still a schema defect before matching");
    expect(R"J({"type":"number","minimum":5})J", "2.5", kUnsupported, "type number is still unsupported");
}

// ---- G3: schema errors, unsupported forms, duplicates, ordering -----------------------------------------------------------------------
void schemaErrorTests()
{
    // invalid JSON / invalid forms
    for (const char* text : {"", " ", "{", "}", "not json", "{\"type\":\"object\"", "{\"type\":}", "[]", "5", "\"str\"", "null", "{} {}", "{}x", "{}\n{}",
                             "{'type':'object'}", "{\"type\":\"object\",}", "01", "{\"a\":NaN}", "{\"a\":1e999}"}) {
        schemaCode(text, kInvalid, std::string("schema is not a valid schema document: '") + text + "'");
    }
    schemaCode(std::string("\xEF\xBB\xBF") + "{}", kInvalid, "schema with a byte-order mark");
    schemaCode(R"J({"type":"object","type":"string"})J", kInvalid, "duplicate key in the schema root");
    schemaCode(R"J({"properties":{"a":{},"a":{}}})J", kInvalid, "duplicate property name in the schema");
    schemaCode(R"J({"enum":[{"k":1,"k":2}]})J", kInvalid, "duplicate key inside an enum value");
    schemaCode(R"J({"properties":{"a":{"description":"x","description":"y"}}})J", kInvalid, "duplicate key in a nested schema");
    schemaCode(R"J({"properties":{"a":{"type":"string"},"b":{"type":"string"}},"x":{"k":1},"y":{"k":2}})J", kUnsupported,
        "the same key in different objects is not a duplicate (and the unknown keywords are unsupported)");
    schemaCode(R"J({"type":5})J", kInvalid, "type that is a number");
    schemaCode(R"J({"type":[1]})J", kInvalid, "type array with a number");
    schemaCode(R"J({"type":[]})J", kInvalid, "empty type array");
    schemaCode(R"J({"type":["string","string"]})J", kInvalid, "repeated type name");
    schemaCode(R"J({"type":"string","enum":[]})J", kInvalid, "empty enum");
    schemaCode(R"J({"enum":"a"})J", kInvalid, "enum that is not an array");
    schemaCode(R"J({"required":"a"})J", kInvalid, "required that is not an array");
    schemaCode(R"J({"required":[1]})J", kInvalid, "required with a number");
    schemaCode(R"J({"required":["a","a"]})J", kInvalid, "repeated required name");
    schemaCode(R"J({"properties":[]})J", kInvalid, "properties that is not an object");
    schemaCode(R"J({"properties":{"a":5}})J", kInvalid, "property schema that is a number");
    schemaCode(R"J({"properties":{"a":"x"}})J", kInvalid, "property schema that is a string");
    schemaCode(R"J({"properties":{"a":null}})J", kInvalid, "property schema that is null");
    schemaCode(R"J({"additionalProperties":"no"})J", kInvalid, "additionalProperties that is a string");
    schemaCode(R"J({"additionalProperties":null})J", kInvalid, "additionalProperties that is null");
    schemaCode(R"J({"items":5})J", kInvalid, "items that is a number");
    schemaCode(R"J({"description":5})J", kInvalid, "description that is a number");
    schemaCode(R"J({"title":[]})J", kInvalid, "title that is an array");
    schemaCode(R"J({"$comment":{}})J", kInvalid, "$comment that is an object");
    schemaCode(R"J({"description":"d","title":"t","$comment":"c","type":"object"})J", "", "the three metadata strings are accepted");

    // supported but unusual: valid
    schemaCode("{}", "", "the empty schema");
    schemaCode(R"J({"enum":[1,1,1]})J", "", "repeated enum values are allowed");
    schemaCode(R"J({"type":["object","null"],"additionalProperties":true})J", "", "nullable object with additionalProperties=true");

    // explicitly unsupported keywords/forms, also inside branches no argument would touch
    const std::vector<std::string> unsupported = {
        R"J({"type":"number"})J", R"J({"type":"foo"})J", R"J({"type":["integer","number"]})J", R"J({"pattern":"^a"})J", R"J({"format":"uri"})J",
        R"J({"$ref":"#/x"})J", R"J({"$defs":{}})J", R"J({"allOf":[]})J", R"J({"anyOf":[{}]})J", R"J({"oneOf":[{}]})J", R"J({"if":{},"then":{}})J",
        R"J({"else":{}})J", R"J({"not":{}})J", R"J({"additionalProperties":{"type":"string"}})J", R"J({"items":true})J", R"J({"items":[{}]})J",
        R"J({"prefixItems":[{}]})J", R"J({"properties":{"a":true}})J", R"J({"properties":{"a":false}})J", R"J({"$schema":"x"})J", R"J({"default":1})J",
        R"J({"examples":[1]})J", R"J({"uniqueItems":true})J", R"J({"minProperties":1})J", R"J({"multipleOf":2})J", R"J({"exclusiveMinimum":0})J",
        "true", "false"};
    for (const std::string& text : unsupported) schemaCode(text, kUnsupported, "unsupported: " + text);
    schemaCode(R"J({"type":"object","properties":{"used":{"type":"string"},"unused":{"type":"array","items":{"type":"object","properties":{"deep":{"pattern":"^a"}}}}}})J",
        kUnsupported, "unsupported keyword deep inside an unused property");
    schemaCode(R"J({"type":["object","null"],"properties":{"x":{"items":[{}]}}})J", kUnsupported, "tuple items inside a nullable object property");
    ok(R"J({"type":"object","properties":{"used":{"type":"string"}}})J", R"J({"used":"x"})J", "control: the same shape without the unsupported branch");
    expect(R"J({"type":"object","properties":{"used":{"type":"string"},"unused":{"$ref":"#/x"}}})J", R"J({"used":"x"})J", kUnsupported,
        "unsupported branch no argument touches still makes validateToolArguments fail");

    // ordering: any invalid wins over any unsupported, independent of key order, level or container order
    schemaCode(R"J({"type":5,"pattern":"x"})J", kInvalid, "order: invalid then unsupported in one node");
    schemaCode(R"J({"pattern":"x","type":5})J", kInvalid, "order: unsupported then invalid in one node");
    schemaCode(R"J({"properties":{"a":{"pattern":"x"},"b":{"type":5}}})J", kInvalid, "order: unsupported sibling before an invalid one");
    schemaCode(R"J({"properties":{"b":{"type":5},"a":{"pattern":"x"}}})J", kInvalid, "order: invalid sibling before an unsupported one");
    schemaCode(R"J({"type":"number","properties":{"a":{"required":"no"}}})J", kInvalid, "order: unsupported type then a deep invalid form");
    schemaCode(R"J({"properties":{"a":{"required":"no"}},"type":"number"})J", kInvalid, "order: a deep invalid form then an unsupported type");
    schemaCode(R"J({"type":"number","minItems":3,"maxItems":1})J", kInvalid, "order: an inverted pair beats an unsupported type");

    // the schema outcome wins over the arguments
    expect(R"J({"type":5})J", "{ not json", kInvalid, "an invalid schema wins over broken arguments");
    expect(R"J({"pattern":"x"})J", "{ not json", kUnsupported, "an unsupported schema wins over broken arguments");
    expect("{ not json", "{ not json", kInvalid, "a broken schema wins over broken arguments");
    expect(R"J({"type":"string"})J", "{ not json", kBadJson, "a valid schema with broken arguments");
}

// ---- G3: arguments errors ------------------------------------------------------------------------------------------------------------
void argumentErrorTests()
{
    for (const char* text : {"", " ", "{", "}", "{\"a\":", "{\"a\":1", "[1,", "not json", "{} {}", "{}x", "{}\n[]", "{\"a\":1}{\"a\":1}", "1 2", "{'a':1}",
                             "[1,]", "{\"a\":1,}", "01", "+1", ".5", "1.", "-", "1e", "0x10", "NaN", "Infinity", "-Infinity", "1e999", "-1e999", "/*c*/{}",
                             "{} //c", "\"a\nb\"", "\"a\tb\"", "tru", "nul", "{\"a\" 1}", "{a:1}"}) {
        expect("{}", text, kBadJson, std::string("arguments are not a single valid JSON document: '") + text + "'");
    }
    expect("{}", std::string("\xEF\xBB\xBF") + "{}", kBadJson, "arguments with a byte-order mark");
    expect("{}", "  {\"a\":1}\n\t ", "", "surrounding whitespace is fine");

    expect("{}", R"J({"a":1,"a":2})J", kBadJson, "duplicate key at the root");
    expect("{}", R"J({"o":{"k":1,"k":1}})J", kBadJson, "duplicate key in a nested object");
    expect("{}", R"J([{"k":1},{"k":2,"k":3}])J", kBadJson, "duplicate key in an array element");
    expect("{}", R"J({"a":1,"b":{"a":2},"c":[{"a":3}]})J", "", "the same key in different objects is not a duplicate");
    expect("{}", R"J({"a":1,"A":2})J", "", "keys differing in case are not duplicates");
    expect("{}", "{\"a\":1,\"" + kBs + "u0061\":2}", kBadJson, "a key and its escaped spelling are the same key");

    const std::string objectSchema = R"J({"type":"object"})J";
    rejects(objectSchema, "[]", "valid JSON of the wrong kind is a mismatch, not invalid JSON");
    rejects(objectSchema, "5", "a number for an object schema");
    rejects(objectSchema, str("x"), "a string for an object schema");
}

// ---- G3: closed fixed texts, no secret in any message ---------------------------------------------------------------------------------
void secretTests()
{
    const std::string secret = "CANARY-SECRET-7Q9";
    struct Case {
        std::string schema;
        std::string arguments;
        std::string code;
    };
    const std::vector<Case> cases = {
        {"{\"type\":5,\"" + secret + "\":\"" + secret + "\"}", "{}", kInvalid},
        {"{\"properties\":{\"" + secret + "\":{\"pattern\":\"" + secret + "\"}}}", "{}", kUnsupported},
        {"{\"type\":\"object\"}", "{\"" + secret + "\":", kBadJson},
        {"{\"type\":\"object\",\"properties\":{\"" + secret + "\":{\"type\":\"integer\"}},\"required\":[\"" + secret + "\"]}",
            "{\"" + secret + "\":\"" + secret + "\"}", kMismatch},
        {"{\"type\":\"object\"}", repeat("[", 65) + "\"" + secret + "\"" + repeat("]", 65), kLimit},
        {"{\"" + secret + "\":1,\"" + secret + "\":2}", "{}", kInvalid},
        {"{}", "{\"" + secret + "\":1,\"" + secret + "\":2}", kBadJson},
    };
    for (const Case& item : cases) {
        const auto result = validateToolArguments(item.schema, item.arguments);
        check(codeOf(result) == item.code, "secret case reports " + item.code + " (got '" + codeOf(result) + "')");
        check(messageOf(result).find(secret) == std::string::npos, "secret case " + item.code + ": the message has no input text");
        check(codeOf(result).find(secret) == std::string::npos, "secret case " + item.code + ": the code has no input text");
    }
    // The text of one code is the same for every input that produces it.
    const auto a = validateToolArguments("{\"type\":5}", "{}");
    const auto b = validateToolArguments("{\"" + secret + "\":", "{}");
    check(codeOf(a) == kInvalid && codeOf(b) == kInvalid && messageOf(a) == messageOf(b) && !messageOf(a).empty(), "one fixed message per schema_invalid code");
    const auto c = validateToolArguments("{}", "{\"a\":");
    const auto d = validateToolArguments("{}", "{\"" + secret + "\":1,\"" + secret + "\":2}");
    check(codeOf(c) == kBadJson && messageOf(c) == messageOf(d) && !messageOf(c).empty(), "one fixed message per arguments_invalid_json code");
    const auto e = validateToolArguments(R"J({"type":"string"})J", "1");
    const auto f = validateToolArguments(R"J({"const":"x"})J", str(secret));
    check(codeOf(e) == kMismatch && messageOf(e) == messageOf(f), "one fixed message per mismatch code");
}

// ---- G4: limits ----------------------------------------------------------------------------------------------------------------------
std::string nestedArrays(std::size_t depth, const std::string& leaf) { return repeat("[", depth) + leaf + repeat("]", depth); }

std::string zerosArray(std::size_t count)
{
    std::string text = "[";
    for (std::size_t index = 0; index < count; ++index) {
        if (index != 0) text += ",";
        text += "0";
    }
    return text + "]";
}

void limitTests()
{
    // bytes: the limit is inclusive and refers to the complete text
    const std::string schemaBase = R"J({"type":"string"})J";
    check(providers::kToolArgumentSchemaMaxBytes == 262144 && providers::kToolArgumentsMaxBytes == 8388608 && providers::kToolArgumentMaxDepth == 64
              && providers::kToolArgumentSchemaMaxNodes == 16384 && providers::kToolArgumentDataMaxNodes == 65536,
        "the documented limits");
    schemaCode(padTo(schemaBase, 262144), "", "schema of exactly 256 KiB");
    schemaCode(padTo(schemaBase, 262145), kLimit, "schema of 256 KiB + 1 byte");
    ok("{}", padTo("{}", 8388608), "arguments of exactly 8 MiB");
    expect("{}", padTo("{}", 8388609), kLimit, "arguments of 8 MiB + 1 byte");
    expect(padTo(schemaBase, 262145), padTo("{}", 8388609), kLimit, "the schema limit is reported first");

    // depth: the root has depth 1, a scalar root too
    schemaCode("{\"const\":" + nestedArrays(62, "0") + "}", "", "schema depth exactly 64");
    schemaCode("{\"const\":" + nestedArrays(63, "0") + "}", kLimit, "schema depth 65");
    ok("{}", nestedArrays(63, "0"), "arguments depth exactly 64 (scalar leaf)");
    expect("{}", nestedArrays(64, "0"), kLimit, "arguments depth 65 (scalar leaf)");
    ok("{}", nestedArrays(64, ""), "arguments depth exactly 64 (empty innermost array)");
    expect("{}", nestedArrays(65, ""), kLimit, "arguments depth 65 (empty innermost array)");
    {
        std::string open;
        std::string close;
        for (int level = 0; level < 63; ++level) {
            open += "{\"a\":";
            close += "}";
        }
        ok("{}", open + "0" + close, "arguments: 63 nested objects with a scalar are depth 64");
        expect("{}", "{\"a\":" + open + "0" + close + "}", kLimit, "arguments: 64 nested objects with a scalar are depth 65");
    }
    expect("{}", "1", "", "a scalar root is depth 1");

    // nodes: every value counts, keys do not
    schemaCode("{\"enum\":" + zerosArray(16382) + "}", "", "schema of exactly 16384 nodes");
    schemaCode("{\"enum\":" + zerosArray(16383) + "}", kLimit, "schema of 16385 nodes");
    ok("{}", zerosArray(65535), "arguments of exactly 65536 nodes");
    expect("{}", zerosArray(65536), kLimit, "arguments of 65537 nodes");
    {
        std::string members = "{";
        for (int index = 0; index < 65535; ++index) {
            if (index != 0) members += ",";
            members += "\"k" + std::to_string(index) + "\":0";
        }
        members += "}";
        ok("{}", members, "an object of 65535 members is 65536 nodes (keys are not nodes)");
        expect("{}", "[" + members + ",0]", kLimit, "the same object inside an array plus one scalar is over the node budget");
    }

    // the limit is enforced while parsing, so the first defect in document order wins
    expect("{}", nestedArrays(64, "0") + " !!!", kLimit, "depth limit before a later syntax error");
    expect("{}", "!" + nestedArrays(64, "0"), kBadJson, "a syntax error before the depth limit");
    schemaCode("{\"const\":" + nestedArrays(63, "0") + "} !!!", kLimit, "schema depth limit before a later syntax error");
    expect("{}", zerosArray(65536) + "x", kLimit, "node limit before a later syntax error");
    expect("{}", "{\"a\":1,\"a\":2," + repeat("[", 80), kBadJson, "a duplicate key before a later depth overflow");
}

// ---- G5: the REAL product schemas ------------------------------------------------------------------------------------------------------
void expectSupported(const application::AgentToolDefinition& definition, const std::string& label)
{
    const auto result = checkToolArgumentSchema(definition.inputSchemaJson);
    check(result.success(), label + ": the real schema is supported (code '" + codeOf(result) + "')");
}

const std::string kTaskVerificationPayload =
    R"J({"schemaVersion":"manifest-task-verification.v1","summary":"s","criterionEvidence":[{"requirementId":"r1","inspectedPath":"a/b.txt","observation":"o","status":"passed"}]})J";
const std::string kProposeChange =
    R"J({"change_id":"c1","operation":"create","relative_path":"src/a.cpp","source_path":null,"proposed_content":"text"})J";
const std::string kProposePayload = R"J({"schemaVersion":"proposal-submission.v2","summary":"s","changes":[)J" + kProposeChange + "]}";

const std::string kRequirement =
    R"J({"id":"q1","description":"d","requiredOutputs":["a.txt"],"verificationKind":"inspect_paths","verificationProfileId":null,"verificationBuildProfileId":null,"verificationTargetId":null,"verificationArguments":[],"required":true,"verificationBootstrapPending":false})J";
const std::string kContract = R"J({"schemaVersion":"execution-acceptance.v1","requirements":[)J" + kRequirement + "]}";
const std::string kLegacyTask =
    R"J({"id":"t1","objective":"o","role":"r","dependencies":[],"ownedPaths":["a.txt"],"plannedCreatePaths":[],"requiredReadPaths":[],"referencePaths":[],"excludedPaths":[],"deferredPaths":[],"acceptanceCriteria":["c"],"acceptanceContract":)J"
    + kContract + R"J(,"contextReferences":[],"requestedCapability":"propose"})J";
const std::string kLegacyManifest =
    R"J({"schemaVersion":"execution-manifest.v1","tasks":[)J" + kLegacyTask
    + R"J(],"requestedMaxParallelism":2,"requestedTokenBudget":null,"requestedCostMicros":null,"bootstrapDeclaration":null})J";
const std::string kDraftTask =
    R"J({"id":"t1","objective":"o","role":"r","dependencies":[],"writePaths":["a.txt"],"baselineRequiredReadPaths":[],"proposedDependencyReadPaths":[],"referencePaths":[],"excludedPaths":[],"deferredPaths":[],"acceptanceCriteria":["c"],"acceptanceContract":)J"
    + kContract + R"J(,"contextReferences":[],"requestedCapability":"propose"})J";
const std::string kDraftPayload =
    R"J({"schemaVersion":"execution-manifest-draft.v1","coordinationTasks":[],"workTasks":[)J" + kDraftTask
    + R"J(],"requestedMaxParallelism":2,"requestedTokenBudget":null,"requestedCostMicros":null,"bootstrapDeclaration":null})J";

void registryTests()
{
    auto registry = application::ToolRegistry::createDefaultReadOnly();
    check(registry.success(), "the default read-only registry builds");
    if (!registry.success()) return;
    const auto& definitions = registry.value().definitions();
    check(definitions.size() == 6, "the default registry has six tools");
    for (const auto& definition : definitions) expectSupported(definition, definition.name);

    const auto schemaOf = [&](const std::string& name) {
        const auto found = registry.value().find(name);
        check(found.has_value(), "registry tool " + name);
        return found ? found->inputSchemaJson : std::string {};
    };
    for (const char* name : {"workspace_list_directory", "workspace_read_file", "workspace_hash_file", "workspace_stat_path"}) {
        const std::string schema = schemaOf(name);
        ok(schema, R"J({"path":"docs/a.txt"})J", std::string(name) + ": valid path");
        ok(schema, R"J({"path":""})J", std::string(name) + ": an empty path is schema-valid (the tool rejects it, not the schema)");
        rejects(schema, "{}", std::string(name) + ": missing path");
        rejects(schema, R"J({"path":1})J", std::string(name) + ": path of the wrong type");
        rejects(schema, R"J({"path":null})J", std::string(name) + ": null path");
        rejects(schema, R"J({"path":"a","x":1})J", std::string(name) + ": an extra field");
    }
    const std::string search = schemaOf("workspace_search_text");
    ok(search, R"J({"path":".","query":"needle"})J", "search_text: valid");
    rejects(search, R"J({"path":"."})J", "search_text: missing query");
    rejects(search, R"J({"path":".","query":5})J", "search_text: query of the wrong type");
    rejects(search, R"J({"path":".","query":"q","glob":"*"})J", "search_text: an extra field");
    const std::string find = schemaOf("workspace_find_files");
    ok(find, R"J({"path":".","glob":"**/*.qml"})J", "find_files: valid");
    rejects(find, R"J({"glob":"*"})J", "find_files: missing path");
    rejects(find, R"J({"path":".","glob":["*"]})J", "find_files: glob of the wrong type");
}

void proposeTests()
{
    const auto definition = application::proposeChangeSetToolDefinition();
    expectSupported(definition, "propose_change_set");
    const std::string& schema = definition.inputSchemaJson;
    ok(schema, kProposePayload, "propose: a valid create");
    ok(schema, R"J({"schemaVersion":"proposal-submission.v2","summary":"s","changes":[]})J", "propose: an empty changes array");
    ok(schema, R"J({"schemaVersion":"proposal-submission.v2","summary":"s","changes":[{"change_id":"c2","operation":"rename","relative_path":"b.txt","source_path":"a.txt","proposed_content":null}]})J",
        "propose: a rename with a source path and null content");
    ok(schema, R"J({"schemaVersion":"proposal-submission.v2","summary":"s","changes":[{"change_id":"c2","operation":"modify","relative_path":"b.txt","source_path":null,"proposed_content":""}]})J",
        "propose: an empty content string");
    rejects(schema, replaceOnce(kProposePayload, "proposal-submission.v2", "proposal-submission.v1"), "propose: a wrong schemaVersion const");
    rejects(schema, replaceOnce(kProposePayload, R"J("operation":"create")J", R"J("operation":"copy")J"), "propose: an operation outside the enum");
    rejects(schema, replaceOnce(kProposePayload, R"J("source_path":null,)J", ""), "propose: source_path omitted");
    rejects(schema, replaceOnce(kProposePayload, R"J("source_path":null)J", R"J("source_path":5)J"), "propose: source_path of the wrong type");
    rejects(schema, replaceOnce(kProposePayload, R"J("source_path":null)J", R"J("source_path":"")J"), "propose: an empty source_path violates minLength");
    rejects(schema, replaceOnce(kProposePayload, R"J("proposed_content":"text")J", R"J("proposed_content":"text","expected_original_hash":"h")J"),
        "propose: an extra hash field in a change");
    rejects(schema, replaceOnce(kProposePayload, R"J("summary":"s")J", R"J("summary":"")J"), "propose: an empty summary");
    rejects(schema, replaceOnce(kProposePayload, R"J("relative_path":"src/a.cpp")J", R"J("relative_path":"")J"), "propose: an empty relative_path");
    rejects(schema, replaceOnce(kProposePayload, R"J("change_id":"c1")J", R"J("change_id":1)J"), "propose: change_id of the wrong type");
    rejects(schema, replaceOnce(kProposePayload, R"J("changes":[)J", R"J("extra":1,"changes":[)J"), "propose: an extra top-level field");
    rejects(schema, R"J({"schemaVersion":"proposal-submission.v2","summary":"s"})J", "propose: changes missing");
    {
        const std::string change = kProposeChange;
        std::string many = R"J({"schemaVersion":"proposal-submission.v2","summary":"s","changes":[)J";
        for (int index = 0; index < 200; ++index) many += (index == 0 ? "" : ",") + change;
        ok(schema, many + "]}", "propose: exactly 200 changes");
        rejects(schema, many + "," + change + "]}", "propose: 201 changes");
    }
    // the summary is bounded in code points, not bytes
    const std::string longSummary = repeat(kEmoji, 8192);
    ok(schema, replaceOnce(kProposePayload, R"J("summary":"s")J", "\"summary\":" + str(longSummary)), "propose: 8192 emoji is exactly maxLength 8192");
    rejects(schema, replaceOnce(kProposePayload, R"J("summary":"s")J", "\"summary\":" + str(longSummary + "x")), "propose: 8193 code points exceed maxLength");

    // the exact-path variant: enum of strings, and of strings+null for source_path
    const auto exact = application::proposeChangeSetToolDefinition({std::filesystem::path("src/a.cpp"), std::filesystem::path("docs/b.md")});
    expectSupported(exact, "propose_change_set exact-path variant");
    const std::string& exactSchema = exact.inputSchemaJson;
    ok(exactSchema, kProposePayload, "exact-path: an allowed relative_path");
    ok(exactSchema, replaceOnce(kProposePayload, "src/a.cpp", "docs/b.md"), "exact-path: the second allowed path");
    rejects(exactSchema, replaceOnce(kProposePayload, "src/a.cpp", "src/other.cpp"), "exact-path: a path outside the envelope");
    rejects(exactSchema, replaceOnce(kProposePayload, "src/a.cpp", "SRC/A.CPP"), "exact-path: the comparison is exact (case)");
    ok(exactSchema, replaceOnce(kProposePayload, R"J("source_path":null)J", R"J("source_path":"docs/b.md")J"), "exact-path: an allowed source_path");
    rejects(exactSchema, replaceOnce(kProposePayload, R"J("source_path":null)J", R"J("source_path":"docs/zzz.md")J"), "exact-path: a source_path outside the envelope");
    rejects(exactSchema, replaceOnce(kProposePayload, R"J("source_path":null)J", R"J("source_path":"")J"), "exact-path: an empty source_path");
    ok(exactSchema, R"J({"schemaVersion":"proposal-submission.v2","summary":"s","changes":[]})J", "exact-path: still no changes");
}

void workerToolTests()
{
    const auto verification = application::submitTaskVerificationToolDefinition();
    expectSupported(verification, "submit_task_verification");
    const std::string& vs = verification.inputSchemaJson;
    ok(vs, kTaskVerificationPayload, "verification: valid");
    ok(vs, replaceOnce(kTaskVerificationPayload, R"J("passed")J", R"J("not_verifiable")J"), "verification: another status");
    rejects(vs, replaceOnce(kTaskVerificationPayload, R"J("passed")J", R"J("done")J"), "verification: a status outside the enum");
    rejects(vs, replaceOnce(kTaskVerificationPayload, R"J("criterionEvidence":[{"requirementId":"r1","inspectedPath":"a/b.txt","observation":"o","status":"passed"}])J", R"J("criterionEvidence":[])J"),
        "verification: empty evidence violates minItems");
    rejects(vs, replaceOnce(kTaskVerificationPayload, R"J("observation":"o",)J", ""), "verification: an evidence item missing a field");
    rejects(vs, replaceOnce(kTaskVerificationPayload, "manifest-task-verification.v1", "manifest-task-verification.v2"), "verification: a wrong schemaVersion");
    rejects(vs, replaceOnce(kTaskVerificationPayload, R"J("status":"passed")J", R"J("status":"passed","extra":1)J"), "verification: an extra field in an item");
    rejects(vs, replaceOnce(kTaskVerificationPayload, R"J("summary":"s")J", R"J("summary":"")J"), "verification: an empty summary");
    {
        std::string evidence;
        const std::string item = R"J({"requirementId":"r","inspectedPath":"p","observation":"o","status":"failed"})J";
        for (int index = 0; index < 64; ++index) evidence += (index == 0 ? "" : ",") + item;
        const std::string head = R"J({"schemaVersion":"manifest-task-verification.v1","summary":"s","criterionEvidence":[)J";
        ok(vs, head + evidence + "]}", "verification: exactly 64 evidence items");
        rejects(vs, head + evidence + "," + item + "]}", "verification: 65 evidence items");
    }

    const auto noChanges = application::submitTaskNoChangesToolDefinition();
    expectSupported(noChanges, "submit_task_no_changes");
    const std::string noChangesPayload =
        R"J({"schemaVersion":"manifest-worker-no-changes.v1","reason":"already_satisfied_in_baseline","summary":"s","criterionEvidence":[{"requirementId":"r1","inspectedPath":"a","observation":"o"}]})J";
    ok(noChanges.inputSchemaJson, noChangesPayload, "no-changes: valid");
    ok(noChanges.inputSchemaJson, replaceOnce(noChangesPayload, "already_satisfied_in_baseline", "satisfied_by_dependency_proposals"), "no-changes: the other reason");
    rejects(noChanges.inputSchemaJson, replaceOnce(noChangesPayload, "already_satisfied_in_baseline", "other"), "no-changes: a reason outside the enum");
    rejects(noChanges.inputSchemaJson, replaceOnce(noChangesPayload, R"J(,"summary":"s")J", ""), "no-changes: summary missing");
    rejects(noChanges.inputSchemaJson, replaceOnce(noChangesPayload, R"J("observation":"o")J", R"J("observation":"o","status":"passed")J"), "no-changes: an extra field in an item");

    const auto scope = application::requestScopeExpansionToolDefinition();
    expectSupported(scope, "request_scope_expansion");
    const std::string scopePayload = R"J({"relativePath":"docs/a.md","role":"required_read","reason":"needed"})J";
    ok(scope.inputSchemaJson, scopePayload, "scope expansion: valid");
    ok(scope.inputSchemaJson, replaceOnce(scopePayload, "required_read", "reference_only"), "scope expansion: the other role");
    rejects(scope.inputSchemaJson, replaceOnce(scopePayload, "required_read", "owned_write"), "scope expansion: a write role is outside the enum");
    rejects(scope.inputSchemaJson, replaceOnce(scopePayload, R"J(,"reason":"needed")J", ""), "scope expansion: reason missing");
    rejects(scope.inputSchemaJson, replaceOnce(scopePayload, R"J("reason":"needed")J", "\"reason\":" + str(repeat("r", 513))), "scope expansion: reason above maxLength 512");
    ok(scope.inputSchemaJson, replaceOnce(scopePayload, R"J("reason":"needed")J", "\"reason\":" + str(repeat("r", 512))), "scope expansion: reason of exactly 512");
    rejects(scope.inputSchemaJson, replaceOnce(scopePayload, R"J("relativePath":"docs/a.md")J", R"J("relativePath":"")J"), "scope expansion: an empty path");

    const auto diagnostic = application::requestDiagnosticReadToolDefinition();
    expectSupported(diagnostic, "request_diagnostic_read");
    const std::string diagnosticPayload = R"J({"relativePath":"a.qml","findingCode":"verification.qml_warning","reason":"r"})J";
    ok(diagnostic.inputSchemaJson, diagnosticPayload, "diagnostic read: valid");
    rejects(diagnostic.inputSchemaJson, replaceOnce(diagnosticPayload, R"J(,"reason":"r")J", ""), "diagnostic read: reason missing");
    rejects(diagnostic.inputSchemaJson, replaceOnce(diagnosticPayload, R"J("findingCode":"verification.qml_warning")J", "\"findingCode\":" + str(repeat("f", 129))),
        "diagnostic read: findingCode above maxLength 128");
    rejects(diagnostic.inputSchemaJson, replaceOnce(diagnosticPayload, R"J("reason":"r")J", R"J("reason":"r","role":"required_read")J"), "diagnostic read: a role field is not allowed");
}

void plannerTests()
{
    const auto manifest = application::submitExecutionManifestToolDefinition();
    expectSupported(manifest, "submit_execution_manifest");
    const std::string& ms = manifest.inputSchemaJson;
    ok(ms, kLegacyManifest, "manifest: valid");
    ok(ms, replaceOnce(kLegacyManifest, kContract, "null"), "manifest: a nullable acceptanceContract is null");
    ok(ms, replaceOnce(replaceOnce(kLegacyManifest, R"J("requestedTokenBudget":null)J", R"J("requestedTokenBudget":0)J"), R"J("requestedCostMicros":null)J",
                       R"J("requestedCostMicros":18446744073709551615)J"), "manifest: a zero budget and UINT64_MAX micros are integers >= 0");
    ok(ms, replaceOnce(kLegacyManifest, R"J("bootstrapDeclaration":null)J",
                       R"J("bootstrapDeclaration":{"bootstrapTaskId":"t1","setupPaths":["CMakePresets.json"]})J"), "manifest: a bootstrap declaration");
    ok(ms, replaceOnce(kLegacyManifest, R"J("requestedCapability":"propose")J", R"J("requestedCapability":"none")J"), "manifest: capability none");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("requestedMaxParallelism":2)J", R"J("requestedMaxParallelism":0)J"), "manifest: parallelism below minimum 1");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("requestedMaxParallelism":2)J", R"J("requestedMaxParallelism":33)J"), "manifest: parallelism above maximum 32");
    ok(ms, replaceOnce(kLegacyManifest, R"J("requestedMaxParallelism":2)J", R"J("requestedMaxParallelism":32)J"), "manifest: parallelism exactly 32");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("requestedMaxParallelism":2)J", R"J("requestedMaxParallelism":2.0)J"), "manifest: parallelism 2.0 is not an integer");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("requestedTokenBudget":null)J", R"J("requestedTokenBudget":-1)J"), "manifest: a negative token budget");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("tasks":[)J" + kLegacyTask + "]", R"J("tasks":[])J"), "manifest: no tasks violates minItems");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("requestedCapability":"propose")J", R"J("requestedCapability":"write")J"), "manifest: a capability outside the enum");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("acceptanceContract":)J" + kContract + ",", ""), "manifest: acceptanceContract key omitted");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("verificationKind":"inspect_paths")J", R"J("verificationKind":"shell")J"), "manifest: a verification kind outside the enum");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("required":true)J", R"J("required":"yes")J"), "manifest: the data property named 'required' is typed boolean");
    rejects(ms, replaceOnce(kLegacyManifest, R"J(,"required":true)J", ""), "manifest: the requirement's own required property is itself required");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("verificationArguments":[])J", R"J("verificationArguments":[{"name":"n"}])J"), "manifest: an argument item missing value");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("excludedPaths":[])J", R"J("excludedPaths":[{"path":"x"}])J"), "manifest: an excluded path without a reason");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("deferredPaths":[])J", R"J("deferredPaths":[{"path":"x","reason":""}])J"), "manifest: a deferred path with an empty reason");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("verificationProfileId":null)J", R"J("verificationProfileId":5)J"), "manifest: a profile id of the wrong type");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("contextReferences":[])J", R"J("contextReferences":[""])J"), "manifest: an empty context reference");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("bootstrapDeclaration":null)J", R"J("bootstrapDeclaration":{"bootstrapTaskId":"t1","setupPaths":[]})J"), "manifest: an empty setupPaths");
    rejects(ms, replaceOnce(kLegacyManifest, R"J("bootstrapDeclaration":null})J", R"J("bootstrapDeclaration":null,"extra":1})J"), "manifest: an extra top-level field");

    const auto noChanges = application::submitNoChangesNeededToolDefinition();
    expectSupported(noChanges, "submit_no_changes_needed");
    const std::string noChangesPayload =
        R"J({"schemaVersion":"execution-manifest-no-changes.v1","summary":"s","evidence":[{"criterion":"c","path":"p","observation":"o"}],"recommendedNextStep":null})J";
    ok(noChanges.inputSchemaJson, noChangesPayload, "planner no-changes: valid");
    ok(noChanges.inputSchemaJson, replaceOnce(noChangesPayload, R"J("recommendedNextStep":null)J", R"J("recommendedNextStep":"next")J"), "planner no-changes: a string step");
    rejects(noChanges.inputSchemaJson, replaceOnce(noChangesPayload, R"J("recommendedNextStep":null)J", R"J("recommendedNextStep":5)J"), "planner no-changes: a numeric step");
    rejects(noChanges.inputSchemaJson, replaceOnce(noChangesPayload, R"J(,"recommendedNextStep":null)J", ""), "planner no-changes: the nullable step omitted");
    rejects(noChanges.inputSchemaJson, replaceOnce(noChangesPayload, R"J("evidence":[{"criterion":"c","path":"p","observation":"o"}])J", R"J("evidence":[])J"), "planner no-changes: empty evidence");
    rejects(noChanges.inputSchemaJson, replaceOnce(noChangesPayload, R"J("path":"p",)J", ""), "planner no-changes: an evidence item missing path");

    const auto actionRequired = application::submitVerificationActionRequiredToolDefinition();
    expectSupported(actionRequired, "submit_verification_action_required");
    const std::string actionPayload = R"J({"schemaVersion":"verification-action-required.v1","summary":"s","reason":"r","recommendedNextStep":"n"})J";
    ok(actionRequired.inputSchemaJson, actionPayload, "action required: valid");
    ok(actionRequired.inputSchemaJson, replaceOnce(actionPayload, R"J("recommendedNextStep":"n")J", R"J("recommendedNextStep":null)J"), "action required: a null step");
    rejects(actionRequired.inputSchemaJson, replaceOnce(actionPayload, R"J("reason":"r",)J", ""), "action required: reason missing");
    rejects(actionRequired.inputSchemaJson, replaceOnce(actionPayload, "verification-action-required.v1", "verification-action-required.v9"), "action required: a wrong schemaVersion");
}

void draftTests()
{
    const auto draft = application::submitExecutionManifestDraftToolDefinition();
    expectSupported(draft, "submit_execution_manifest_draft (single)");
    const std::string& ds = draft.inputSchemaJson;
    ok(ds, kDraftPayload, "draft: valid");
    rejects(ds, replaceOnce(kDraftPayload, R"J("workTasks":[)J" + kDraftTask + "]", R"J("workTasks":[])J"), "draft: no work tasks violates minItems");
    rejects(ds, replaceOnce(kDraftPayload, R"J("requestedCapability":"propose")J", R"J("requestedCapability":"none")J"), "draft: capability none is outside the draft enum");
    rejects(ds, replaceOnce(kDraftPayload, R"J("acceptanceContract":)J" + kContract, R"J("acceptanceContract":null)J"), "draft: a null acceptanceContract is not allowed");
    rejects(ds, replaceOnce(kDraftPayload, R"J("requestedCapability":"propose")J", R"J("requestedCapability":"propose","assigneeMemberId":"worker-a")J"),
        "draft (single): an assignee is not an allowed field");
    rejects(ds, replaceOnce(kDraftPayload, R"J("writePaths":["a.txt"])J", R"J("writePaths":[1])J"), "draft: a write path of the wrong type");
    rejects(ds, replaceOnce(kDraftPayload, R"J("coordinationTasks":[])J", R"J("coordinationTasks":[{"id":"c","objective":"o","role":"r"}])J"), "draft: a coordination task missing dependencies");
    ok(ds, replaceOnce(kDraftPayload, R"J("coordinationTasks":[])J", R"J("coordinationTasks":[{"id":"c","objective":"o","role":"r","dependencies":["t1"]}])J"), "draft: a coordination task");
    rejects(ds, replaceOnce(kDraftPayload, R"J("coordinationTasks":[])J", R"J("coordinationTasks":[{"id":"c","objective":"o","role":"r","dependencies":[],"writePaths":[]}])J"),
        "draft: a coordination task cannot carry write paths");
    rejects(ds, replaceOnce(kDraftPayload, R"J("requestedMaxParallelism":2)J", R"J("requestedMaxParallelism":0)J"), "draft: parallelism 0");

    const auto roster = application::submitExecutionManifestDraftToolDefinition({"worker-a", "worker-b"});
    expectSupported(roster, "submit_execution_manifest_draft (roster)");
    const std::string& rs = roster.inputSchemaJson;
    const std::string assigned = replaceOnce(kDraftPayload, R"J("requestedCapability":"propose")J", R"J("requestedCapability":"propose","assigneeMemberId":"worker-a")J");
    ok(rs, assigned, "draft roster: an assignee from the roster");
    ok(rs, replaceOnce(assigned, "worker-a", "worker-b"), "draft roster: the other assignee");
    rejects(rs, replaceOnce(assigned, "worker-a", "lead"), "draft roster: the lead is not assignable");
    rejects(rs, replaceOnce(assigned, "worker-a", "Worker-A"), "draft roster: the assignee comparison is exact");
    rejects(rs, kDraftPayload, "draft roster: the assignee is required");
    rejects(rs, replaceOnce(assigned, R"J("assigneeMemberId":"worker-a")J", R"J("assigneeMemberId":null)J"), "draft roster: a null assignee");
}

// ---- R1-B: the safe reason of an argument-schema refusal -----------------------------------------------------------------------------------
// Every expected kind and path is a LITERAL. The verdict (code) is the same with and without the detail; the detail is only the FIRST violation, a
// path built from the schema's own names, and never contains a key or a value the model chose.

using ViolationKind = providers::ToolArgumentViolationKind;

void violationIs(const std::string& schema, const std::string& arguments, ViolationKind kind, const std::string& path, const std::string& what)
{
    providers::ToolArgumentViolation violation;
    violation.kind = ViolationKind::Length;   // stale values that the call must clear
    violation.path = "stale";
    const auto detailed = validateToolArguments(schema, arguments, &violation);
    check(codeOf(detailed) == kMismatch, what + " [verdict is a mismatch, got '" + codeOf(detailed) + "']");
    check(violation.kind == kind, what + " [kind '" + providers::toolArgumentViolationName(violation.kind) + "']");
    check(violation.path == path, what + " [path '" + violation.path + "']");
    const auto plain = validateToolArguments(schema, arguments);
    check(codeOf(plain) == codeOf(detailed) && messageOf(plain) == messageOf(detailed), what + " [same verdict without the detail]");
    const auto nullDetail = validateToolArguments(schema, arguments, nullptr);
    check(codeOf(nullDetail) == codeOf(detailed), what + " [a null detail pointer is accepted]");
}

void violationNone(const std::string& schema, const std::string& arguments, const std::string& code, const std::string& what)
{
    providers::ToolArgumentViolation violation;
    violation.kind = ViolationKind::WrongType;
    violation.path = "stale";
    const auto result = validateToolArguments(schema, arguments, &violation);
    check(codeOf(result) == code, what + " [expected '" + code + "', got '" + codeOf(result) + "']");
    check(violation.kind == ViolationKind::None && violation.path.empty(), what + " [no violation is reported and stale values are cleared]");
}

void violationTests()
{
    const std::string schema =
        R"J({"type":"object","properties":{"name":{"type":"string","minLength":2,"maxLength":4},"count":{"type":"integer","minimum":1,"maximum":3},)J"
        R"J("mode":{"type":"string","enum":["a","b"]},"tag":{"const":"x"},"items":{"type":"array","minItems":1,"maxItems":2,"items":{"type":"object",)J"
        R"J("properties":{"id":{"type":"string"}},"required":["id"],"additionalProperties":false}}},"required":["name"],"additionalProperties":false})J";

    violationIs(schema, R"J({})J", ViolationKind::MissingRequired, "$/name", "violation: a missing required property names the property");
    violationIs(schema, R"J({"name":5})J", ViolationKind::WrongType, "$/name", "violation: a wrong type");
    violationIs(schema, R"J({"name":"a"})J", ViolationKind::Length, "$/name", "violation: a string that is too short");
    violationIs(schema, R"J({"name":"abcde"})J", ViolationKind::Length, "$/name", "violation: a string that is too long");
    violationIs(schema, R"J({"name":"ab","count":0})J", ViolationKind::NumberRange, "$/count", "violation: below the minimum");
    violationIs(schema, R"J({"name":"ab","count":4})J", ViolationKind::NumberRange, "$/count", "violation: above the maximum");
    violationIs(schema, R"J({"name":"ab","count":1.5})J", ViolationKind::WrongType, "$/count", "violation: a floating-point literal where only integers are allowed");
    violationIs(schema, R"J({"name":"ab","mode":"c"})J", ViolationKind::EnumMismatch, "$/mode", "violation: a value outside the enum");
    violationIs(schema, R"J({"name":"ab","tag":"y"})J", ViolationKind::ConstMismatch, "$/tag", "violation: a value that is not the const");
    violationIs(schema, R"J({"name":"ab","items":[]})J", ViolationKind::ItemCount, "$/items", "violation: too few elements");
    violationIs(schema, R"J({"name":"ab","items":[{"id":"a"},{"id":"b"},{"id":"c"}]})J", ViolationKind::ItemCount, "$/items", "violation: too many elements");
    violationIs(schema, R"J({"name":"ab","items":[{"id":"a"},{}]})J", ViolationKind::MissingRequired, "$/items/[]/id", "violation: a required property inside an array element");
    violationIs(schema, R"J({"name":"ab","items":[{"id":3}]})J", ViolationKind::WrongType, "$/items/[]/id", "violation: a wrong type inside an array element");
    violationIs(schema, R"J([])J", ViolationKind::WrongType, "$", "violation: the root has the wrong type");
    violationIs(R"J({"type":"object","properties":{"n":{"minimum":1}}})J", R"J({"n":1.5})J", ViolationKind::FloatRejected, "$/n",
        "violation: a floating-point literal at a node that sets a bound");

    // An unexpected property: the path is the PARENT object, and the key the model chose never appears in the detail.
    {
        providers::ToolArgumentViolation violation;
        const auto result = validateToolArguments(schema, R"J({"name":"ab","zz_secret_key":1})J", &violation);
        check(codeOf(result) == kMismatch, "violation: an unexpected property is a mismatch");
        check(violation.kind == ViolationKind::UnexpectedProperty && violation.path == "$", "violation: an unexpected property reports the parent path '$'");
        check(violation.path.find("zz_secret_key") == std::string::npos, "violation: the model's own key is not in the path");
    }
    violationIs(schema, R"J({"name":"ab","items":[{"id":"a","bad":true}]})J", ViolationKind::UnexpectedProperty, "$/items/[]",
        "violation: an unexpected property inside an array element reports the element path");

    // Only the FIRST violation is reported and the order is deterministic: members are checked in document order, then required.
    violationIs(schema, R"J({"count":9,"name":5})J", ViolationKind::NumberRange, "$/count", "violation: the first member in document order wins");
    violationIs(schema, R"J({"zz":1})J", ViolationKind::UnexpectedProperty, "$", "violation: an unexpected property is found before a missing required one");

    // A path segment is reduced to a closed alphabet, so a schema name with odd characters cannot smuggle text into a report.
    violationIs(R"J({"type":"object","properties":{"a b":{"type":"string"}}})J", R"J({"a b":1})J", ViolationKind::WrongType, "$/a?b",
        "violation: a schema name outside the closed alphabet is reduced");

    // A very deep path is cut and marked.
    {
        std::string deepSchema;
        std::string deepArguments;
        std::string closers;
        for (int level = 0; level < 20; ++level) {
            deepSchema += R"J({"type":"object","properties":{"abcdefghij":)J";
            deepArguments += R"J({"abcdefghij":)J";
            closers += "}}";
        }
        deepSchema += R"J({"type":"string"})J" + closers;
        deepArguments += "1" + std::string(20, '}');
        providers::ToolArgumentViolation violation;
        const auto result = validateToolArguments(deepSchema, deepArguments, &violation);
        check(codeOf(result) == kMismatch && violation.kind == ViolationKind::WrongType, "violation: a deep wrong type is still a mismatch");
        check(violation.path.size() == providers::kToolArgumentViolationPathMaxBytes + 3
                && violation.path.compare(violation.path.size() - 3, 3, "...") == 0 && violation.path.rfind("$/abcdefghij", 0) == 0,
            "violation: a deep path is cut at the limit and marked '...' (size " + std::to_string(violation.path.size()) + ")");
    }

    // Boundary: a parent path of EXACTLY the limit (120 bytes: "$" + ten "/abcdefghij" + "/abcdefgh") plus a missing required property. The
    // property name does not fit and must not vanish silently: the path is the 120 bytes and the "..." marker.
    {
        std::string open;
        std::string closers;
        std::string valueOpen;
        for (int level = 0; level < 10; ++level) {
            open += R"J({"type":"object","properties":{"abcdefghij":)J";
            valueOpen += R"J({"abcdefghij":)J";
            closers += "}}";
        }
        open += R"J({"type":"object","properties":{"abcdefgh":)J";
        valueOpen += R"J({"abcdefgh":)J";
        closers += "}}";
        const std::string innermost = R"J({"type":"object","required":["req"]})J";
        providers::ToolArgumentViolation violation;
        const auto result = validateToolArguments(open + innermost + closers, valueOpen + "{}" + std::string(11, '}'), &violation);
        check(codeOf(result) == kMismatch && violation.kind == ViolationKind::MissingRequired, "violation: a missing property under a full-length parent path is a mismatch");
        check(violation.path.size() == providers::kToolArgumentViolationPathMaxBytes + 3 && violation.path.compare(violation.path.size() - 3, 3, "...") == 0
                && violation.path.rfind("$/abcdefghij", 0) == 0 && violation.path.find("req") == std::string::npos,
            "violation: a name that does not fit is replaced by '...' (path '" + violation.path + "')");
    }

    // The truncation marker belongs to the branch that was cut: a deep branch that MATCHES must not leave "..." (or a long path) on a later,
    // short violation in a sibling branch. The deep property comes first in document order and is valid; the sibling "z" is the violation.
    {
        std::string deepOpen;
        std::string deepValue;
        std::string closers;
        for (int level = 0; level < 20; ++level) {
            deepOpen += R"J({"type":"object","properties":{"abcdefghij":)J";
            deepValue += R"J({"abcdefghij":)J";
            closers += "}}";
        }
        const std::string siblingSchema = R"J({"type":"object","properties":{"deep":)J" + deepOpen + R"J({"type":"string"})J" + closers
            + R"J(,"z":{"type":"string"}}})J";
        const std::string siblingArguments = R"J({"deep":)J" + deepValue + R"J("x")J" + std::string(20, '}') + R"J(,"z":1})J";
        violationIs(siblingSchema, siblingArguments, ViolationKind::WrongType, "$/z", "violation: a long matching branch leaves no marker on a short sibling path");
    }

    // Only a real mismatch carries a violation: every other outcome leaves None and clears stale values.
    violationNone(schema, R"J({"name":"ab"})J", "", "violation: a match reports none");
    violationNone(schema, R"J({"name":)J", kBadJson, "violation: invalid arguments JSON reports none");
    violationNone(R"J({"type":"object","properties":{"x":{"pattern":"a"}}})J", "{}", kUnsupported, "violation: an unsupported schema reports none");
    violationNone("not json", "{}", kInvalid, "violation: an invalid schema reports none");

    // The real product tool: a missing field of the action-required submission is named by the application's own schema.
    {
        const auto actionRequired = application::submitVerificationActionRequiredToolDefinition();
        const std::string payload = R"J({"schemaVersion":"verification-action-required.v1","summary":"s","reason":"r","recommendedNextStep":"n"})J";
        violationIs(actionRequired.inputSchemaJson, replaceOnce(payload, R"J("reason":"r",)J", ""), ViolationKind::MissingRequired, "$/reason",
            "violation: the real action-required tool names the missing field");
        violationIs(actionRequired.inputSchemaJson, replaceOnce(payload, "verification-action-required.v1", "verification-action-required.v9"),
            ViolationKind::ConstMismatch, "$/schemaVersion", "violation: the real action-required tool names the version field");
    }

    // The stable tokens of the closed set.
    check(std::string(providers::toolArgumentViolationName(ViolationKind::None)) == "none", "name: none");
    check(std::string(providers::toolArgumentViolationName(ViolationKind::WrongType)) == "wrong_type", "name: wrong_type");
    check(std::string(providers::toolArgumentViolationName(ViolationKind::ConstMismatch)) == "const_mismatch", "name: const_mismatch");
    check(std::string(providers::toolArgumentViolationName(ViolationKind::EnumMismatch)) == "enum_mismatch", "name: enum_mismatch");
    check(std::string(providers::toolArgumentViolationName(ViolationKind::UnexpectedProperty)) == "unexpected_property", "name: unexpected_property");
    check(std::string(providers::toolArgumentViolationName(ViolationKind::MissingRequired)) == "missing_required", "name: missing_required");
    check(std::string(providers::toolArgumentViolationName(ViolationKind::ItemCount)) == "item_count", "name: item_count");
    check(std::string(providers::toolArgumentViolationName(ViolationKind::Length)) == "length", "name: length");
    check(std::string(providers::toolArgumentViolationName(ViolationKind::NumberRange)) == "number_range", "name: number_range");
    check(std::string(providers::toolArgumentViolationName(ViolationKind::FloatRejected)) == "float_rejected", "name: float_rejected");
}

} // namespace

int main()
{
    try {
        violationTests();
        objectTests();
        arrayTests();
        typeAndEnumTests();
        unicodeTests();
        integerTests();
        floatBoundTests();
        schemaErrorTests();
        argumentErrorTests();
        secretTests();
        limitTests();
        registryTests();
        proposeTests();
        workerToolTests();
        plannerTests();
        draftTests();
        std::cout << "checks=" << checks << " failures=" << failures << '\n';
        return failures == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    } catch (...) {
        std::cerr << "UNKNOWN EXCEPTION\n";
        return 3;
    }
}
