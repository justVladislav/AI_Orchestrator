// L1-5b: the pure safe projection of a model-discovery outcome (ModelDiscoveryView). No Qt, no threads, no I/O. Every expected
// value is written by hand as literal bytes (a byte list per sequence), never computed by the code under test.
//
// What is proved: the display sanitiser (one U+FFFD per malformed byte, the replaced code points, the 128-byte limit with the
// three-byte marker, whole code points only); the CLOSED set of error codes and their fixed sentences; the Report/Error
// projection with literal expected fields; that diagnostic text (Error::message, an unknown code) never reaches a view while
// server data (ids, owned_by, URL) reaches it only in the allowed form; that the exact id bytes live only in rawModelIds.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/application/providers/ModelDiscoveryView.hpp"

#include <cstdio>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

using namespace ai::application;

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

std::string bytes(std::initializer_list<unsigned char> list)
{
    return std::string(list.begin(), list.end());
}

const std::string kFffd = bytes({0xEF, 0xBF, 0xBD});   // U+FFFD

std::string repeat(const std::string& unit, std::size_t count)
{
    std::string out;
    for (std::size_t i = 0; i < count; ++i) out += unit;
    return out;
}

std::string show(const std::string& text)
{
    std::string out;
    char buffer[8];
    for (unsigned char c : text) {
        std::snprintf(buffer, sizeof buffer, "%02X ", c);
        out += buffer;
    }
    return out;
}

void expectDisplay(const std::string& input, const std::string& expected, const std::string& what)
{
    const std::string actual = sanitizeForDisplay(input);
    check(actual == expected, what + ": expected [" + show(expected) + "] got [" + show(actual) + "]");
    check(actual.size() <= 128, what + ": the display is at most 128 bytes, got " + std::to_string(actual.size()));
}

// ---- sanitiser -----------------------------------------------------------------------------------------------------

void sanitiserBasics()
{
    expectDisplay("", "", "empty stays empty");
    expectDisplay("abc", "abc", "plain ASCII");
    expectDisplay("llama3.1:8b", "llama3.1:8b", "an ordinary model id");
    expectDisplay(std::string("a\x01" "b\x1F" "c\x7F" "d"), "a" + kFffd + "b" + kFffd + "c" + kFffd + "d", "C0 and DEL");
    expectDisplay(std::string("a\0b", 3), "a" + kFffd + "b", "an embedded NUL");
    expectDisplay(std::string("line1\nline2\r\tend"), "line1" + kFffd + "line2" + kFffd + kFffd + "end", "newline, CR and tab are controls");
    expectDisplay(bytes({0xC2, 0x85}), kFffd, "C1 U+0085");
    expectDisplay(bytes({0xC2, 0x9F}), kFffd, "C1 U+009F");
    expectDisplay(bytes({0xC2, 0xA0}), bytes({0xC2, 0xA0}), "U+00A0 (no-break space) is not replaced");
    expectDisplay(bytes({0xC2, 0x80}), kFffd, "C1 U+0080");
}

