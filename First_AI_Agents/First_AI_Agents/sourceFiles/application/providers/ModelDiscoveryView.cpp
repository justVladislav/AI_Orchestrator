#include "ai/application/providers/ModelDiscoveryView.hpp"

#include <array>
#include <cstring>

namespace ai::application {

namespace {

constexpr std::size_t kDisplayMaxBytes = 128;
constexpr std::size_t kDisplayPrefixBytes = 125;   // leaves room for the three-byte marker "..."
constexpr const char* kReplacement = "\xEF\xBF\xBD";   // U+FFFD

bool startsWith(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

bool isContinuation(unsigned char byte, unsigned char low = 0x80, unsigned char high = 0xBF)
{
    return byte >= low && byte <= high;
}

// Decodes ONE well-formed UTF-8 sequence starting at `at`. Returns its length (1-4) and the code point, or 0 when the
// bytes at `at` do not start a well-formed sequence (overlong forms, surrogates, > U+10FFFF and truncated sequences all
// count as malformed).
std::size_t decodeAt(std::string_view text, std::size_t at, char32_t& codePoint)
{
    const unsigned char lead = static_cast<unsigned char>(text[at]);
    const std::size_t left = text.size() - at;
    auto byteAt = [&](std::size_t offset) { return static_cast<unsigned char>(text[at + offset]); };

    if (lead < 0x80) {
        codePoint = lead;
        return 1;
    }
    if (lead >= 0xC2 && lead <= 0xDF) {
        if (left < 2 || !isContinuation(byteAt(1))) return 0;
        codePoint = (static_cast<char32_t>(lead & 0x1F) << 6) | (byteAt(1) & 0x3F);
        return 2;
    }
    if (lead >= 0xE0 && lead <= 0xEF) {
        if (left < 3) return 0;
        unsigned char lowSecond = 0x80;
        unsigned char highSecond = 0xBF;
        if (lead == 0xE0) lowSecond = 0xA0;        // no overlong forms
        else if (lead == 0xED) highSecond = 0x9F;  // no surrogates
        if (!isContinuation(byteAt(1), lowSecond, highSecond) || !isContinuation(byteAt(2))) return 0;
        codePoint = (static_cast<char32_t>(lead & 0x0F) << 12) | (static_cast<char32_t>(byteAt(1) & 0x3F) << 6) | (byteAt(2) & 0x3F);
        return 3;
    }
    if (lead >= 0xF0 && lead <= 0xF4) {
        if (left < 4) return 0;
        unsigned char lowSecond = 0x80;
        unsigned char highSecond = 0xBF;
        if (lead == 0xF0) lowSecond = 0x90;        // no overlong forms
        else if (lead == 0xF4) highSecond = 0x8F;  // nothing above U+10FFFF
        if (!isContinuation(byteAt(1), lowSecond, highSecond) || !isContinuation(byteAt(2)) || !isContinuation(byteAt(3))) return 0;
        codePoint = (static_cast<char32_t>(lead & 0x07) << 18) | (static_cast<char32_t>(byteAt(1) & 0x3F) << 12) |
                    (static_cast<char32_t>(byteAt(2) & 0x3F) << 6) | (byteAt(3) & 0x3F);
        return 4;
    }
    return 0;
}

bool isReplacedCodePoint(char32_t cp)
{
    if (cp <= 0x1F || cp == 0x7F) return true;      // C0 and DEL
    if (cp >= 0x80 && cp <= 0x9F) return true;      // C1
    switch (cp) {
    case 0x061C:   // ARABIC LETTER MARK
    case 0x200E:   // LEFT-TO-RIGHT MARK
    case 0x200F:   // RIGHT-TO-LEFT MARK
    case 0x2028:   // LINE SEPARATOR
    case 0x2029:   // PARAGRAPH SEPARATOR
    case 0xFEFF:   // ZERO WIDTH NO-BREAK SPACE / BOM
        return true;
    default:
        break;
    }
    if (cp >= 0x202A && cp <= 0x202E) return true;  // bidi embeddings and overrides
    if (cp >= 0x2066 && cp <= 0x2069) return true;  // bidi isolates
    return false;
}

struct CodeSpan {
    std::size_t start;   // offset in the sanitised output
    std::size_t length;  // bytes of one code point
};

// Every code that may appear in a view, in the closed set, with its fixed sentence.
struct ErrorEntry {
    const char* code;
    const char* text;
};

constexpr std::array<ErrorEntry, 12> kErrorTable {{
    {kErrorProviderNotFound, "The provider was not found."},
    {kErrorConfigBusy, "The provider's settings are being changed. Try again."},
    {kErrorConfigChanged, "The provider's settings changed. Check again."},
    {kErrorUnsupportedKind, "This provider kind cannot be checked."},
    {kErrorCredentialUnavailable, "The stored credential could not be read."},
    {kErrorCredentialMissing, "No credential is stored for this provider."},
    {kErrorCredentialInvalid, "The stored credential cannot be used."},
    {kErrorRuntimeUnavailable, "Connection checks are not available in this build."},
    {kErrorStorage, "The provider settings could not be read."},
    {kErrorThreadStartFailed, "The check could not be started."},
    {kErrorRequestIdExhausted, "No more checks can be started in this session."},
    {kErrorUnexpected, "The check failed unexpectedly."},
}};

const ErrorEntry* findError(std::string_view code)
{
    for (const ErrorEntry& entry : kErrorTable) {
        if (code == entry.code) return &entry;
    }
    return nullptr;
}

} // namespace

const char* connectionStateToken(ConnectionState state) noexcept
{
    switch (state) {
    case ConnectionState::NotChecked: return "not_checked";
    case ConnectionState::Checking: return "checking";
    case ConnectionState::Cancelling: return "cancelling";
    case ConnectionState::Report: return "report";
    case ConnectionState::Error: return "error";
    case ConnectionState::Stale: return "stale";
    case ConnectionState::Busy: return "busy";
    case ConnectionState::Cancelled: return "cancelled";
    }
    return "not_checked";
}

std::string closedErrorCode(std::string_view code)
{
    if (const ErrorEntry* entry = findError(code)) return entry->code;
    if (startsWith(code, "persistence.") || startsWith(code, "storage.")) return kErrorStorage;
    return kErrorUnexpected;
}

const char* closedErrorText(std::string_view closedCode) noexcept
{
    if (const ErrorEntry* entry = findError(closedCode)) return entry->text;
    return findError(kErrorUnexpected)->text;
}

std::string sanitizeForDisplay(std::string_view utf8)
{
    std::string out;
    out.reserve(utf8.size());
    std::vector<CodeSpan> spans;
    spans.reserve(utf8.size());

    std::size_t at = 0;
    while (at < utf8.size()) {
        char32_t cp = 0;
        const std::size_t length = decodeAt(utf8, at, cp);
        const std::size_t emittedStart = out.size();
        if (length == 0) {
            out.append(kReplacement, 3);       // one U+FFFD per malformed byte
            at += 1;
        } else if (isReplacedCodePoint(cp)) {
            out.append(kReplacement, 3);
            at += length;
        } else {
            out.append(utf8.substr(at, length));
            at += length;
        }
        spans.push_back({emittedStart, out.size() - emittedStart});
    }

    if (out.size() <= kDisplayMaxBytes) return out;

    // Longest prefix of whole code points of at most 125 bytes, then the marker.
    std::size_t keep = 0;
    for (const CodeSpan& span : spans) {
        const std::size_t end = span.start + span.length;
        if (end > kDisplayPrefixBytes) break;
        keep = end;
    }
    out.resize(keep);
    out.append("...");
    return out;
}

ConnectionOutcomeView makeErrorView(std::string_view code)
{
    ConnectionOutcomeView view;
    view.state = ConnectionState::Error;
    view.errorCode = closedErrorCode(code);
    view.errorText = closedErrorText(view.errorCode);
    return view;
}

ConnectionOutcomeView projectDiscoveryResult(const common::Result<ModelDiscoveryReport>& result)
{
    if (!result.success()) {
        // Only the code is looked at; the message of the failure is never read.
        return makeErrorView(result.error().has_value() ? std::string_view(result.error()->code) : std::string_view());
    }

    const ModelDiscoveryReport& report = result.value();
    ConnectionOutcomeView view;
    view.state = ConnectionState::Report;
    view.reachability = reachabilityToken(report.reachability);
    view.verdict = protocolVerdictToken(report.verdict);
    if (report.transportCause.has_value()) view.transportCause = std::string(transportCauseToken(*report.transportCause));
    view.httpStatus = report.httpStatus;
    view.safeMessage = modelDiscoverySafeMessage(report.reachability, report.verdict);
    view.listPublished = report.list.listPublished;
    view.completenessKind = completenessKindToken(report.list.completeness.kind);
    view.completenessReason = completenessReasonToken(report.list.completeness.reason);
    if (report.list.listPublished) {
        view.modelCount = report.list.counts.accepted;
        view.models.reserve(report.list.models.size());
        view.rawModelIds.reserve(report.list.models.size());
        for (const DiscoveredModel& model : report.list.models) {
            ModelRowView row;
            row.display = sanitizeForDisplay(model.apiModelId);
            if (model.ownedBy.has_value()) row.ownedByDisplay = sanitizeForDisplay(*model.ownedBy);
            view.models.push_back(std::move(row));
            view.rawModelIds.push_back(model.apiModelId);
        }
    }
    if (report.checkedUrl.has_value()) view.checkedUrlDisplay = sanitizeForDisplay(*report.checkedUrl);
    if (report.redirectOrigin.has_value()) view.redirectOriginDisplay = sanitizeForDisplay(*report.redirectOrigin);
    view.requestsSubmitted = report.requestsSubmitted;
    view.elapsedMs = static_cast<long long>(report.elapsed.count());
    return view;
}

} // namespace ai::application
