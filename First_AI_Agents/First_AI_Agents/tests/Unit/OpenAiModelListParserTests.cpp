// L1-4a: OpenAiModelListParser (design section 3.4, levels 1-3, completeness rules P1-P7, modelPresence).
// Application-only: no network, no Qt, no keys, no gate. Every body is a literal or is assembled by the small writers
// below; every expected status, id, count and reason is written out by hand, never computed with production code.
// Same harness as the other Application unit targets: its own check() with a failure counter and a real non-zero exit
// code (assert() is not used, so the checks cannot disappear in another build type). The checks never abort, so one
// run reports every failure.
//
// Exit codes: 0 all passed, 1 a check failed.

#include "ai/application/providers/ModelDiscoveryTypes.hpp"
#include "ai/application/providers/OpenAiModelListParser.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace ai::application;
using Status = ModelListParseStatus;
using Kind = CompletenessKind;
using Reason = CompletenessReason;

namespace {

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

std::string describe(const std::string& text)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < text.size() && i < 40; ++i) {
        const unsigned char byte = static_cast<unsigned char>(text[i]);
        if (byte >= 0x20 && byte < 0x7F) {
            out += static_cast<char>(byte);
        } else {
            out += "\\x";
            out += digits[byte >> 4];
            out += digits[byte & 15];
        }
    }
    if (text.size() > 40) {
        out += "...(" + std::to_string(text.size()) + " bytes)";
    }
    return out;
}

std::string label(const std::string& name, const std::string& body)
{
    return name + " [" + describe(body) + "]";
}

// ---- bodies ----------------------------------------------------------------------------------------------------

// The six wire bytes of a JSON unicode escape: a backslash, the letter u and four hex digits (jsonEscape("0069") stands
// for the character i). The backslash is built from its code, 0x5C, so that no editor, script or compiler stage between
// this file and the parser can turn the escape into the character it stands for; wireHas() proves it in the tests.
std::string jsonEscape(const std::string& hex4)
{
    return std::string(1, static_cast<char>(0x5C)) + "u" + hex4;
}

bool wireHas(const std::string& body, const std::string& hex4)
{
    return body.find(jsonEscape(hex4)) != std::string::npos;
}

std::string repeat(const std::string& unit, std::size_t count)
{
    std::string out;
    out.reserve(unit.size() * count);
    for (std::size_t i = 0; i < count; ++i) {
        out += unit;
    }
    return out;
}

template <std::size_t N>
std::string lit(const char (&text)[N])
{
    return std::string(text, N - 1);  // keeps embedded NUL bytes
}

// {"object":"list","data":[<elements>]<,extra>}
std::string listBody(const std::string& elements, const std::string& extra = "")
{
    return R"json({"object":"list","data":[)json" + elements + "]" + (extra.empty() ? "" : "," + extra) + "}";
}

std::string idElement(const std::string& id)
{
    return R"json({"id":")json" + id + R"json("})json";
}

// {"id":"<prefix>0"},{"id":"<prefix>1"},... count elements
std::string uniqueElements(std::size_t count, const std::string& prefix = "m")
{
    std::string out;
    for (std::size_t i = 0; i < count; ++i) {
        if (i != 0) {
            out += ',';
        }
        out += idElement(prefix + std::to_string(i));
    }
    return out;
}

std::vector<std::string> uniqueIds(std::size_t count, const std::string& prefix = "m")
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < count; ++i) {
        out.push_back(prefix + std::to_string(i));
    }
    return out;
}

std::string nestedArrays(std::size_t depth)
{
    return repeat("[", depth) + repeat("]", depth);
}

const std::string kE2 = "\xC3\xA9";          // U+00E9, 2 bytes
const std::string kEuro = "\xE2\x82\xAC";    // U+20AC, 3 bytes
const std::string kEmoji = "\xF0\x9F\x98\x80";  // U+1F600, 4 bytes

// ---- expectations ------------------------------------------------------------------------------------------------

std::vector<std::string> idsOf(const ParsedModelList& list)
{
    std::vector<std::string> out;
    for (const DiscoveredModel& model : list.models) {
        out.push_back(model.apiModelId);
    }
    return out;
}

std::string idsText(const std::vector<std::string>& ids)
{
    std::string out = "[";
    for (std::size_t i = 0; i < ids.size() && i < 6; ++i) {
        out += (i ? "," : "") + describe(ids[i]);
    }
    if (ids.size() > 6) {
        out += ",...(" + std::to_string(ids.size()) + ")";
    }
    return out + "]";
}

struct Counts {
    std::size_t entries;
    std::size_t examined;
    std::size_t duplicates;
    std::size_t malformed;
};

// A published list. accepted is ids.size(); the invariants of the counters are checked on every call.
void expectList(const std::string& name, const std::string& body, const std::vector<std::string>& ids, Kind kind,
                Reason reason, Counts counts, bool cap = false)
{
    const std::string what = label(name, body);
    const ParsedModelList list = OpenAiModelListParser::parse(body);
    check(list.status == Status::ModelListOk,
          what + ": status expected model-list-ok, got " + modelListParseStatusToken(list.status));
    check(list.listPublished, what + ": list is published");
    check(idsOf(list) == ids, what + ": ids expected " + idsText(ids) + ", got " + idsText(idsOf(list)));
    check(list.completeness.kind == kind && list.completeness.reason == reason,
          what + ": completeness expected " + completenessKindToken(kind) + "/" + completenessReasonToken(reason) +
              ", got " + completenessKindToken(list.completeness.kind) + "/" +
              completenessReasonToken(list.completeness.reason));
    check(list.counts.entries == counts.entries, what + ": entries expected " + std::to_string(counts.entries) +
                                                     ", got " + std::to_string(list.counts.entries));
    check(list.counts.examined == counts.examined, what + ": examined expected " + std::to_string(counts.examined) +
                                                       ", got " + std::to_string(list.counts.examined));
    check(list.counts.accepted == ids.size(), what + ": accepted expected " + std::to_string(ids.size()) + ", got " +
                                                  std::to_string(list.counts.accepted));
    check(list.counts.duplicates == counts.duplicates,
          what + ": duplicates expected " + std::to_string(counts.duplicates) + ", got " +
              std::to_string(list.counts.duplicates));
    check(list.counts.malformed == counts.malformed, what + ": malformed expected " + std::to_string(counts.malformed) +
                                                         ", got " + std::to_string(list.counts.malformed));
    check(list.counts.accepted + list.counts.duplicates + list.counts.malformed == list.counts.examined &&
              list.counts.examined <= list.counts.entries,
          what + ": counter invariant accepted+duplicates+malformed==examined<=entries");
    check(list.entryCapReached == cap, what + ": entryCapReached expected " + (cap ? "true" : "false"));
}

// An error result: nothing published, everything at its default except the status.
void expectNoList(const std::string& name, const std::string& body, Status status)
{
    const std::string what = label(name, body);
    const ParsedModelList list = OpenAiModelListParser::parse(body);
    check(list.status == status, what + ": status expected " + modelListParseStatusToken(status) + ", got " +
                                     modelListParseStatusToken(list.status));
    check(!list.listPublished, what + ": no list is published");
    check(list.models.empty(), what + ": no models");
    check(list.completeness.kind == Kind::Unknown && list.completeness.reason == Reason::NoList,
          what + ": completeness is unknown/no-list");
    check(list.counts.entries == 0 && list.counts.examined == 0 && list.counts.accepted == 0 &&
              list.counts.duplicates == 0 && list.counts.malformed == 0,
          what + ": all counters are zero");
    check(!list.entryCapReached, what + ": no entry cap");
    check(OpenAiModelListParser::modelPresence(list, "a") == ModelPresence::Unknown, what + ": presence is unknown");
}

const std::vector<std::string> kNone;

// ---- scenarios -------------------------------------------------------------------------------------------------

void testDefaultState()
{
    const ParsedModelList list;
    check(list.status == Status::NotParsed, "default: status not-parsed");
    check(!list.listPublished, "default: not published");
    check(list.models.empty(), "default: no models");
    check(list.completeness.kind == Kind::Unknown && list.completeness.reason == Reason::NoList,
          "default: unknown/no-list");
    check(list.counts.entries == 0 && list.counts.examined == 0 && list.counts.accepted == 0 &&
              list.counts.duplicates == 0 && list.counts.malformed == 0,
          "default: counters are zero");
    check(!list.entryCapReached, "default: no entry cap");
    check(OpenAiModelListParser::modelPresence(list, "a") == ModelPresence::Unknown, "default: presence unknown");
}