void sanitiserReplacedSet()
{
    struct Item {
        const char* name;
        std::string sequence;
    };
    const std::vector<Item> replaced = {
        {"U+061C", bytes({0xD8, 0x9C})},          {"U+200E", bytes({0xE2, 0x80, 0x8E})},
        {"U+200F", bytes({0xE2, 0x80, 0x8F})},    {"U+2028", bytes({0xE2, 0x80, 0xA8})},
        {"U+2029", bytes({0xE2, 0x80, 0xA9})},    {"U+202A", bytes({0xE2, 0x80, 0xAA})},
        {"U+202B", bytes({0xE2, 0x80, 0xAB})},    {"U+202C", bytes({0xE2, 0x80, 0xAC})},
        {"U+202D", bytes({0xE2, 0x80, 0xAD})},    {"U+202E", bytes({0xE2, 0x80, 0xAE})},
        {"U+2066", bytes({0xE2, 0x81, 0xA6})},    {"U+2067", bytes({0xE2, 0x81, 0xA7})},
        {"U+2068", bytes({0xE2, 0x81, 0xA8})},    {"U+2069", bytes({0xE2, 0x81, 0xA9})},
        {"U+FEFF", bytes({0xEF, 0xBB, 0xBF})},
    };
    for (const Item& item : replaced) expectDisplay("x" + item.sequence + "y", "x" + kFffd + "y", std::string("replaced ") + item.name);

    const std::vector<Item> kept = {
        {"U+061B", bytes({0xD8, 0x9B})},          {"U+200B", bytes({0xE2, 0x80, 0x8B})},
        {"U+200D", bytes({0xE2, 0x80, 0x8D})},    {"U+2027", bytes({0xE2, 0x80, 0xA7})},
        {"U+202F", bytes({0xE2, 0x80, 0xAF})},    {"U+2065", bytes({0xE2, 0x81, 0xA5})},
        {"U+206A", bytes({0xE2, 0x81, 0xAA})},    {"U+FEFE", bytes({0xEF, 0xBB, 0xBE})},
        {"U+00E9", bytes({0xC3, 0xA9})},          {"U+20AC", bytes({0xE2, 0x82, 0xAC})},
        {"U+1F600", bytes({0xF0, 0x9F, 0x98, 0x80})},
        {"U+D7FF", bytes({0xED, 0x9F, 0xBF})},    {"U+E000", bytes({0xEE, 0x80, 0x80})},
        {"U+10FFFF", bytes({0xF4, 0x8F, 0xBF, 0xBF})},
    };
    for (const Item& item : kept) expectDisplay("x" + item.sequence + "y", "x" + item.sequence + "y", std::string("kept ") + item.name);
}

void sanitiserMalformed()
{
    expectDisplay(bytes({'A', 0xFF, 'B'}), "A" + kFffd + "B", "0xFF is never valid");
    expectDisplay(bytes({0x80}), kFffd, "a lone continuation byte");
    expectDisplay(bytes({'a', 0xC3}), "a" + kFffd, "a truncated 2-byte sequence at the end");
    expectDisplay(bytes({0xC0, 0x80}), kFffd + kFffd, "overlong 2-byte form: one U+FFFD per byte");
    expectDisplay(bytes({0xC1, 0xBF}), kFffd + kFffd, "overlong 2-byte form C1 BF");
    expectDisplay(bytes({0xED, 0xA0, 0x80}), kFffd + kFffd + kFffd, "a surrogate U+D800: three bytes, three U+FFFD");
    expectDisplay(bytes({0xF4, 0x90, 0x80, 0x80}), repeat(kFffd, 4), "above U+10FFFF");
    expectDisplay(bytes({0xF0, 0x80, 0x80, 0x80}), repeat(kFffd, 4), "overlong 4-byte form");
    expectDisplay(bytes({0xE0, 0x80, 0x80}), repeat(kFffd, 3), "overlong 3-byte form");
    expectDisplay(bytes({0xE2, 0x82}), kFffd + kFffd, "a truncated 3-byte sequence at the end");
    expectDisplay(bytes({0xE2, 0x82, 'x'}), kFffd + kFffd + "x", "a truncated 3-byte sequence before ASCII");
    expectDisplay(bytes({0xF0, 0x9F, 0x98}), repeat(kFffd, 3), "a truncated 4-byte sequence at the end");
    expectDisplay(bytes({0xF5, 0x80, 0x80, 0x80}), repeat(kFffd, 4), "lead 0xF5 is never valid");
}

void sanitiserLimit()
{
    const std::string euro = bytes({0xE2, 0x82, 0xAC});         // 3 bytes
    const std::string eacute = bytes({0xC3, 0xA9});             // 2 bytes
    const std::string grin = bytes({0xF0, 0x9F, 0x98, 0x80});   // 4 bytes

    expectDisplay(repeat("a", 127), repeat("a", 127), "127 bytes unchanged");
    expectDisplay(repeat("a", 128), repeat("a", 128), "128 bytes unchanged");
    expectDisplay(repeat("a", 129), repeat("a", 125) + "...", "129 bytes: 125 + marker");
    expectDisplay(repeat("a", 300), repeat("a", 125) + "...", "300 bytes: 125 + marker");

    expectDisplay(repeat(eacute, 64), repeat(eacute, 64), "64 two-byte code points (128 bytes) unchanged");
    expectDisplay(repeat(eacute, 65), repeat(eacute, 62) + "...", "65 two-byte code points: 62 whole code points (124 bytes) + marker");
    expectDisplay(repeat(euro, 42), repeat(euro, 42), "42 three-byte code points (126 bytes) unchanged");
    expectDisplay(repeat(euro, 43), repeat(euro, 41) + "...", "43 three-byte code points: 41 (123 bytes) + marker");
    expectDisplay(repeat(grin, 32), repeat(grin, 32), "32 four-byte code points (128 bytes) unchanged");
    expectDisplay(repeat(grin, 33), repeat(grin, 31) + "...", "33 four-byte code points: 31 (124 bytes) + marker");

    expectDisplay(repeat("a", 125) + euro, repeat("a", 125) + euro, "125 + a 3-byte code point is exactly 128: unchanged");
    expectDisplay(repeat("a", 126) + euro, repeat("a", 125) + "...", "126 + 3 = 129: the prefix stops before the 126th byte");
    expectDisplay(repeat("a", 123) + euro + "bbb", repeat("a", 123) + "...", "the 3-byte code point would end at byte 126 > 125");
    expectDisplay(repeat("a", 123) + euro + "bb", repeat("a", 123) + euro + "bb", "123 + 3 + 2 = 128: unchanged");

    expectDisplay(repeat(std::string(1, '\x01'), 42), repeat(kFffd, 42), "42 replaced controls are 126 bytes: unchanged");
    expectDisplay(repeat(std::string(1, '\x01'), 43), repeat(kFffd, 41) + "...", "43 replaced controls are 129 bytes: 41 + marker");
    expectDisplay(repeat(bytes({0xFF}), 60), repeat(kFffd, 41) + "...", "60 malformed bytes are 180 bytes of U+FFFD: 41 + marker");
}

// ---- closed codes --------------------------------------------------------------------------------------------------

void closedCodes()
{
    const std::vector<std::string> closed = {
        "provider.not_found",      "provider.config_busy",      "provider.config_changed",    "provider.unsupported_kind",
        "credential.unavailable",  "credential.missing",        "credential.invalid",         "provider_runtime.unavailable",
        "provider.storage_error",  "provider.thread_start_failed", "provider.request_id_exhausted", "provider.unexpected_failure",
    };
    for (const std::string& code : closed) check(closedErrorCode(code) == code, "closed code passes unchanged: " + code);

    check(closedErrorCode("persistence.write_failed") == "provider.storage_error", "persistence.* is a storage error");
    check(closedErrorCode("storage.unavailable") == "provider.storage_error", "storage.* is a storage error");
    check(closedErrorCode("persistence.") == "provider.storage_error", "the bare prefix persistence. is a storage error");
    check(closedErrorCode("persistenceX") == "provider.unexpected_failure", "a near miss of the prefix is unexpected");
    check(closedErrorCode("") == "provider.unexpected_failure", "the empty code is unexpected");
    check(closedErrorCode("foo.bar") == "provider.unexpected_failure", "an unknown code is unexpected");
    check(closedErrorCode("SENTINEL-CODE-ZZZ") == "provider.unexpected_failure", "an unknown code is never echoed");

    check(std::string(closedErrorText("provider.not_found")) == "The provider was not found.", "text: not_found");
    check(std::string(closedErrorText("provider.config_busy")) == "The provider's settings are being changed. Try again.", "text: config_busy");
    check(std::string(closedErrorText("provider.config_changed")) == "The provider's settings changed. Check again.", "text: config_changed");
    check(std::string(closedErrorText("provider.unsupported_kind")) == "This provider kind cannot be checked.", "text: unsupported_kind");
    check(std::string(closedErrorText("credential.unavailable")) == "The stored credential could not be read.", "text: credential.unavailable");
    check(std::string(closedErrorText("credential.missing")) == "No credential is stored for this provider.", "text: credential.missing");
    check(std::string(closedErrorText("credential.invalid")) == "The stored credential cannot be used.", "text: credential.invalid");
    check(std::string(closedErrorText("provider_runtime.unavailable")) == "Connection checks are not available in this build.", "text: runtime unavailable");
    check(std::string(closedErrorText("provider.storage_error")) == "The provider settings could not be read.", "text: storage");
    check(std::string(closedErrorText("provider.thread_start_failed")) == "The check could not be started.", "text: thread start");
    check(std::string(closedErrorText("provider.request_id_exhausted")) == "No more checks can be started in this session.", "text: id exhausted");
    check(std::string(closedErrorText("provider.unexpected_failure")) == "The check failed unexpectedly.", "text: unexpected");
    check(std::string(closedErrorText("not-a-code")) == "The check failed unexpectedly.", "text: an unknown input gets the unexpected sentence");

    const ConnectionOutcomeView view = makeErrorView("persistence.read_failed");
    check(view.state == ConnectionState::Error && view.errorCode == "provider.storage_error" &&
              view.errorText == "The provider settings could not be read.",
          "makeErrorView maps through the closed set");
    check(view.models.empty() && view.rawModelIds.empty() && view.reachability.empty(), "an error view carries no report fields");

    check(std::string(connectionStateToken(ConnectionState::NotChecked)) == "not_checked", "token not_checked");
    check(std::string(connectionStateToken(ConnectionState::Checking)) == "checking", "token checking");
    check(std::string(connectionStateToken(ConnectionState::Cancelling)) == "cancelling", "token cancelling");
    check(std::string(connectionStateToken(ConnectionState::Report)) == "report", "token report");
    check(std::string(connectionStateToken(ConnectionState::Error)) == "error", "token error");
    check(std::string(connectionStateToken(ConnectionState::Stale)) == "stale", "token stale");
    check(std::string(connectionStateToken(ConnectionState::Busy)) == "busy", "token busy");
    check(std::string(connectionStateToken(ConnectionState::Cancelled)) == "cancelled", "token cancelled");
}