void testTokens()
{
    check(std::string(modelListParseStatusToken(Status::NotParsed)) == "not-parsed", "token not-parsed");
    check(std::string(modelListParseStatusToken(Status::ModelListOk)) == "model-list-ok", "token model-list-ok");
    check(std::string(modelListParseStatusToken(Status::NotJson)) == "not-json", "token not-json");
    check(std::string(modelListParseStatusToken(Status::UnexpectedShape)) == "unexpected-shape",
          "token unexpected-shape");
    check(std::string(modelListParseStatusToken(Status::BodyTooLarge)) == "body-too-large", "token body-too-large");
    check(std::string(modelListParseStatusToken(Status::ParseLimitReached)) == "parse-limit-reached",
          "token parse-limit-reached");
    check(std::string(completenessKindToken(Kind::Complete)) == "complete", "token complete");
    check(std::string(completenessKindToken(Kind::Incomplete)) == "incomplete", "token incomplete");
    check(std::string(completenessKindToken(Kind::Unknown)) == "unknown", "token unknown");
    check(std::string(completenessReasonToken(Reason::None)) == "none", "token none");
    check(std::string(completenessReasonToken(Reason::EntryCap)) == "entry-cap", "token entry-cap");
    check(std::string(completenessReasonToken(Reason::ServerSignalsMore)) == "server-signals-more",
          "token server-signals-more");
    check(std::string(completenessReasonToken(Reason::MalformedElements)) == "malformed-elements",
          "token malformed-elements");
    check(std::string(completenessReasonToken(Reason::AmbiguousPagination)) == "ambiguous-pagination",
          "token ambiguous-pagination");
    check(std::string(completenessReasonToken(Reason::ConflictingPagination)) == "conflicting-pagination",
          "token conflicting-pagination");
    check(std::string(completenessReasonToken(Reason::ProfileUnrecognized)) == "profile-unrecognized",
          "token profile-unrecognized");
    check(std::string(completenessReasonToken(Reason::NoList)) == "no-list", "token no-list");
    check(std::string(modelPresenceToken(ModelPresence::Listed)) == "listed", "token listed");
    check(std::string(modelPresenceToken(ModelPresence::NotListed)) == "not-listed", "token not-listed");
    check(std::string(modelPresenceToken(ModelPresence::Unknown)) == "unknown", "token presence unknown");
}

void testBodyNotJson()
{
    expectNoList("empty body", "", Status::NotJson);
    expectNoList("whitespace only", " \n\t\r ", Status::NotJson);
    expectNoList("plain text", "not json", Status::NotJson);
    expectNoList("truncated object", R"json({"object":"list","data":[{"id":"a"}])json", Status::NotJson);
    expectNoList("truncated string", R"json({"object":"list","data":[{"id":"a)json", Status::NotJson);
    expectNoList("trailing comma", R"json({"object":"list","data":[],})json", Status::NotJson);
    expectNoList("trailing comma in array", R"json({"object":"list","data":[{"id":"a"},]})json", Status::NotJson);
    expectNoList("single quotes", "{'object':'list','data':[]}", Status::NotJson);
    expectNoList("comment", R"json({"object":"list","data":[]} // c)json", Status::NotJson);
    expectNoList("block comment", R"json({"object":"list",/*c*/"data":[]})json", Status::NotJson);
    expectNoList("NaN", R"json({"object":"list","data":[],"x":NaN})json", Status::NotJson);
    expectNoList("leading zero number", R"json({"object":"list","data":[],"x":01})json", Status::NotJson);

    const std::string good = listBody(idElement("a"));
    expectNoList("trailing garbage", good + "x", Status::NotJson);
    expectNoList("trailing garbage after space", good + " x", Status::NotJson);
    expectNoList("trailing closing brace", good + "}", Status::NotJson);
    expectNoList("second document", good + good, Status::NotJson);
    expectNoList("second document after newline", good + "\n" + good, Status::NotJson);
    expectNoList("trailing comma after document", good + ",", Status::NotJson);

    // Raw NUL bytes are refused wherever they are (an escaped \u0000 is another case, see the id tests).
    expectNoList("raw NUL inside a string", lit("{\"object\":\"list\",\"data\":[{\"id\":\"a\0b\"}]}"), Status::NotJson);
    expectNoList("raw NUL between tokens", lit("{\"object\":\"list\",\"data\":[\0]}"), Status::NotJson);
    expectNoList("raw NUL after the document", lit("{\"object\":\"list\",\"data\":[]}\0"), Status::NotJson);
    expectNoList("raw NUL before the document", lit("\0{\"object\":\"list\",\"data\":[]}"), Status::NotJson);
    expectNoList("only a raw NUL", lit("\0"), Status::NotJson);

    // A raw control character inside a JSON string is invalid JSON.
    expectNoList("raw tab inside a string", listBody("{\"id\":\"a\tb\"}"), Status::NotJson);
    expectNoList("raw newline inside a string", listBody("{\"id\":\"a\nb\"}"), Status::NotJson);

    // A UTF-8 byte order mark is refused (see the report; the vendored library would skip it).
    expectNoList("UTF-8 BOM", "\xEF\xBB\xBF" + good, Status::NotJson);

    // Invalid UTF-8 and unpaired surrogates are not repaired.
    expectNoList("0xFF byte in an id", listBody("{\"id\":\"a\xFF\"}"), Status::NotJson);
    expectNoList("0xFF byte in an unknown field", R"json({"object":"list","data":[],"x":")json" "\xFF" R"json("})json",
                 Status::NotJson);
    expectNoList("overlong NUL encoding", listBody("{\"id\":\"a\xC0\x80\"}"), Status::NotJson);
    expectNoList("truncated multibyte character", listBody("{\"id\":\"a\xE2\x82\"}"), Status::NotJson);
    expectNoList("high surrogate escape alone", listBody(R"json({"id":"\ud800"})json"), Status::NotJson);
    expectNoList("low surrogate escape alone", listBody(R"json({"id":"\udc00"})json"), Status::NotJson);
    expectNoList("high surrogate followed by a normal escape", listBody(idElement(jsonEscape("d800") + jsonEscape("0041"))),
                 Status::NotJson);

    // Leading and trailing JSON whitespace is fine.
    expectList("surrounding JSON whitespace", " \n\t\r" + good + " \n\t\r ", {"a"}, Kind::Complete, Reason::None,
               {1, 1, 0, 0});
}