// ---- projection ----------------------------------------------------------------------------------------------------

std::vector<std::string> allStrings(const ConnectionOutcomeView& view)
{
    std::vector<std::string> all = {view.errorCode, view.errorText, view.reachability, view.verdict, view.safeMessage,
        view.completenessKind, view.completenessReason, view.checkedUrlDisplay.value_or(""), view.redirectOriginDisplay.value_or(""),
        view.transportCause.value_or("")};
    for (const ModelRowView& row : view.models) {
        all.push_back(row.display);
        all.push_back(row.ownedByDisplay.value_or(""));
    }
    for (const std::string& raw : view.rawModelIds) all.push_back(raw);
    return all;
}

bool anyContains(const std::vector<std::string>& strings, const std::string& needle)
{
    for (const std::string& text : strings) {
        if (text.find(needle) != std::string::npos) return true;
    }
    return false;
}

bool hasControlOrMalformed(const std::string& text)
{
    for (unsigned char c : text) {
        if (c < 0x20 || c == 0x7F) return true;
    }
    return false;
}

void projectReport()
{
    ModelDiscoveryReport report;
    report.providerId = "p-1";
    report.epoch = 7;
    report.reachability = Reachability::Reachable;
    report.verdict = ProtocolVerdict::ModelListOk;
    report.transportCause = TransportCause::None;
    report.httpStatus = 200;
    report.list.status = ModelListParseStatus::ModelListOk;
    report.list.listPublished = true;
    const std::string weirdId = std::string("be") + '\x01' + "ta" + bytes({0xFF}) + "!";
    report.list.models.push_back(DiscoveredModel {"alpha", std::string("vendor")});
    report.list.models.push_back(DiscoveredModel {weirdId, std::nullopt});
    report.list.models.push_back(DiscoveredModel {repeat("z", 200), std::string("own") + bytes({0xE2, 0x80, 0xAE}) + "er"});
    report.list.completeness = {CompletenessKind::Incomplete, CompletenessReason::ServerSignalsMore};
    report.list.counts.entries = 3;
    report.list.counts.examined = 3;
    report.list.counts.accepted = 3;
    report.checkedUrl = std::string("http://127.0.0.1:11434/v1/models");
    report.redirectOrigin = std::string("http://[::1]:8080") + '\x07';
    report.requestsSubmitted = 1;
    report.elapsed = std::chrono::milliseconds(42);

    const ConnectionOutcomeView view = projectDiscoveryResult(ai::common::Result<ModelDiscoveryReport>::ok(report));
    check(view.state == ConnectionState::Report, "report: state");
    check(view.reachability == "reachable" && view.verdict == "model-list-ok", "report: tokens");
    check(view.transportCause == std::optional<std::string>("none"), "report: transport cause none");
    check(view.httpStatus == 200, "report: http status");
    check(view.safeMessage == "The server returned a list of models.", "report: the fixed sentence");
    check(view.listPublished && view.modelCount == 3, "report: published list of three");
    check(view.completenessKind == "incomplete" && view.completenessReason == "server-signals-more", "report: completeness tokens");
    check(view.models.size() == 3 && view.rawModelIds.size() == 3, "report: three rows and three raw ids");
    if (view.models.size() == 3 && view.rawModelIds.size() == 3) {
        check(view.models[0].display == "alpha" && view.models[0].ownedByDisplay == std::optional<std::string>("vendor"), "row 0 plain");
        check(view.models[1].display == "be" + kFffd + "ta" + kFffd + "!" && !view.models[1].ownedByDisplay.has_value(),
            "row 1: the control and the malformed byte are replaced, no owner");
        check(view.models[2].display == repeat("z", 125) + "...", "row 2: a 200-byte id is cut to 125 + marker");
        check(view.models[2].ownedByDisplay == std::optional<std::string>("own" + kFffd + "er"), "row 2: the bidi override in owned_by is replaced");
        check(view.rawModelIds[0] == "alpha" && view.rawModelIds[1] == weirdId && view.rawModelIds[2] == repeat("z", 200),
            "report: the raw ids are the exact server bytes, in order");
        check(!hasControlOrMalformed(view.models[1].display), "row 1 display holds no control byte");
    }
    check(view.checkedUrlDisplay == std::optional<std::string>("http://127.0.0.1:11434/v1/models"), "report: checked url");
    check(view.redirectOriginDisplay == std::optional<std::string>("http://[::1]:8080" + kFffd), "report: the control in the origin is replaced");
    check(view.requestsSubmitted == 1 && view.elapsedMs == 42, "report: counters");
    check(!view.refusal.has_value() && view.requestId == 0 && view.errorCode.empty(), "report: no refusal, no id, no error");
}

void projectOtherReports()
{
    ModelDiscoveryReport notJson;
    notJson.reachability = Reachability::Reachable;
    notJson.verdict = ProtocolVerdict::NotJson;
    notJson.httpStatus = 200;
    notJson.transportCause = TransportCause::None;
    const ConnectionOutcomeView a = projectDiscoveryResult(ai::common::Result<ModelDiscoveryReport>::ok(notJson));
    check(a.state == ConnectionState::Report && a.verdict == "not-json", "no list: still a report, with the verdict");
    check(!a.listPublished && a.modelCount == 0 && a.models.empty() && a.rawModelIds.empty(), "no list: nothing published");
    check(a.completenessKind == "unknown" && a.completenessReason == "no-list", "no list: unknown / no-list");
    check(a.safeMessage == "The server's answer is not usable JSON.", "no list: fixed sentence");

    ModelDiscoveryReport empty;
    empty.reachability = Reachability::Reachable;
    empty.verdict = ProtocolVerdict::ModelListOk;
    empty.list.status = ModelListParseStatus::ModelListOk;
    empty.list.listPublished = true;
    empty.list.completeness = {CompletenessKind::Complete, CompletenessReason::None};
    const ConnectionOutcomeView b = projectDiscoveryResult(ai::common::Result<ModelDiscoveryReport>::ok(empty));
    check(b.listPublished && b.modelCount == 0 && b.models.empty() && b.rawModelIds.empty(), "empty published list: zero models, still published");
    check(b.completenessKind == "complete" && b.completenessReason == "none", "empty published list: complete / none");

    ModelDiscoveryReport down;
    down.reachability = Reachability::ConnectFailed;
    down.verdict = ProtocolVerdict::NotChecked;
    down.transportCause = TransportCause::ConnectFailed;
    down.nativeCurlCode = 7;
    const ConnectionOutcomeView c = projectDiscoveryResult(ai::common::Result<ModelDiscoveryReport>::ok(down));
    check(c.state == ConnectionState::Report && c.reachability == "connect-failed" && c.verdict == "not-checked" &&
              c.transportCause == std::optional<std::string>("connect-failed"),
        "unreachable: a report with tokens, not an error");
    check(c.httpStatus == 0 && !c.checkedUrlDisplay.has_value() && !c.redirectOriginDisplay.has_value(), "unreachable: no status, no urls");

    ModelDiscoveryReport noCause;
    noCause.reachability = Reachability::Cancelled;
    const ConnectionOutcomeView d = projectDiscoveryResult(ai::common::Result<ModelDiscoveryReport>::ok(noCause));
    check(!d.transportCause.has_value() && d.reachability == "cancelled", "a report without a transport cause shows none");
}