void testEnvelope()
{
    expectNoList("scalar number", "5", Status::UnexpectedShape);
    expectNoList("scalar string", "\"list\"", Status::UnexpectedShape);
    expectNoList("scalar true", "true", Status::UnexpectedShape);
    expectNoList("top-level null", "null", Status::UnexpectedShape);
    expectNoList("top-level empty array", "[]", Status::UnexpectedShape);
    expectNoList("top-level array of models", R"json([{"id":"a"}])json", Status::UnexpectedShape);
    expectNoList("empty object", "{}", Status::UnexpectedShape);
    expectNoList("data absent", R"json({"object":"list"})json", Status::UnexpectedShape);
    expectNoList("data null", R"json({"object":"list","data":null})json", Status::UnexpectedShape);
    expectNoList("data object", R"json({"object":"list","data":{"id":"a"}})json", Status::UnexpectedShape);
    expectNoList("data string", R"json({"object":"list","data":"a"})json", Status::UnexpectedShape);
    expectNoList("data number", R"json({"object":"list","data":1})json", Status::UnexpectedShape);

    expectNoList("object model", R"json({"object":"model","data":[{"id":"a"}]})json", Status::UnexpectedShape);
    expectNoList("object null", R"json({"object":null,"data":[{"id":"a"}]})json", Status::UnexpectedShape);
    expectNoList("object number", R"json({"object":5,"data":[{"id":"a"}]})json", Status::UnexpectedShape);
    expectNoList("object true", R"json({"object":true,"data":[{"id":"a"}]})json", Status::UnexpectedShape);
    expectNoList("object array", R"json({"object":["list"],"data":[{"id":"a"}]})json", Status::UnexpectedShape);
    expectNoList("object List (case)", R"json({"object":"List","data":[{"id":"a"}]})json", Status::UnexpectedShape);
    expectNoList("object list with a space", R"json({"object":"list ","data":[{"id":"a"}]})json",
                 Status::UnexpectedShape);
    expectNoList("object empty string", R"json({"object":"","data":[{"id":"a"}]})json", Status::UnexpectedShape);

    // Unknown fields are ignored; a missing object is not an envelope error (P6 decides).
    expectList("unknown fields ignored",
               R"json({"object":"list","data":[{"id":"a","extra":{"x":[1,2,{"y":null}]},"n":1.5e3}],"extra":[1],"z":"q"})json",
               {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("object absent",
               R"json({"data":[{"id":"a"}]})json", {"a"}, Kind::Unknown, Reason::ProfileUnrecognized, {1, 1, 0, 0});
    expectList("empty data is complete", R"json({"object":"list","data":[]})json", kNone, Kind::Complete, Reason::None,
               {0, 0, 0, 0});
}

void testDuplicateKeys()
{
    expectNoList("duplicate object key", R"json({"object":"list","object":"list","data":[]})json",
                 Status::UnexpectedShape);
    expectNoList("duplicate has_more with conflicting values",
                 R"json({"object":"list","data":[],"has_more":false,"has_more":true})json", Status::UnexpectedShape);
    expectNoList("duplicate has_more with the same value",
                 R"json({"object":"list","data":[],"has_more":false,"has_more":false})json", Status::UnexpectedShape);
    expectNoList("duplicate data key", R"json({"object":"list","data":[{"id":"a"}],"data":[]})json",
                 Status::UnexpectedShape);
    expectNoList("duplicate id key in an element", R"json({"object":"list","data":[{"id":"a","id":"b"}]})json",
                 Status::UnexpectedShape);
    expectNoList("duplicate key in an unknown nested object",
                 R"json({"object":"list","data":[{"id":"a"}],"x":{"k":1,"k":2}})json", Status::UnexpectedShape);
    expectNoList("duplicate key in an object inside an array",
                 R"json({"object":"list","data":[],"x":[{"k":1},{"k":1,"k":2}]})json", Status::UnexpectedShape);
    expectNoList("duplicate empty key", R"json({"object":"list","data":[],"x":{"":1,"":2}})json",
                 Status::UnexpectedShape);
    // Keys that differ only in spelling: the second key is written with a JSON escape for its first or last letter, so
    // after unescaping it equals the first. The wire bytes are verified, not trusted to the case name.
    {
        const std::string idEscaped = R"json({"object":"list","data":[{"id":"a",")json" + jsonEscape("0069") + R"json(d":"b"}]})json";
        check(wireHas(idEscaped, "0069") && idEscaped.find("\"id\":\"a\"") != std::string::npos,
              "fixture: the second id key really is written with an escape for i");
        expectNoList("duplicate id key, the second spelled with an escape", idEscaped, Status::UnexpectedShape);

        const std::string idEscapedFirst = R"json({"object":"list","data":[{")json" + jsonEscape("0069") + R"json(d":"a","id":"b"}]})json";
        check(wireHas(idEscapedFirst, "0069"), "fixture: the first id key is written with an escape");
        expectNoList("duplicate id key, the first spelled with an escape", idEscapedFirst, Status::UnexpectedShape);

        const std::string lastLetter = R"json({"object":"list","data":[{"id":"a","i)json" + jsonEscape("0064") + R"json(":"b"}]})json";
        check(wireHas(lastLetter, "0064"), "fixture: an id key with an escaped last letter");
        expectNoList("duplicate id key, escape for the last letter", lastLetter, Status::UnexpectedShape);

        const std::string dataEscaped = R"json({"object":"list","data":[{"id":"a"}],")json" + jsonEscape("0064") + R"json(ata":[]})json";
        check(wireHas(dataEscaped, "0064"), "fixture: the second data key is written with an escape");
        expectNoList("duplicate data key, the second spelled with an escape", dataEscaped, Status::UnexpectedShape);

        const std::string objectEscaped = R"json({"object":"list",")json" + jsonEscape("006f") + R"json(bject":"list","data":[]})json";
        check(wireHas(objectEscaped, "006f"), "fixture: the second object key is written with an escape");
        expectNoList("duplicate object key, the second spelled with an escape", objectEscaped, Status::UnexpectedShape);

        const std::string nested = R"json({"object":"list","data":[],"x":{"k":1,")json" + jsonEscape("006b") + R"json(":2}})json";
        check(wireHas(nested, "006b"), "fixture: a nested key written with an escape");
        expectNoList("duplicate nested key, the second spelled with an escape", nested, Status::UnexpectedShape);

        // Positive controls: an escaped spelling alone is the same key (the model is found), and a different key written
        // with an escape is not a duplicate.
        const std::string aloneEscaped = R"json({"object":"list","data":[{")json" + jsonEscape("0069") + R"json(d":"a"}]})json";
        check(wireHas(aloneEscaped, "0069"), "fixture: an escaped id key alone");
        expectList("an escaped id key alone is the id key", aloneEscaped, {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});

        const std::string differentKeys = R"json({"object":"list","data":[{"id":"a",")json" + jsonEscape("006f") + R"json(wned_by":"v","x":1}]})json";
        check(wireHas(differentKeys, "006f"), "fixture: an escaped owned_by key");
        expectList("different keys, one spelled with an escape", differentKeys, {"a"}, Kind::Complete, Reason::None,
                   {1, 1, 0, 0});
        const ParsedModelList owner = OpenAiModelListParser::parse(differentKeys);
        check(owner.models.size() == 1 && owner.models[0].ownedBy == std::optional<std::string>("v"),
              "an escaped owned_by key is read as owned_by");
    }
    expectNoList("duplicate key in an element after many good ones",
                 listBody(uniqueElements(600) + R"json(,{"id":"x","id":"y"})json"), Status::UnexpectedShape);

    // The same key in DIFFERENT objects is normal, and repeated models are normal de-duplication.
    expectList("same key in different objects",
               R"json({"object":"list","data":[{"id":"a","o":{"id":"x"}},{"id":"b","o":{"id":"x"}}],"o":{"id":"x"}})json",
               {"a", "b"}, Kind::Complete, Reason::None, {2, 2, 0, 0});
    expectList("models with equal ids are de-duplicated", R"json({"object":"list","data":[{"id":"a"},{"id":"a"}]})json",
               {"a"}, Kind::Complete, Reason::None, {2, 2, 1, 0});

    // A duplicate does not stop the validation: a broken rest is NotJson; the depth limit stops at once.
    expectNoList("duplicate key then a syntax error", R"json({"object":"list","data":[],"x":{"k":1,"k":2}} junk)json",
                 Status::NotJson);
    expectNoList("duplicate key then too deep",
                 R"json({"object":"list","data":[],"x":{"k":1,"k":2},"y":)json" + nestedArrays(70) + "}",
                 Status::ParseLimitReached);
}

void testNestingAndSize()
{
    const std::string head = R"json({"object":"list","data":[],"x":)json";
    // The root object counts as 1: 63 nested arrays below it make 64.
    expectList("depth 64 inside the root object", head + nestedArrays(63) + "}", kNone, Kind::Complete, Reason::None,
               {0, 0, 0, 0});
    expectNoList("depth 65 inside the root object", head + nestedArrays(64) + "}", Status::ParseLimitReached);
    expectNoList("root array of depth 64 is only a wrong shape", nestedArrays(64), Status::UnexpectedShape);
    expectNoList("root array of depth 65", nestedArrays(65), Status::ParseLimitReached);

    // Objects count as containers too: root(1) + data array(2) + element(3) + n nested objects.
    std::string nestedObjects61;
    for (int i = 0; i < 61; ++i) {
        nestedObjects61 += R"json({"k":)json";
    }
    nestedObjects61 += "1" + repeat("}", 61);
    expectList("element with 61 nested objects (depth 64)", listBody(R"json({"id":"a","x":)json" + nestedObjects61 + "}"),
               {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectNoList("element with 62 nested objects (depth 65)",
                 listBody(R"json({"id":"a","x":{"k":)json" + nestedObjects61 + "}}"), Status::ParseLimitReached);

    // Far too deep: stopped by the limit, not by the native stack, and it says nothing about the syntax.
    expectNoList("100000 opening brackets", repeat("[", 100000), Status::ParseLimitReached);
    expectNoList("one MiB of opening brackets", repeat("[", kModelListMaxBodyBytes), Status::ParseLimitReached);
    expectNoList("deep nesting hidden in the data tail",
                 head + "[" + repeat("[", 500000) + "]}", Status::ParseLimitReached);
    expectNoList("65 deep then junk", head + nestedArrays(64) + " junk", Status::ParseLimitReached);
    expectNoList("deep objects", repeat(R"json({"a":)json", 100000), Status::ParseLimitReached);

    // Body size: exactly 1 MiB is accepted (padded with JSON whitespace), one byte more never reaches the parser.
    const std::string valid = listBody(idElement("a"));
    std::string exact = valid + std::string(kModelListMaxBodyBytes - valid.size(), ' ');
    check(exact.size() == 1048576, "the exact-limit body really is 1 MiB");
    expectList("body of exactly 1 MiB", exact, {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    const std::string over = exact + " ";
    check(over.size() == 1048577, "the over-limit body really is 1 MiB + 1");
    expectNoList("body of 1 MiB + 1 (valid JSON)", over, Status::BodyTooLarge);
    expectNoList("body of 1 MiB + 1 (garbage)", std::string(kModelListMaxBodyBytes + 1, 'x'), Status::BodyTooLarge);
    expectNoList("body of exactly 1 MiB of garbage is judged by the parser", std::string(kModelListMaxBodyBytes, 'x'),
                 Status::NotJson);
    expectNoList("body of 1 MiB + 1 of brackets is judged by size first", repeat("[", kModelListMaxBodyBytes + 1),
                 Status::BodyTooLarge);

    // Length-aware: the view ends where the document ends, whatever follows in memory.
    const std::string withTail = valid + "garbage";
    const ParsedModelList prefix = OpenAiModelListParser::parse(std::string_view(withTail.data(), valid.size()));
    check(prefix.status == Status::ModelListOk && prefix.models.size() == 1,
          "a view that ends at the document end ignores the bytes after it");
    const ParsedModelList whole = OpenAiModelListParser::parse(withTail);
    check(whole.status == Status::NotJson, "the same memory as a whole body is not JSON");
    const ParsedModelList shorter = OpenAiModelListParser::parse(std::string_view(valid.data(), valid.size() - 1));
    check(shorter.status == Status::NotJson, "a view one byte short of the document is not JSON");
}

// A number the vendored library cannot represent as a finite double is a LOCAL limit of the parser, like the nesting
// depth: the grammar of 1e999 is fine, so it is not "not JSON". Nothing is published and the rest of the text is unknown.
void testNumberLimits()
{
    const std::string one = idElement("a");
    const std::vector<std::string> overflowing = {"1e999",  "-1e999",  "1E999",  "1e+999", "-1E+999",
                                                  "1.8e308", "-1.8e308", "1e400", "1" + std::string(400, '0'),
                                                  "-1" + std::string(400, '0')};
    for (const std::string& number : overflowing) {
        const std::string shown = describe(number);
        expectNoList("overflowing number " + shown + " in an unknown envelope field", listBody(one, "\"x\":" + number),
                     Status::ParseLimitReached);
        expectNoList("overflowing number " + shown + " in an unknown array", listBody(one, "\"x\":[1,{\"y\":" + number + "}]"),
                     Status::ParseLimitReached);
        expectNoList("overflowing number " + shown + " as a numeric id", listBody("{\"id\":" + number + "}"),
                     Status::ParseLimitReached);
        expectNoList("overflowing number " + shown + " as owned_by", listBody("{\"id\":\"a\",\"owned_by\":" + number + "}"),
                     Status::ParseLimitReached);
        expectNoList("overflowing number " + shown + " as has_more", listBody(one, "\"has_more\":" + number),
                     Status::ParseLimitReached);
        expectNoList("overflowing number " + shown + " in an unknown field of an element",
                     listBody("{\"id\":\"a\",\"n\":" + number + "}"), Status::ParseLimitReached);
        expectNoList("overflowing number " + shown + " in the unexamined tail after the entry cap",
                     listBody(uniqueElements(500) + ",{\"id\":\"z\",\"n\":" + number + "}"), Status::ParseLimitReached);
    }
    expectNoList("overflowing number as the whole body", "1e999", Status::ParseLimitReached);
    expectNoList("overflowing number in a top-level array", "[1e999]", Status::ParseLimitReached);

    // Finite numbers are controls: the same positions are accepted and ignored.
    for (const char* number : {"0", "-0", "0.0", "1e0", "1.5e3", "1e308", "-1e308", "1.7e308", "1e-999", "-1e-999",
                               "123456789012345678901234567890", "9007199254740993", "18446744073709551616"}) {
        expectList(std::string("finite number ") + number + " in an unknown field", listBody(one, std::string("\"x\":") + number),
                   {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
        expectList(std::string("finite number ") + number + " in an unknown field of an element",
                   listBody(std::string("{\"id\":\"a\",\"n\":") + number + "}"), {"a"}, Kind::Complete, Reason::None,
                   {1, 1, 0, 0});
    }
    expectList("a finite number as an id is a malformed element", listBody("{\"id\":1e308}"), kNone, Kind::Incomplete,
               Reason::MalformedElements, {1, 1, 0, 1});

    // Wrong number lexemes stay NotJson: they are syntax errors, not range limits.
    for (const char* number : {"1e", "1e+", "1e-", "NaN", "Infinity", "-Infinity", "-", "1.", ".5", "+1", "0x10", "01",
                               "1e1e1", "--1"}) {
        expectNoList(std::string("malformed number ") + number, listBody(one, std::string("\"x\":") + number),
                     Status::NotJson);
    }

    // The first local limit reached ends the parse; nothing after it is judged.
    const std::string head = R"json({"object":"list","data":[],"x":)json";
    expectNoList("duplicate key, then an overflowing number",
                 R"json({"object":"list","data":[],"x":{"k":1,"k":2},"y":1e999})json", Status::ParseLimitReached);
    expectNoList("overflowing number, then a duplicate key",
                 R"json({"object":"list","data":[],"y":1e999,"x":{"k":1,"k":2}})json", Status::ParseLimitReached);
    expectNoList("overflowing number, then junk", R"json({"object":"list","data":[],"y":1e999 junk)json",
                 Status::ParseLimitReached);
    expectNoList("overflowing number, then too deep", R"json({"object":"list","data":[],"y":1e999,"z":)json" + nestedArrays(70) + "}",
                 Status::ParseLimitReached);
    expectNoList("too deep, then an overflowing number", head + nestedArrays(70) + R"json(,"y":1e999})json",
                 Status::ParseLimitReached);
    expectNoList("a syntax error before an overflowing number", R"json({"object":"list","data":[],"x":nope,"y":1e999})json",
                 Status::NotJson);
    expectNoList("an overflowing number inside a duplicate-key object",
                 R"json({"object":"list","data":[],"x":{"k":1,"k":1e999}})json", Status::ParseLimitReached);

    // The status token is fixed and carries nothing of the number.
    const ParsedModelList limited = OpenAiModelListParser::parse(listBody(one, "\"x\":1e999"));
    const std::string token = modelListParseStatusToken(limited.status);
    check(token == "parse-limit-reached" && token.find("999") == std::string::npos,
          "the number-limit status is the fixed parse-limit-reached token");
}

void testSafeDiagnostics()
{
    const std::string marker = "SECRET-MARKER-Q7";
    const std::vector<std::pair<std::string, std::string>> bodies = {
        {"not json", "{\"" + marker + "\": nope"},
        {"wrong shape", "{\"" + marker + "\":1}"},
        {"duplicate key", "{\"" + marker + "\":1,\"" + marker + "\":2}"},
        {"too deep", "{\"" + marker + "\":" + nestedArrays(70) + "}"},
        {"too large", marker + std::string(kModelListMaxBodyBytes, 'x')},
    };
    for (const auto& [name, body] : bodies) {
        const ParsedModelList list = OpenAiModelListParser::parse(body);
        const std::string tokens = std::string(modelListParseStatusToken(list.status)) + "|" +
                                   completenessKindToken(list.completeness.kind) + "|" +
                                   completenessReasonToken(list.completeness.reason);
        check(tokens.find("SECRET") == std::string::npos && tokens.find("MARKER") == std::string::npos,
              name + ": the fixed tokens do not carry body content: " + tokens);
        check(list.models.empty(), name + ": nothing is published");
    }

    // Unknown keys and values never become part of a model.
    const ParsedModelList list = OpenAiModelListParser::parse(
        R"json({"object":"list","data":[{"id":"a","SECRET-MARKER-Q7":"x"}],"SECRET-MARKER-Q7":"y"})json");
    check(list.models.size() == 1 && list.models[0].apiModelId == "a" && !list.models[0].ownedBy.has_value(),
          "unknown keys are not copied into a model");
}

void testElementsMixed()
{
    expectList("mixed good and bad elements",
               listBody(R"json({"id":"a"},5,{"id":"b"},null,"x",[],{"id":""},{"id":"c"},{"nope":1},true)json"),
               {"a", "b", "c"}, Kind::Incomplete, Reason::MalformedElements, {10, 10, 0, 7});
    expectList("number element", listBody("5"), kNone, Kind::Incomplete, Reason::MalformedElements, {1, 1, 0, 1});
    expectList("null element", listBody("null"), kNone, Kind::Incomplete, Reason::MalformedElements, {1, 1, 0, 1});
    expectList("array element", listBody(R"json([{"id":"a"}])json"), kNone, Kind::Incomplete,
               Reason::MalformedElements, {1, 1, 0, 1});
    expectList("string element", listBody(R"json("a")json"), kNone, Kind::Incomplete, Reason::MalformedElements,
               {1, 1, 0, 1});
    expectList("object without id", listBody(R"json({"object":"model"})json"), kNone, Kind::Incomplete,
               Reason::MalformedElements, {1, 1, 0, 1});
    expectList("numeric id", listBody(R"json({"id":5})json"), kNone, Kind::Incomplete, Reason::MalformedElements,
               {1, 1, 0, 1});
    expectList("null id", listBody(R"json({"id":null})json"), kNone, Kind::Incomplete, Reason::MalformedElements,
               {1, 1, 0, 1});
    expectList("array id", listBody(R"json({"id":["a"]})json"), kNone, Kind::Incomplete, Reason::MalformedElements,
               {1, 1, 0, 1});
    expectList("object id", listBody(R"json({"id":{"a":1}})json"), kNone, Kind::Incomplete,
               Reason::MalformedElements, {1, 1, 0, 1});
    expectList("boolean id", listBody(R"json({"id":true})json"), kNone, Kind::Incomplete, Reason::MalformedElements,
               {1, 1, 0, 1});
    expectList("empty id", listBody(R"json({"id":""})json"), kNone, Kind::Incomplete, Reason::MalformedElements,
               {1, 1, 0, 1});
    expectList("all elements malformed publish an empty subset", listBody(R"json(1,2,"x")json"), kNone,
               Kind::Incomplete, Reason::MalformedElements, {3, 3, 0, 3});
    expectList("repeated malformed ids are each counted", listBody(R"json({"id":""},{"id":""})json"), kNone,
               Kind::Incomplete, Reason::MalformedElements, {2, 2, 0, 2});
}

void testIdContent()
{
    // Control bytes are checked AFTER JSON unescaping: ASCII C0 and DEL are refused, nothing else is.
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"escaped NUL", R"json(a\u0000b)json"}, {"escaped CR", R"json(a\rb)json"},
        {"escaped LF", R"json(a\nb)json"},      {"escaped TAB", R"json(a\tb)json"},
        {"escaped 0x1F", R"json(a\u001fb)json"}, {"escaped DEL", R"json(a\u007fb)json"},
        {"escaped BS", R"json(a\bb)json"},      {"escaped FF", R"json(a\fb)json"},
        {"escaped ESC", R"json(a\u001bb)json"}, {"only a NUL", R"json(\u0000)json"},
        {"leading control", R"json(\u0001a)json"}, {"trailing DEL", R"json(a\u007f)json"},
    };
    for (const auto& [name, id] : bad) {
        expectList("control id: " + name, listBody(idElement(id)), kNone, Kind::Incomplete, Reason::MalformedElements,
                   {1, 1, 0, 1});
    }

    // Accepted exactly as written, never trimmed or rewritten.
    expectList("a space is not a control byte", listBody(idElement(R"json(a b)json")), {"a b"}, Kind::Complete,
               Reason::None, {1, 1, 0, 0});
    expectList("spaces only are not trimmed away", listBody(idElement("   ")), {"   "}, Kind::Complete, Reason::None,
               {1, 1, 0, 0});
    expectList("surrounding spaces are kept", listBody(idElement(" a ")), {" a "}, Kind::Complete, Reason::None,
               {1, 1, 0, 0});
    expectList("escaped slash and quote are unescaped", listBody(idElement(R"json(a\/b\"c\\d)json")),
               {std::string("a/b\"c\\d")}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("C1 control U+0080 is not refused", listBody(idElement(R"json(a\u0080b)json")),
               {std::string("a") + "\xC2\x80" + "b"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("U+00A0 and U+2028 are not refused", listBody(idElement("a" + jsonEscape("00a0") + "b" + jsonEscape("2028") + "c")),
               {std::string("a") + "\xC2\xA0" + "b" + "\xE2\x80\xA8" + "c"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("a raw non-ASCII id is kept byte for byte", listBody(idElement("m" + kE2 + kEuro + kEmoji)),
               {"m" + kE2 + kEuro + kEmoji}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("a surrogate pair escape is one 4-byte character", listBody(idElement(jsonEscape("d83d") + jsonEscape("de00"))),
               {kEmoji}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("typical ids", listBody(idElement("llama3.2:latest") + "," + idElement("qwen3:8b") + "," +
                                       idElement("org/model-7B_Q4")),
               {"llama3.2:latest", "qwen3:8b", "org/model-7B_Q4"}, Kind::Complete, Reason::None, {3, 3, 0, 0});

    // Case and suffix matter.
    expectList("case and suffix are significant",
               listBody(idElement("a") + "," + idElement("A") + "," + idElement("a:latest") + "," + idElement(" a")),
               {"a", "A", "a:latest", " a"}, Kind::Complete, Reason::None, {4, 4, 0, 0});
}

void testIdLengths()
{
    expectList("id of 255 bytes", listBody(idElement(std::string(255, 'a'))), {std::string(255, 'a')}, Kind::Complete,
               Reason::None, {1, 1, 0, 0});
    expectList("id of 256 bytes", listBody(idElement(std::string(256, 'a'))), {std::string(256, 'a')}, Kind::Complete,
               Reason::None, {1, 1, 0, 0});
    expectList("id of 257 bytes", listBody(idElement(std::string(257, 'a'))), kNone, Kind::Incomplete,
               Reason::MalformedElements, {1, 1, 0, 1});

    // The limit is in BYTES after unescaping, not in characters and not in source length.
    expectList("128 two-byte characters (256 bytes)", listBody(idElement(repeat(kE2, 128))), {repeat(kE2, 128)},
               Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("128 two-byte characters and one byte (257 bytes)", listBody(idElement(repeat(kE2, 128) + "a")), kNone,
               Kind::Incomplete, Reason::MalformedElements, {1, 1, 0, 1});
    expectList("85 three-byte characters and one byte (256 bytes)", listBody(idElement(repeat(kEuro, 85) + "a")),
               {repeat(kEuro, 85) + "a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("86 three-byte characters (258 bytes)", listBody(idElement(repeat(kEuro, 86))), kNone, Kind::Incomplete,
               Reason::MalformedElements, {1, 1, 0, 1});
    expectList("64 four-byte characters (256 bytes)", listBody(idElement(repeat(kEmoji, 64))), {repeat(kEmoji, 64)},
               Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("64 four-byte characters and one byte (257 bytes)", listBody(idElement(repeat(kEmoji, 64) + "a")),
               kNone, Kind::Incomplete, Reason::MalformedElements, {1, 1, 0, 1});
    expectList("128 escaped two-byte characters (768 source bytes, 256 bytes)",
               listBody(idElement(repeat(jsonEscape("00e9"), 128))), {repeat(kE2, 128)}, Kind::Complete, Reason::None,
               {1, 1, 0, 0});
    expectList("129 escaped two-byte characters (258 bytes)", listBody(idElement(repeat(jsonEscape("00e9"), 129))),
               kNone, Kind::Incomplete, Reason::MalformedElements, {1, 1, 0, 1});
    expectList("64 escaped surrogate pairs (256 bytes)", listBody(idElement(repeat(jsonEscape("d83d") + jsonEscape("de00"), 64))),
               {repeat(kEmoji, 64)}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("65 escaped surrogate pairs (260 bytes)", listBody(idElement(repeat(jsonEscape("d83d") + jsonEscape("de00"), 65))),
               kNone, Kind::Incomplete, Reason::MalformedElements, {1, 1, 0, 1});
}

void testDuplicatesAndOwner()
{
    expectList("first duplicate keeps its owned_by",
               listBody(R"json({"id":"a","owned_by":"first"},{"id":"a","owned_by":"second"})json"), {"a"},
               Kind::Complete, Reason::None, {2, 2, 1, 0});
    {
        const ParsedModelList list = OpenAiModelListParser::parse(
            listBody(R"json({"id":"a","owned_by":"first"},{"id":"a","owned_by":"second"})json"));
        check(list.models.size() == 1 && list.models[0].ownedBy == std::optional<std::string>("first"),
              "the first owned_by survives a duplicate");
    }
    {
        const ParsedModelList list = OpenAiModelListParser::parse(listBody(R"json({"id":"a"},{"id":"a","owned_by":"x"})json"));
        check(list.models.size() == 1 && !list.models[0].ownedBy.has_value(),
              "a later owned_by does not fill in the first model");
    }
    expectList("duplicates among others keep the order",
               listBody(idElement("b") + "," + idElement("a") + "," + idElement("b") + "," + idElement("c") + "," +
                        idElement("a")),
               {"b", "a", "c"}, Kind::Complete, Reason::None, {5, 5, 2, 0});
    expectList("repeated string elements are malformed, not duplicates", listBody(R"json("a","a")json"), kNone,
               Kind::Incomplete, Reason::MalformedElements, {2, 2, 0, 2});
    expectList("duplicate ids that differ in case are not duplicates", listBody(idElement("a") + "," + idElement("A")),
               {"a", "A"}, Kind::Complete, Reason::None, {2, 2, 0, 0});

    // owned_by: an optional string up to 128 bytes; anything else is ignored and never makes the element malformed.
    const std::string owners128 = std::string(128, 'o');
    const std::string owners129 = std::string(129, 'o');
    const std::string body = listBody(
        R"json({"id":"absent"},{"id":"null","owned_by":null},{"id":"num","owned_by":5},{"id":"true","owned_by":true},)json"
        R"json({"id":"obj","owned_by":{"a":1}},{"id":"arr","owned_by":["x"]},{"id":"empty","owned_by":""},)json"
        R"json({"id":"s128","owned_by":")json" + owners128 + R"json("},{"id":"s129","owned_by":")json" + owners129 +
        R"json("},{"id":"m128","owned_by":")json" + repeat(kE2, 64) + R"json("},{"id":"m130","owned_by":")json" +
        repeat(kE2, 65) + R"json("},{"id":"user","owned_by":"user-1"})json");
    const ParsedModelList list = OpenAiModelListParser::parse(body);
    check(list.status == Status::ModelListOk && list.models.size() == 12, "owned_by: twelve models, none malformed");
    check(list.counts.malformed == 0 && list.completeness.kind == Kind::Complete, "owned_by: nothing is malformed");
    if (list.models.size() == 12) {
        const auto owner = [&](std::size_t i) { return list.models[i].ownedBy; };
        check(!owner(0).has_value(), "owned_by absent -> no owner");
        check(!owner(1).has_value(), "owned_by null -> no owner");
        check(!owner(2).has_value(), "owned_by number -> no owner");
        check(!owner(3).has_value(), "owned_by boolean -> no owner");
        check(!owner(4).has_value(), "owned_by object -> no owner");
        check(!owner(5).has_value(), "owned_by array -> no owner");
        check(owner(6) == std::optional<std::string>(""), "owned_by empty string is kept as given");
        check(owner(7) == std::optional<std::string>(owners128), "owned_by of 128 bytes is kept");
        check(!owner(8).has_value(), "owned_by of 129 bytes is ignored");
        check(owner(9) == std::optional<std::string>(repeat(kE2, 64)), "owned_by of 64 two-byte characters is kept");
        check(!owner(10).has_value(), "owned_by of 130 bytes is ignored");
        check(owner(11) == std::optional<std::string>("user-1"), "ordinary owned_by is kept");
    }
}

void testEntryCap()
{
    expectList("499 unique models", listBody(uniqueElements(499)), uniqueIds(499), Kind::Complete, Reason::None,
               {499, 499, 0, 0});
    expectList("exactly 500 unique models is not a cap", listBody(uniqueElements(500)), uniqueIds(500), Kind::Complete,
               Reason::None, {500, 500, 0, 0});
    expectList("501 unique models", listBody(uniqueElements(501)), uniqueIds(500), Kind::Incomplete, Reason::EntryCap,
               {501, 500, 0, 0}, true);
    expectList("600 unique models", listBody(uniqueElements(600)), uniqueIds(500), Kind::Incomplete, Reason::EntryCap,
               {600, 500, 0, 0}, true);

    // The tail past the cap is not looked at, even when it holds only duplicates or bad elements.
    expectList("500 unique then a duplicate tail", listBody(uniqueElements(500) + "," + idElement("m0")), uniqueIds(500),
               Kind::Incomplete, Reason::EntryCap, {501, 500, 0, 0}, true);
    expectList("500 unique then a malformed tail", listBody(uniqueElements(500) + ",5,null,{}"), uniqueIds(500),
               Kind::Incomplete, Reason::EntryCap, {503, 500, 0, 0}, true);
    expectList("500 unique then a mixed tail of 100", listBody(uniqueElements(500) + "," + repeat("5,", 99) + "5"),
               uniqueIds(500), Kind::Incomplete, Reason::EntryCap, {600, 500, 0, 0}, true);

    // Duplicates and malformed elements BEFORE the cap are examined; they do not themselves make a cap.
    expectList("a duplicate before the 500th model, no tail",
               listBody(idElement("m0") + "," + uniqueElements(500)), uniqueIds(500), Kind::Complete, Reason::None,
               {501, 501, 1, 0});
    expectList("a duplicate before the 500th model and one more model",
               listBody(idElement("m0") + "," + uniqueElements(501)), uniqueIds(500), Kind::Incomplete, Reason::EntryCap,
               {502, 501, 1, 0}, true);
    expectList("three malformed before 500 models, no tail", listBody("1,2,3," + uniqueElements(500)), uniqueIds(500),
               Kind::Incomplete, Reason::MalformedElements, {503, 503, 0, 3});
    expectList("three malformed before 500 models and a tail", listBody("1,2,3," + uniqueElements(501)), uniqueIds(500),
               Kind::Incomplete, Reason::EntryCap, {504, 503, 0, 3}, true);
    // 5, m0, m0 (duplicate), m1..m499, tail: 503 entries, 502 examined, 500 accepted, 1 duplicate, 1 malformed.
    expectList("cap with a mix before it",
               listBody("5," + idElement("m0") + "," + uniqueElements(500) + R"json(,{"id":"tail"})json"),
               uniqueIds(500), Kind::Incomplete, Reason::EntryCap, {503, 502, 1, 1}, true);

    // The cap outranks has_more:false, has_more:true, markers and malformed elements.
    expectList("cap with has_more:false", listBody(uniqueElements(600), R"json("has_more":false)json"), uniqueIds(500),
               Kind::Incomplete, Reason::EntryCap, {600, 500, 0, 0}, true);
    expectList("cap with has_more:true", listBody(uniqueElements(600), R"json("has_more":true)json"), uniqueIds(500),
               Kind::Incomplete, Reason::EntryCap, {600, 500, 0, 0}, true);
    expectList("cap with a conflicting next", listBody(uniqueElements(600), R"json("has_more":false,"next":"x")json"),
               uniqueIds(500), Kind::Incomplete, Reason::EntryCap, {600, 500, 0, 0}, true);
    expectList("cap with an ambiguous has_more", listBody(uniqueElements(600), R"json("has_more":null)json"),
               uniqueIds(500), Kind::Incomplete, Reason::EntryCap, {600, 500, 0, 0}, true);
    expectList("cap with a malformed element before it", listBody("5," + uniqueElements(501)), uniqueIds(500),
               Kind::Incomplete, Reason::EntryCap, {502, 501, 0, 1}, true);
    expectList("500 unique and has_more:false", listBody(uniqueElements(500), R"json("has_more":false)json"),
               uniqueIds(500), Kind::Complete, Reason::None, {500, 500, 0, 0});

    // The syntax guards still cover the part of the body that is not examined.
    expectNoList("syntax error in the unexamined tail", listBody(uniqueElements(500) + ",{\"id\":\"x\""),
                 Status::NotJson);
    expectNoList("broken JSON after a cap-sized list", listBody(uniqueElements(600)) + " junk", Status::NotJson);
    expectNoList("duplicate key in the unexamined tail", listBody(uniqueElements(500) + R"json(,{"id":"x","id":"y"})json"),
                 Status::UnexpectedShape);
    expectNoList("too deep in the unexamined tail",
                 listBody(uniqueElements(500) + R"json(,{"id":"x","d":)json" + nestedArrays(70) + "}"),
                 Status::ParseLimitReached);
}

void testCombinedTable()
{
    const std::string one = idElement("a");

    // Rows 1-3.
    expectList("row 1: one valid element", listBody(one), {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("row 2: one valid and one without id", listBody(one + R"json(,{"x":1})json"), {"a"}, Kind::Incomplete,
               Reason::MalformedElements, {2, 2, 0, 1});
    expectList("row 3: the same with has_more:false", listBody(one + R"json(,{"x":1})json", R"json("has_more":false)json"),
               {"a"}, Kind::Incomplete, Reason::MalformedElements, {2, 2, 0, 1});

    // Rows 4-5.
    expectList("row 4: cursor fields without has_more",
               R"json({"object":"list","data":[],"first_id":"x","last_id":"y"})json", kNone, Kind::Unknown,
               Reason::AmbiguousPagination, {0, 0, 0, 0});
    expectList("row 5: cursor fields with has_more:false",
               R"json({"object":"list","data":[],"first_id":"x","last_id":"y","has_more":false})json", kNone,
               Kind::Complete, Reason::None, {0, 0, 0, 0});
    expectList("first_id alone", listBody(one, R"json("first_id":"x")json"), {"a"}, Kind::Unknown,
               Reason::AmbiguousPagination, {1, 1, 0, 0});
    expectList("last_id alone", listBody(one, R"json("last_id":"y")json"), {"a"}, Kind::Unknown,
               Reason::AmbiguousPagination, {1, 1, 0, 0});
    expectList("first_id of any type counts", listBody(one, R"json("first_id":null)json"), {"a"}, Kind::Unknown,
               Reason::AmbiguousPagination, {1, 1, 0, 0});
    expectList("last_id number counts", listBody(one, R"json("last_id":7)json"), {"a"}, Kind::Unknown,
               Reason::AmbiguousPagination, {1, 1, 0, 0});
    expectList("cursor field with has_more:true is more", listBody(one, R"json("first_id":"x","has_more":true)json"),
               {"a"}, Kind::Incomplete, Reason::ServerSignalsMore, {1, 1, 0, 0});

    // Row 6: has_more that is present and not a boolean.
    for (const char* value : {R"json("false")json", "0", "null", "1", R"json("")json", "[]", "{}", R"json("true")json"}) {
        expectList(std::string("row 6: has_more:") + value, listBody(one, std::string(R"json("has_more":)json") + value),
                   {"a"}, Kind::Unknown, Reason::AmbiguousPagination, {1, 1, 0, 0});
    }

    // Row 7.
    expectList("row 7: has_more:true", listBody(one, R"json("has_more":true)json"), {"a"}, Kind::Incomplete,
               Reason::ServerSignalsMore, {1, 1, 0, 0});

    // Rows 8-9: each of the four recognised marker keys.
    for (const char* key : {"next", "next_page", "next_page_token", "next_cursor"}) {
        const std::string name = key;
        expectList("row 8: " + name + " without has_more", listBody(one, "\"" + name + "\":\"abc\""), {"a"},
                   Kind::Incomplete, Reason::ServerSignalsMore, {1, 1, 0, 0});
        expectList("row 8: " + name + " with has_more:null", listBody(one, "\"" + name + "\":\"abc\",\"has_more\":null"),
                   {"a"}, Kind::Incomplete, Reason::ServerSignalsMore, {1, 1, 0, 0});
        expectList("row 9: " + name + " with has_more:false",
                   listBody(one, "\"" + name + "\":\"abc\",\"has_more\":false"), {"a"}, Kind::Unknown,
                   Reason::ConflictingPagination, {1, 1, 0, 0});
        expectList("row 9: " + name + " with has_more:true", listBody(one, "\"" + name + "\":\"abc\",\"has_more\":true"),
                   {"a"}, Kind::Incomplete, Reason::ServerSignalsMore, {1, 1, 0, 0});
        // Row 10: empty string and null are not a signal.
        expectList("row 10: " + name + " empty", listBody(one, "\"" + name + "\":\"\""), {"a"}, Kind::Complete,
                   Reason::None, {1, 1, 0, 0});
        expectList("row 10: " + name + " null", listBody(one, "\"" + name + "\":null"), {"a"}, Kind::Complete,
                   Reason::None, {1, 1, 0, 0});
        // Row 11: any other type is ambiguous.
        for (const char* value : {"5", "{}", "true", "false", "[]", "1.5", R"json({"a":"b"})json", R"json(["x"])json"}) {
            expectList("row 11: " + name + ":" + value, listBody(one, "\"" + name + "\":" + value), {"a"},
                       Kind::Unknown, Reason::AmbiguousPagination, {1, 1, 0, 0});
        }
    }
    expectList("row 10: empty markers and has_more:false", listBody(one, R"json("next":"","next_page":null,"has_more":false)json"),
               {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});

    // Row 12 is in the entry-cap scenario. Rows 13-16.
    expectList("row 13: object absent", R"json({"data":[{"id":"a"}]})json", {"a"}, Kind::Unknown,
               Reason::ProfileUnrecognized, {1, 1, 0, 0});
    expectNoList("row 14: object model", R"json({"object":"model","data":[{"id":"a"}]})json", Status::UnexpectedShape);
    expectNoList("row 14: object 5", R"json({"object":5,"data":[{"id":"a"}]})json", Status::UnexpectedShape);
    expectNoList("row 15: data is not an array", R"json({"object":"list","data":"x"})json", Status::UnexpectedShape);
    expectNoList("row 15: top level is an array", R"json([{"id":"a"}])json", Status::UnexpectedShape);
    expectNoList("row 16: not JSON", "<html>502 Bad Gateway</html>", Status::NotJson);

    // Row 17 (body cap) is covered in the size scenario; row 18 (HTTP incomplete) is an L1-4b transport matter and is
    // deliberately NOT imitated with a truncated JSON here. Rows 19-21.
    expectList("row 19: duplicate models", listBody(idElement("a") + "," + idElement("a")), {"a"}, Kind::Complete,
               Reason::None, {2, 2, 1, 0});
    expectList("row 20: a string element", listBody(one + R"json(,"x")json"), {"a"}, Kind::Incomplete,
               Reason::MalformedElements, {2, 2, 0, 1});
    expectList("row 21: owned_by is not a string", listBody(R"json({"id":"a","owned_by":5})json"), {"a"}, Kind::Complete,
               Reason::None, {1, 1, 0, 0});

    // Not part of the profile: nested links, other spellings, fields of elements.
    expectList("links.next is not looked at", listBody(one, R"json("links":{"next":"http://x/y"})json"), {"a"},
               Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("a differently spelled key is not a marker", listBody(one, R"json("Next":"abc","NEXT":"abc","nextPage":"abc")json"),
               {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("pagination keys inside an element are not looked at",
               listBody(R"json({"id":"a","next":"x","has_more":true,"first_id":"q"})json"), {"a"}, Kind::Complete,
               Reason::None, {1, 1, 0, 0});
    expectList("other pagination-like top-level fields are ignored", listBody(one, R"json("total":900,"page":1,"has_next":true)json"),
               {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
}

void testPriorities()
{
    const std::string one = idElement("a");
    const std::string bad = one + ",5";  // one valid, one malformed

    // P2 above P4, P3 above P4, P4 above P5/P6.
    expectList("has_more:true above malformed", listBody(bad, R"json("has_more":true)json"), {"a"}, Kind::Incomplete,
               Reason::ServerSignalsMore, {2, 2, 0, 1});
    expectList("next+has_more:false above malformed", listBody(bad, R"json("next":"x","has_more":false)json"), {"a"},
               Kind::Unknown, Reason::ConflictingPagination, {2, 2, 0, 1});
    expectList("next without has_more above malformed", listBody(bad, R"json("next":"x")json"), {"a"},
               Kind::Incomplete, Reason::ServerSignalsMore, {2, 2, 0, 1});
    expectList("malformed above ambiguous has_more", listBody(bad, R"json("has_more":null)json"), {"a"},
               Kind::Incomplete, Reason::MalformedElements, {2, 2, 0, 1});
    expectList("malformed above an ambiguous marker", listBody(bad, R"json("next":5)json"), {"a"}, Kind::Incomplete,
               Reason::MalformedElements, {2, 2, 0, 1});
    expectList("malformed above cursor fields", listBody(bad, R"json("first_id":"x")json"), {"a"}, Kind::Incomplete,
               Reason::MalformedElements, {2, 2, 0, 1});
    expectList("malformed above object absent", R"json({"data":[{"id":"a"},5]})json", {"a"}, Kind::Incomplete,
               Reason::MalformedElements, {2, 2, 0, 1});

    // P5 above P6; P2/P3 above P6.
    expectList("ambiguous above object absent", R"json({"data":[{"id":"a"}],"has_more":"x"})json", {"a"}, Kind::Unknown,
               Reason::AmbiguousPagination, {1, 1, 0, 0});
    expectList("cursor fields above object absent", R"json({"data":[{"id":"a"}],"last_id":"a"})json", {"a"},
               Kind::Unknown, Reason::AmbiguousPagination, {1, 1, 0, 0});
    expectList("object absent with has_more:false", R"json({"data":[{"id":"a"}],"has_more":false})json", {"a"},
               Kind::Unknown, Reason::ProfileUnrecognized, {1, 1, 0, 0});
    expectList("has_more:true above object absent", R"json({"data":[{"id":"a"}],"has_more":true})json", {"a"},
               Kind::Incomplete, Reason::ServerSignalsMore, {1, 1, 0, 0});
    expectList("next above object absent", R"json({"data":[{"id":"a"}],"next_page":"2"})json", {"a"}, Kind::Incomplete,
               Reason::ServerSignalsMore, {1, 1, 0, 0});

    // P5 details.
    expectList("an ambiguous marker with has_more:false is still ambiguous", listBody(one, R"json("next":5,"has_more":false)json"),
               {"a"}, Kind::Unknown, Reason::AmbiguousPagination, {1, 1, 0, 0});
    expectList("cursor fields with has_more:false are complete", listBody(one, R"json("first_id":"x","has_more":false)json"),
               {"a"}, Kind::Complete, Reason::None, {1, 1, 0, 0});
    expectList("a non-empty marker above another marker's ambiguity", listBody(one, R"json("next":5,"next_page":"x")json"),
               {"a"}, Kind::Incomplete, Reason::ServerSignalsMore, {1, 1, 0, 0});
    expectList("the same with has_more:false", listBody(one, R"json("next":5,"next_page":"x","has_more":false)json"),
               {"a"}, Kind::Unknown, Reason::ConflictingPagination, {1, 1, 0, 0});
    expectList("ambiguous has_more and a marker", listBody(one, R"json("has_more":null,"next_cursor":"c")json"), {"a"},
               Kind::Incomplete, Reason::ServerSignalsMore, {1, 1, 0, 0});
    expectList("has_more:true with an empty marker", listBody(one, R"json("has_more":true,"next":"")json"), {"a"},
               Kind::Incomplete, Reason::ServerSignalsMore, {1, 1, 0, 0});
    expectList("an empty data array with has_more:true", listBody("", R"json("has_more":true)json"), kNone,
               Kind::Incomplete, Reason::ServerSignalsMore, {0, 0, 0, 0});
}

void testPresence()
{
    const std::vector<std::pair<std::string, std::string>> bodies = {
        {"complete", listBody(idElement("a") + "," + idElement("A") + "," + idElement("a:latest") + "," + idElement(" a"))},
        {"incomplete", listBody(idElement("a") + "," + idElement("A") + "," + idElement("a:latest") + "," + idElement(" a") + ",5")},
        {"unknown", listBody(idElement("a") + "," + idElement("A") + "," + idElement("a:latest") + "," + idElement(" a"),
                             R"json("has_more":null)json")},
    };
    const std::vector<Kind> kinds = {Kind::Complete, Kind::Incomplete, Kind::Unknown};
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const ParsedModelList list = OpenAiModelListParser::parse(bodies[i].second);
        const std::string name = "presence in a " + bodies[i].first + " list: ";
        check(list.listPublished && list.completeness.kind == kinds[i], name + "fixture has the intended completeness");
        for (const char* id : {"a", "A", "a:latest", " a"}) {
            check(OpenAiModelListParser::modelPresence(list, id) == ModelPresence::Listed,
                  name + "listed id " + describe(id) + " is Listed");
        }
        const ModelPresence missing = i == 0 ? ModelPresence::NotListed : ModelPresence::Unknown;
        for (const char* id : {"b", "a ", "A:latest", "a:LATEST", "", "a:", "\xC3\xA0"}) {
            check(OpenAiModelListParser::modelPresence(list, id) == missing,
                  name + "unlisted id " + describe(id) + " is " + modelPresenceToken(missing));
        }
    }

    const ParsedModelList emptyComplete = OpenAiModelListParser::parse(listBody(""));
    check(OpenAiModelListParser::modelPresence(emptyComplete, "a") == ModelPresence::NotListed,
          "an empty complete list: NotListed");
    check(OpenAiModelListParser::modelPresence(emptyComplete, "") == ModelPresence::NotListed,
          "an empty complete list: the empty id is NotListed too");

    for (const std::string& body : {std::string(""), std::string("nope"), std::string("[]"),
                                    std::string(R"json({"object":"model","data":[{"id":"a"}]})json"), nestedArrays(70),
                                    std::string(kModelListMaxBodyBytes + 1, ' ')}) {
        const ParsedModelList list = OpenAiModelListParser::parse(body);
        check(OpenAiModelListParser::modelPresence(list, "a") == ModelPresence::Unknown,
              "no list: presence is Unknown for " + describe(body));
    }

    // Hand-built results: nothing is derived from the status or from a list that is not published.
    ParsedModelList inconsistent;
    inconsistent.models.push_back(DiscoveredModel {"a", std::nullopt});
    inconsistent.completeness = {Kind::Complete, Reason::None};
    check(OpenAiModelListParser::modelPresence(inconsistent, "a") == ModelPresence::Unknown,
          "listPublished=false with models: a listed id is Unknown");
    check(OpenAiModelListParser::modelPresence(inconsistent, "b") == ModelPresence::Unknown,
          "listPublished=false with models: an unlisted id is Unknown");
    inconsistent.listPublished = true;
    check(OpenAiModelListParser::modelPresence(inconsistent, "a") == ModelPresence::Listed,
          "published: the listed id is Listed");
    check(OpenAiModelListParser::modelPresence(inconsistent, "b") == ModelPresence::NotListed,
          "published and Complete: the unlisted id is NotListed");
    inconsistent.completeness = {Kind::Incomplete, Reason::EntryCap};
    check(OpenAiModelListParser::modelPresence(inconsistent, "b") == ModelPresence::Unknown,
          "published and Incomplete: the unlisted id is Unknown");
    inconsistent.completeness = {Kind::Unknown, Reason::NoList};
    check(OpenAiModelListParser::modelPresence(inconsistent, "a") == ModelPresence::Listed,
          "published and Unknown: the listed id is Listed");
}

void testOwnership()
{
    auto body = std::make_unique<std::string>(listBody(R"json({"id":"alpha","owned_by":"vendor"},{"id":"beta"})json"));
    ParsedModelList list = OpenAiModelListParser::parse(*body);
    std::fill(body->begin(), body->end(), 'X');  // the parser kept no view into the input
    body.reset();
    check(list.status == Status::ModelListOk && list.models.size() == 2, "ownership: parsed before the input died");
    if (list.models.size() == 2) {
        check(list.models[0].apiModelId == "alpha" && list.models[0].ownedBy == std::optional<std::string>("vendor"),
              "ownership: the first model owns its strings");
        check(list.models[1].apiModelId == "beta" && !list.models[1].ownedBy.has_value(),
              "ownership: the second model owns its string");
    }
    check(OpenAiModelListParser::modelPresence(list, "alpha") == ModelPresence::Listed,
          "ownership: presence still works after the input is gone");

    // The result can be copied and moved and the original destroyed.
    ParsedModelList copy = list;
    list = ParsedModelList {};
    check(copy.models.size() == 2 && copy.models[0].apiModelId == "alpha", "ownership: a copy outlives the original");
}

}  // namespace

int main()
{
    testDefaultState();
    testTokens();
    testBodyNotJson();
    testEnvelope();
    testDuplicateKeys();
    testNestingAndSize();
    testNumberLimits();
    testSafeDiagnostics();
    testElementsMixed();
    testIdContent();
    testIdLengths();
    testDuplicatesAndOwner();
    testEntryCap();
    testCombinedTable();
    testPriorities();
    testPresence();
    testOwnership();

    std::cout << "[openai-model-list-parser] checks=" << checks << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