void projectError()
{
    const std::string secretMessage = "SECRET-MESSAGE-PROJECTION";
    const ConnectionOutcomeView known = projectDiscoveryResult(
        ai::common::Result<ModelDiscoveryReport>::failure({"credential.missing", secretMessage}));
    check(known.state == ConnectionState::Error && known.errorCode == "credential.missing" &&
              known.errorText == "No credential is stored for this provider.",
        "error: closed code and fixed sentence");
    check(known.reachability.empty() && known.models.empty() && known.rawModelIds.empty() && !known.checkedUrlDisplay.has_value(),
        "error: no report fields");
    check(!anyContains(allStrings(known), secretMessage), "error: the message of the failure is never copied");

    const ConnectionOutcomeView unknown = projectDiscoveryResult(
        ai::common::Result<ModelDiscoveryReport>::failure({"SENTINEL-CODE-ZZZ", secretMessage}));
    check(unknown.errorCode == "provider.unexpected_failure" && unknown.errorText == "The check failed unexpectedly.",
        "error: an unknown code becomes the unexpected failure");
    check(!anyContains(allStrings(unknown), "SENTINEL-CODE-ZZZ") && !anyContains(allStrings(unknown), secretMessage),
        "error: neither the unknown code nor the message is echoed");

    const ConnectionOutcomeView storage = projectDiscoveryResult(
        ai::common::Result<ModelDiscoveryReport>::failure({"persistence.read_failed", secretMessage}));
    check(storage.errorCode == "provider.storage_error" && !anyContains(allStrings(storage), secretMessage), "error: a storage code is mapped, text not echoed");
}

void sentinelPolicy()
{
    // Class (b): server data is allowed in the allowed fields only; class (a): diagnostic sentinels nowhere.
    ModelDiscoveryReport report;
    report.reachability = Reachability::Reachable;
    report.verdict = ProtocolVerdict::ModelListOk;
    report.list.listPublished = true;
    report.list.completeness = {CompletenessKind::Complete, CompletenessReason::None};
    const std::string serverId = std::string("srv") + '\x02' + "id" + bytes({0xE2, 0x80, 0xAE});
    report.list.models.push_back(DiscoveredModel {serverId, std::nullopt});
    report.list.counts.accepted = 1;
    report.safeMessage = "DIAGNOSTIC-SENTINEL-IN-REPORT-MESSAGE";   // the report's own safeMessage is not copied either
    const ConnectionOutcomeView view = projectDiscoveryResult(ai::common::Result<ModelDiscoveryReport>::ok(report));
    check(!anyContains(allStrings(view), "DIAGNOSTIC-SENTINEL-IN-REPORT-MESSAGE"), "policy: the report's free-text safeMessage is replaced by the fixed sentence");
    check(view.rawModelIds.size() == 1 && view.rawModelIds[0] == serverId, "policy: server data is in rawModelIds, exactly");
    check(view.models.size() == 1 && view.models[0].display == "srv" + kFffd + "id" + kFffd, "policy: and only in sanitised form in display");
    int rawHits = 0;
    for (const std::string& text : allStrings(view)) {
        if (text.find(serverId) != std::string::npos) ++rawHits;
    }
    check(rawHits == 1, "policy: the exact server bytes appear in exactly one field (rawModelIds)");
}

}  // namespace

int main()
{
    try {
        sanitiserBasics();
        sanitiserReplacedSet();
        sanitiserMalformed();
        sanitiserLimit();
        closedCodes();
        projectReport();
        projectOtherReports();
        projectError();
        sentinelPolicy();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        std::cout << "checks=" << checks << " failures=" << failures << '\n';
        return 3;
    }
    std::cout << "checks=" << checks << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
