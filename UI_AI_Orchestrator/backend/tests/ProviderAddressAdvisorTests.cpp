// L1-6c: tests of the STATELESS address hint (ProviderAddressAdvisor, design sections 76.3 and 81).
//
//   A-core  the literal contract: the closed 12-key map, the defaults, every status, the 15 AddressProblem values, the policy refusals,
//           the accepted forms, the kind table, "unchanged" (visible text, length-aware), the fixed hint table, no leak of the input,
//           no state between calls, the Ollama preset and the meta object. The expected values are LITERALS of this file; no production
//           formatter builds them. The Application functions are used only to CROSS-CHECK the parity "syntax false <=> address_invalid".
//   A-path  the REAL Qt catalog controller + the REAL service over in-memory repositories: the advisor's saveAllowed is compared with the
//           address part of the real create/update at a FIXED record, a valid name and a healthy storage/gate, and the stored BYTES are
//           compared after the command. These C++ tests do not run the QML form and do not exercise the JS String.trim(): the literal
//           submitText values below are what the future form is EXPECTED to send (U1/U2 of L1-6d own the real handler).
//   Bridge  a real heap BackendBridge over its own temporary SQLite file (and a storage-down bridge): the advisor member exists, is stable,
//           non-null, a child of the bridge and answers with the same pure result.
//
// Nothing here uses the network, a socket, DNS, the OS credential store, the real credential controller or an owner profile.

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/application/providers/ProviderEndpoint.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/ProviderAddressAdvisor.hpp>
#include <ai/ui/ProviderCatalogController.hpp>

#include <QByteArray>
#include <QList>
#include <QMetaMethod>
#include <QMetaObject>
#include <QMetaProperty>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace app = ai::application;
namespace fs = std::filesystem;

// ---- counters of THIS executable (the main prints them) ---------------------------------------------------------------------------

namespace {

long g_checks = 0;
long g_failures = 0;
long g_faults = 0;

void check(bool ok, const std::string& what)
{
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

void fault(const std::string& what)
{
    ++g_faults;
    std::cerr << "FIXTURE FAULT: " << what << '\n';
}

}  // namespace

long advisorChecks() { return g_checks; }
long advisorFailures() { return g_failures; }
long advisorFixtureFaults() { return g_faults; }

namespace {

// ---- small helpers ---------------------------------------------------------------------------------------------------------------

QString q(const char* text) { return QString::fromLatin1(text); }

std::string bytes(std::initializer_list<unsigned char> list) { return std::string(list.begin(), list.end()); }

/// U+FFFD, U+00A0 and U+0000 are built from code units, never typed as an escape inside a literal.
QString fffd() { return QString(QChar(0xFFFD)); }
QString nbsp() { return QString(QChar(0x00A0)); }
QString nul() { return QString(QChar(0x0000)); }

std::string utf8(const QString& value)
{
    const QByteArray raw = value.toUtf8();
    return std::string(raw.constData(), static_cast<std::size_t>(raw.size()));
}

QString textOf(const std::string& raw) { return QString::fromStdString(raw); }

// ---- a log guard: no Qt message may appear while the advisor works (it logs nothing, least of all its input) -----------------------

QtMessageHandler g_previousHandler = nullptr;
long g_messages = 0;
QString g_lastMessage;

void countingHandler(QtMsgType, const QMessageLogContext&, const QString& message)
{
    ++g_messages;
    g_lastMessage = message;
}

struct LogGuard {
    long before;
    LogGuard()
    {
        g_messages = 0;
        g_previousHandler = qInstallMessageHandler(countingHandler);
        before = g_messages;
    }
    ~LogGuard() { qInstallMessageHandler(g_previousHandler); }
    LogGuard(const LogGuard&) = delete;
    LogGuard& operator=(const LogGuard&) = delete;
    [[nodiscard]] long messages() const { return g_messages - before; }
};

// ---- the expected map ------------------------------------------------------------------------------------------------------------

struct Want {
    QString status;
    QString code;
    QString problem;
    QString addressClass;
    QString canonical;
    bool canonicalDiffers = false;
    bool pathEmpty = false;
    bool legacyInvalid = false;
    QString requirement;
    bool saveAllowed = false;
    QString hintId;
    QString text;
};

const QString kTextUnknown = QStringLiteral("Unknown provider kind.");
const QString kTextNotApplicable = QStringLiteral("This kind uses a fixed endpoint; the address is not used.");
const QString kTextEmpty = QStringLiteral("Enter the address of a server on this computer.");
const QString kTextPolicy = QStringLiteral("Only an address on this computer is accepted (localhost, 127.0.0.1 or [::1]).");
const QString kTextValid = QStringLiteral("The address is accepted.");
const QString kTextCanonical = QStringLiteral("It will be saved in its canonical form.");
const QString kTextUnchanged = QStringLiteral("The stored address is kept as it is.");
const QString kTextLegacy = QStringLiteral("The stored address would not be accepted today; a connection check will report it.");

Want wantUnknown()
{
    Want w;
    w.status = QStringLiteral("unknown_kind");
    w.code = QStringLiteral("provider.unknown_kind");
    w.requirement = QStringLiteral("unknown");
    w.hintId = QStringLiteral("unknown-kind");
    w.text = kTextUnknown;
    return w;
}

Want wantCloud()
{
    Want w;
    w.status = QStringLiteral("not_applicable");
    w.requirement = QStringLiteral("required");
    w.saveAllowed = true;
    w.hintId = QStringLiteral("not-applicable");
    w.text = kTextNotApplicable;
    return w;
}

Want wantEmpty()
{
    Want w;
    w.status = QStringLiteral("empty");
    w.code = QStringLiteral("provider.address_invalid");
    w.requirement = QStringLiteral("optional");
    w.hintId = QStringLiteral("empty");
    w.text = kTextEmpty;
    return w;
}

Want wantInvalid(const char* token, const char* hintId, const char* text)
{
    Want w;
    w.status = QStringLiteral("invalid");
    w.code = QStringLiteral("provider.address_invalid");
    w.problem = q(token);
    w.requirement = QStringLiteral("optional");
    w.hintId = q(hintId);
    w.text = q(text);
    return w;
}

Want wantPolicy(const char* addressClass)
{
    Want w;
    w.status = QStringLiteral("policy_refused");
    w.code = QStringLiteral("provider.address_policy_refused");
    w.addressClass = q(addressClass);
    w.requirement = QStringLiteral("optional");
    w.hintId = QStringLiteral("policy-refused");
    w.text = kTextPolicy;
    return w;
}

Want wantValid(const char* addressClass, const QString& canonical, bool differs, bool pathEmpty)
{
    Want w;
    w.status = QStringLiteral("valid");
    w.addressClass = q(addressClass);
    w.canonical = canonical;
    w.canonicalDiffers = differs;
    w.pathEmpty = pathEmpty;
    w.requirement = QStringLiteral("optional");
    w.saveAllowed = true;
    w.hintId = differs ? QStringLiteral("valid-canonical") : QStringLiteral("valid");
    w.text = differs ? kTextCanonical : kTextValid;
    return w;
}

Want wantUnchanged(const char* addressClass, bool legacy, bool pathEmpty)
{
    Want w;
    w.status = QStringLiteral("unchanged");
    w.addressClass = q(addressClass);
    w.pathEmpty = pathEmpty;
    w.legacyInvalid = legacy;
    w.requirement = QStringLiteral("optional");
    w.saveAllowed = true;
    w.hintId = legacy ? QStringLiteral("unchanged-legacy") : QStringLiteral("unchanged");
    w.text = legacy ? kTextLegacy : kTextUnchanged;
    return w;
}

const QStringList kKeys = {QStringLiteral("status"), QStringLiteral("code"), QStringLiteral("problem"), QStringLiteral("addressClass"),
    QStringLiteral("canonical"), QStringLiteral("canonicalDiffers"), QStringLiteral("pathEmpty"), QStringLiteral("legacyInvalid"),
    QStringLiteral("requirement"), QStringLiteral("saveAllowed"), QStringLiteral("hintId"), QStringLiteral("text")};

bool stringIs(const QVariantMap& map, const char* key, const QString& want)
{
    const QVariant value = map.value(q(key));
    return value.typeId() == QMetaType::QString && value.toString() == want;
}

bool boolIs(const QVariantMap& map, const char* key, bool want)
{
    const QVariant value = map.value(q(key));
    return value.typeId() == QMetaType::Bool && value.toBool() == want;
}

/// Compares EVERY key (the closed set of 12, their Qt types and their values).
bool matches(const QVariantMap& map, const Want& w)
{
    QStringList keys = map.keys();
    QStringList expected = kKeys;
    keys.sort();
    expected.sort();
    return keys == expected && stringIs(map, "status", w.status) && stringIs(map, "code", w.code) && stringIs(map, "problem", w.problem)
        && stringIs(map, "addressClass", w.addressClass) && stringIs(map, "canonical", w.canonical)
        && boolIs(map, "canonicalDiffers", w.canonicalDiffers) && boolIs(map, "pathEmpty", w.pathEmpty)
        && boolIs(map, "legacyInvalid", w.legacyInvalid) && stringIs(map, "requirement", w.requirement)
        && boolIs(map, "saveAllowed", w.saveAllowed) && stringIs(map, "hintId", w.hintId) && stringIs(map, "text", w.text);
}

std::string describe(const QVariantMap& map)
{
    std::string out;
    for (const QString& key : kKeys) out += key.toStdString() + "=[" + map.value(key).toString().toStdString() + "] ";
    return out;
}

void expectMap(const QVariantMap& map, const Want& w, const std::string& label)
{
    const bool ok = matches(map, w);
    check(ok, label + (ok ? "" : " | got: " + describe(map)));
}

/// create / non-edit inspect
QVariantMap inspectNew(const ProviderAddressAdvisor& advisor, const QString& kind, const QString& text)
{
    return advisor.inspect(kind, text, QString(), QString(), false);
}

/// edit inspect against a snapshot
QVariantMap inspectEdit(
    const ProviderAddressAdvisor& advisor, const QString& kind, const QString& text, const QString& storedKind, const QString& storedBaseUrl)
{
    return advisor.inspect(kind, text, storedKind, storedBaseUrl, true);
}

/// The Application functions are used only to cross-check: for a configurable kind and an address that is NOT unchanged,
///   saveAllowed <=> parseProviderEndpoint accepts, and (syntax is false) <=> (the refusal code is provider.address_invalid).
void crossCheck(const ProviderAddressAdvisor& advisor, const QString& kind, const QString& text, const std::string& label)
{
    const QVariantMap map = inspectNew(advisor, kind, text);
    const auto parsed = app::parseProviderEndpoint(utf8(kind), utf8(text));
    const auto syntax = app::parseEndpointSyntax(utf8(text));
    check(map.value(QStringLiteral("saveAllowed")).toBool() == parsed.success(), label + ": saveAllowed <=> the parser accepts");
    const bool invalidCode = !parsed.success() && parsed.error()->code == "provider.address_invalid";
    check(invalidCode == !syntax.endpoint.has_value(), label + ": syntax false <=> provider.address_invalid");
    const QString status = map.value(QStringLiteral("status")).toString();
    check((status == QLatin1String("empty") || status == QLatin1String("invalid")) == invalidCode, label + ": empty/invalid <=> address_invalid");
    check((status == QLatin1String("policy_refused")) == (!parsed.success() && parsed.error()->code == "provider.address_policy_refused"),
        label + ": policy_refused <=> address_policy_refused");
}

// ================================================================================================================================
// A-core
// ================================================================================================================================

const QString kLocal = QStringLiteral("local");
const QString kCompat = QStringLiteral("openai_compatible");
const QString kOpenai = QStringLiteral("openai");
const QString kAnthropic = QStringLiteral("anthropic");

void ac1ClosedMapAndDefaults()
{
    ProviderAddressAdvisor advisor;

    // every status once, in an order that would leak a field of an earlier call into the next if the map were reused
    expectMap(inspectNew(advisor, kLocal, QStringLiteral("HTTP://LOCALHOST:80/V1/")),
        wantValid("loopback", QStringLiteral("http://localhost/V1"), true, false), "AC1 valid (class, canonical, differs)");
    expectMap(inspectNew(advisor, kLocal, QStringLiteral("http://user@localhost/")),
        wantInvalid("userinfo", "invalid.userinfo", "This is not a valid address: it contains a user name or a password."), "AC1 invalid after valid: no canonical/class leaks");
    expectMap(inspectNew(advisor, kOpenai, QStringLiteral("whatever")), wantCloud(), "AC1 cloud after invalid: defaults");
    expectMap(inspectEdit(advisor, kLocal, QStringLiteral("http://10.0.0.1/"), kLocal, QStringLiteral("http://10.0.0.1/")),
        wantUnchanged("private_network", true, false), "AC1 unchanged-legacy after cloud");
    expectMap(inspectEdit(advisor, QStringLiteral("weird"), QStringLiteral("http://localhost/"), QStringLiteral("weird"), QStringLiteral("http://localhost/")),
        wantUnknown(), "AC1 unknown after unchanged");
    expectMap(inspectNew(advisor, kLocal, QString()), wantEmpty(), "AC1 empty after unknown");
    expectMap(inspectNew(advisor, kLocal, QStringLiteral("http://example.com/v1")), wantPolicy("other"), "AC1 policy_refused after empty");
    expectMap(inspectNew(advisor, kLocal, QStringLiteral("http://localhost:11434/v1")),
        wantValid("loopback", QStringLiteral("http://localhost:11434/v1"), false, false), "AC1 valid again: the same literal as a fresh object");

    // the same call twice, and a second advisor: identical (no state, no cache)
    ProviderAddressAdvisor other;
    const QVariantMap a = inspectNew(advisor, kCompat, QStringLiteral("https://[::1]:8443"));
    const QVariantMap b = inspectNew(other, kCompat, QStringLiteral("https://[::1]:8443"));
    check(a == b && a == inspectNew(advisor, kCompat, QStringLiteral("https://[::1]:8443")), "AC1 the same input gives the same map on every call and every object");
    expectMap(a, wantValid("loopback", QStringLiteral("https://[::1]:8443"), false, true), "AC1 https [::1] with a port and an empty path");

    // the input strings are not modified (QString is shared, the advisor gets const references)
    const QString kind = QStringLiteral("local");
    const QString text = QStringLiteral("  http://LocalHost:11434/v1/  ");
    const QString storedKind = QStringLiteral("local");
    const QString storedUrl = QStringLiteral("http://stored/");
    const QVariantMap map = advisor.inspect(kind, text, storedKind, storedUrl, true);
    check(kind == QLatin1String("local") && text == QLatin1String("  http://LocalHost:11434/v1/  ") && storedKind == QLatin1String("local")
            && storedUrl == QLatin1String("http://stored/"),
        "AC1 the four input strings are intact; canonical is output only");
    expectMap(map, wantValid("loopback", QStringLiteral("http://localhost:11434/v1"), true, false), "AC1 padded ASCII spaces are removed by the parser, the field is not");
}

void ac2KindTable()
{
    ProviderAddressAdvisor advisor;
    for (const QString& kind : {kOpenai, kAnthropic}) {
        for (const QString& text : {QString(), QStringLiteral("   "), QStringLiteral("not a url"), QStringLiteral("http://localhost:11434/v1"),
                 QStringLiteral("http://user:SECRET@example.com/?q=1#f"), QString(QChar(0x0)) + QStringLiteral("x"), nbsp()}) {
            const std::string label = "AC2 cloud " + kind.toStdString();
            expectMap(inspectNew(advisor, kind, text), wantCloud(), label + " create: any text, never validated, no canonical");
            expectMap(inspectEdit(advisor, kind, text, kind, text), wantCloud(), label + " edit same text: still not_applicable (not unchanged)");
            expectMap(inspectEdit(advisor, kind, text, kLocal, text), wantCloud(), label + " edit, kind changed: not_applicable");
        }
    }

    for (const QString& kind : {kLocal, kCompat}) {
        const QVariantMap map = inspectNew(advisor, kind, QStringLiteral("http://localhost/v1"));
        check(stringIs(map, "requirement", QStringLiteral("optional")), "AC2 " + kind.toStdString() + ": requirement optional");
    }

    const QStringList unknownKinds = {QString(), QStringLiteral("Local"), QStringLiteral("LOCAL"), QStringLiteral("ollama"), QStringLiteral("local "),
        QStringLiteral("openai-compatible"), QStringLiteral("local") + nul() + QStringLiteral("x"), QStringLiteral("anthropic ")};
    for (const QString& kind : unknownKinds) {
        const std::string label = "AC2 unknown kind (length " + std::to_string(kind.size()) + ")";
        expectMap(inspectNew(advisor, kind, QStringLiteral("http://localhost/v1")), wantUnknown(), label + " create");
        expectMap(inspectNew(advisor, kind, QString()), wantUnknown(), label + " empty text");
        // an edit snapshot that declares the unknown kind and the same text does NOT make it unchanged / optional
        expectMap(inspectEdit(advisor, kind, QStringLiteral("http://localhost/v1"), kind, QStringLiteral("http://localhost/v1")), wantUnknown(),
            label + " edit with the same kind and text: still unknown_kind, saveAllowed false");
    }
}

struct InvalidRow {
    const char* token;
    const char* hintId;
    const char* text;
    QStringList inputs;
};

QList<InvalidRow> invalidTable()
{
    const QString longPath = QStringLiteral("http://localhost/") + QString(2100, QLatin1Char('a'));
    QList<InvalidRow> rows;
    rows.push_back({"too-long", "invalid.too-long", "This is not a valid address: it is too long.",
        {longPath, QStringLiteral("http://localhost/") + QString(2032, QLatin1Char('a'))}});   // 17 + 2032 = 2049 bytes
    rows.push_back({"bad-character", "invalid.bad-character",
        "This is not a valid address: it contains a space, a control character or a character that is not ASCII.",
        {QStringLiteral("http://local host/"), QStringLiteral("http://localhost/") + nul() + QStringLiteral("v1"), QStringLiteral("http://localhost/\x01"),
            QStringLiteral("http://localhost/\x7f"), QStringLiteral("http://local") + QChar(0x00F6) + QStringLiteral("st/"),
            nbsp() + QStringLiteral("http://localhost/v1"), QStringLiteral("http://localhost/v1") + nbsp(), nbsp(), fffd(),
            QStringLiteral("http://localhost/") + fffd(), QStringLiteral("http://localhost/\tv1")}});
    rows.push_back({"backslash", "invalid.backslash", "This is not a valid address: it contains a backslash.",
        {QStringLiteral("http://localhost\\v1"), QStringLiteral("http:\\\\localhost/v1")}});
    rows.push_back({"percent", "invalid.percent", "This is not a valid address: it contains a percent sign.",
        {QStringLiteral("http://localhost/%2e"), QStringLiteral("http://[fe80::1%25eth0]/")}});
    rows.push_back({"scheme", "invalid.scheme", "This is not a valid address: it must start with http:// or https://.",
        {QStringLiteral("ftp://localhost/"), QStringLiteral("localhost:11434"), QStringLiteral("//localhost/v1"), QStringLiteral("http:/localhost"),
            QStringLiteral("httpx://localhost"), QStringLiteral("ws://localhost")}});
    rows.push_back({"query-or-fragment", "invalid.query-or-fragment", "This is not a valid address: it contains a query or a fragment.",
        {QStringLiteral("http://localhost/v1?x=1"), QStringLiteral("http://localhost/v1#frag"), QStringLiteral("http://localhost?x")}});
    rows.push_back({"userinfo", "invalid.userinfo", "This is not a valid address: it contains a user name or a password.",
        {QStringLiteral("http://user@localhost/"), QStringLiteral("http://user:SECRETSENTINEL@localhost/v1"), QStringLiteral("http://@localhost/")}});
    rows.push_back({"host", "invalid.host", "This is not a valid address: the host name is not valid.",
        {QStringLiteral("http:///v1"), QStringLiteral("http://-bad.example/"), QStringLiteral("http://:80/"), QStringLiteral("http://exa_mple/"),
            QStringLiteral("http://a..b/"), QStringLiteral("http://bad-/")}});
    rows.push_back({"ipv4-form", "invalid.ipv4-form", "This is not a valid address: the IPv4 address is not valid.",
        {QStringLiteral("http://127.0.0/"), QStringLiteral("http://999.1.1.1/"), QStringLiteral("http://01.2.3.4/"), QStringLiteral("http://1.2.3.4.5/"),
            QStringLiteral("http://127.1/")}});
    rows.push_back({"ipv6", "invalid.ipv6", "This is not a valid address: the IPv6 address is not valid.",
        {QStringLiteral("http://[::1/"), QStringLiteral("http://[zz]/"), QStringLiteral("http://[::1]x/"), QStringLiteral("http://[]/"),
            QStringLiteral("http://[1:2:3]/")}});
    rows.push_back({"port", "invalid.port", "This is not a valid address: the port is not valid.",
        {QStringLiteral("http://localhost:/"), QStringLiteral("http://localhost:0/"), QStringLiteral("http://localhost:099/"),
            QStringLiteral("http://localhost:65536/"), QStringLiteral("http://localhost:80a/"), QStringLiteral("http://localhost:123456/"),
            QStringLiteral("http://[::1]:/")}});
    rows.push_back({"path-dot-segment", "invalid.path-dot-segment", "This is not a valid address: the path contains a . or .. segment.",
        {QStringLiteral("http://localhost/a/../b"), QStringLiteral("http://localhost/./v1"), QStringLiteral("http://localhost/..")}});
    rows.push_back({"empty-path-segment", "invalid.empty-path-segment", "This is not a valid address: the path contains an empty segment.",
        {QStringLiteral("http://localhost/a//b"), QStringLiteral("http://localhost//v1")}});
    rows.push_back({"path-character", "invalid.path-character", "This is not a valid address: the path contains a character that is not allowed.",
        {QStringLiteral("http://localhost/a,b"), QStringLiteral("http://localhost/a:b"), QStringLiteral("http://localhost/a*b"),
            QStringLiteral("http://localhost/a+b")}});
    return rows;
}

void ac3AllAddressProblems()
{
    ProviderAddressAdvisor advisor;
    LogGuard log;
    QSet<int> reached;   // every AddressProblem enumerator the corpus really produces (checked against all 15 below)

    // Empty: its own status, an EMPTY problem token, the same code as the syntax refusals
    for (const QString& text : {QString(), QStringLiteral(" "), QStringLiteral("   "), QStringLiteral("\t\r\n\v\f "), QStringLiteral("  \n  ")}) {
        for (const QString& kind : {kLocal, kCompat}) {
            expectMap(inspectNew(advisor, kind, text), wantEmpty(), "AC3 empty: ASCII whitespace only (" + std::to_string(text.size()) + " chars, " + kind.toStdString() + ")");
            expectMap(inspectEdit(advisor, kind, text, kind, QStringLiteral("http://localhost/other")), wantEmpty(), "AC3 empty in edit mode with a different snapshot");
            reached.insert(static_cast<int>(app::parseEndpointSyntax(utf8(text)).problem));
            crossCheck(advisor, kind, text, "AC3 empty cross");
        }
    }

    // The 14 syntax refusals that have status invalid: literal token, hint id, sentence, defaults of the rest
    const QList<InvalidRow> rows = invalidTable();
    check(rows.size() == 14, "AC3 the table holds the 14 invalid problems");
    for (const InvalidRow& row : rows) {
        for (const QString& input : row.inputs) {
            for (const QString& kind : {kLocal, kCompat}) {
                const std::string label = std::string("AC3 ") + row.token + " (" + kind.toStdString() + ", input of " + std::to_string(input.size()) + " chars)";
                const QVariantMap map = inspectNew(advisor, kind, input);
                expectMap(map, wantInvalid(row.token, row.hintId, row.text), label);
                reached.insert(static_cast<int>(app::parseEndpointSyntax(utf8(input)).problem));
                crossCheck(advisor, kind, input, label);
                const QString sentence = map.value(QStringLiteral("text")).toString();
                check(!sentence.contains(QStringLiteral("SECRETSENTINEL")) && (input.size() < 8 || !sentence.contains(input.left(8))),
                    label + ": the sentence never echoes the input");
            }
        }
    }
    check(reached.size() == 15, "AC3 the corpus reaches all 15 AddressProblem error values (reached " + std::to_string(reached.size()) + ")");
    for (const app::AddressProblem problem :
        {app::AddressProblem::Empty, app::AddressProblem::TooLong, app::AddressProblem::BadCharacter, app::AddressProblem::Backslash,
            app::AddressProblem::Percent, app::AddressProblem::Scheme, app::AddressProblem::QueryOrFragment, app::AddressProblem::Userinfo,
            app::AddressProblem::Host, app::AddressProblem::Ipv4Form, app::AddressProblem::Ipv6, app::AddressProblem::Port,
            app::AddressProblem::PathDotSegment, app::AddressProblem::EmptyPathSegment, app::AddressProblem::PathCharacter}) {
        check(reached.contains(static_cast<int>(problem)), std::string("AC3 reached: ") + app::addressProblemToken(problem));
    }

    // 2048 / 2049 byte boundary: the parser trims ASCII whitespace FIRST, the limit applies to what is left
    const QString exact = QStringLiteral("http://localhost/") + QString(2031, QLatin1Char('a'));   // 17 + 2031 = 2048
    check(utf8(exact).size() == 2048, "AC3 the boundary fixture is exactly 2048 bytes");
    expectMap(inspectNew(advisor, kLocal, exact), wantValid("loopback", exact, false, false), "AC3 exactly 2048 bytes is accepted");
    expectMap(inspectNew(advisor, kLocal, QStringLiteral("   ") + exact + QStringLiteral("\t  ")), wantValid("loopback", exact, true, false),
        "AC3 2048 bytes plus ASCII padding is accepted (the trim comes first)");
    expectMap(inspectNew(advisor, kLocal, exact + QLatin1Char('a')), wantInvalid("too-long", "invalid.too-long", "This is not a valid address: it is too long."),
        "AC3 2049 bytes is too long");

    check(log.messages() == 0, "AC3 the corpus produced no Qt log message (the input is never logged)");
}

void ac4PolicyAndAccepted()
{
    ProviderAddressAdvisor advisor;

    struct Policy { const char* text; const char* cls; };
    const Policy refused[] = {
        {"http://192.168.1.5:11434/v1", "private_network"}, {"http://10.0.0.1", "private_network"}, {"http://172.16.0.1/v1", "private_network"},
        {"http://172.31.255.255/", "private_network"}, {"http://169.254.1.1/", "private_network"}, {"http://[fd00::1]/v1", "private_network"},
        {"http://[fc00::1]/", "private_network"}, {"http://[fe80::1]/", "private_network"},
        {"http://172.32.0.1/", "other"}, {"http://example.com/v1", "other"}, {"https://api.openai.com/v1", "other"}, {"http://127.0.0.2/", "other"},
        {"http://127.255.255.255/", "other"}, {"http://[::ffff:127.0.0.1]/", "other"}, {"http://[::2]/", "other"}, {"http://0.0.0.0/", "other"},
        {"http://localhost.example/", "other"}, {"http://LOCALHOST.local/", "other"}, {"http://[0:0:0:0:0:0:0:1]/", "other"}};
    for (const Policy& item : refused) {
        for (const QString& kind : {kLocal, kCompat}) {
            const QString text = q(item.text);
            expectMap(inspectNew(advisor, kind, text), wantPolicy(item.cls), "AC4 policy: " + std::string(item.text) + " (" + kind.toStdString() + ")");
            crossCheck(advisor, kind, text, std::string("AC4 policy cross ") + item.text);
        }
    }

    struct Accepted { const char* text; const char* canonical; const char* cls; bool differs; bool pathEmpty; };
    const Accepted accepted[] = {
        {"http://localhost:11434/v1", "http://localhost:11434/v1", "loopback", false, false},
        {"HTTP://LOCALHOST:11434/v1/", "http://localhost:11434/v1", "loopback", true, false},
        {"http://127.0.0.1", "http://127.0.0.1", "loopback", false, true},
        {"http://127.0.0.1:80/", "http://127.0.0.1", "loopback", true, true},
        {"https://localhost:443", "https://localhost", "loopback", true, true},
        {"https://localhost", "https://localhost", "loopback", false, true},
        {"http://[::1]:8080/api", "http://[::1]:8080/api", "loopback", false, false},
        {"http://[::1]", "http://[::1]", "loopback", false, true},
        {"http://[::1]/", "http://[::1]", "loopback", true, true},
        {"HTTP://[::1]:80", "http://[::1]", "loopback", true, true},
        {"  http://localhost/v1  ", "http://localhost/v1", "loopback", true, false},
        {"\thttp://localhost/v1\n", "http://localhost/v1", "loopback", true, false},
        {"http://LocalHost/V1/Abc", "http://localhost/V1/Abc", "loopback", true, false},
        {"http://localhost/v1///", "http://localhost/v1", "loopback", true, false},
        {"http://localhost:65535/v1", "http://localhost:65535/v1", "loopback", false, false},
        {"http://localhost:1", "http://localhost:1", "loopback", false, true},
        {"http://localhost/a.b_c~d-e", "http://localhost/a.b_c~d-e", "loopback", false, false}};
    for (const Accepted& item : accepted) {
        for (const QString& kind : {kLocal, kCompat}) {
            const std::string label = std::string("AC4 accepted: ") + item.text + " (" + kind.toStdString() + ")";
            expectMap(inspectNew(advisor, kind, q(item.text)), wantValid(item.cls, q(item.canonical), item.differs, item.pathEmpty), label);
            crossCheck(advisor, kind, q(item.text), label);
            // an edit whose snapshot is DIFFERENT behaves like create (it is a changed address)
            expectMap(inspectEdit(advisor, kind, q(item.text), kind, QStringLiteral("http://stored.invalid/")),
                wantValid(item.cls, q(item.canonical), item.differs, item.pathEmpty), label + " edit against another snapshot");
        }
    }
}

void ac5Unchanged()
{
    ProviderAddressAdvisor advisor;

    struct Case { QString stored; Want want; const char* label; };
    const QList<Case> cases = {
        {QString(), wantUnchanged("", true, false), "empty legacy"},
        {QStringLiteral("   "), wantUnchanged("", true, false), "whitespace legacy"},
        {QStringLiteral("ftp://x"), wantUnchanged("", true, false), "invalid legacy (scheme)"},
        {QStringLiteral("http://localhost:11434/v1"), wantUnchanged("loopback", false, false), "valid canonical"},
        {QStringLiteral("HTTP://LOCALHOST/"), wantUnchanged("loopback", false, true), "valid non-canonical (informational note only; canonical stays empty)"},
        {QStringLiteral("  http://localhost/v1  "), wantUnchanged("loopback", false, false), "valid with padding (the visible text is compared as it is)"},
        {QStringLiteral("http://10.0.0.1/v1"), wantUnchanged("private_network", true, false), "legacy policy-refused private"},
        {QStringLiteral("http://example.com"), wantUnchanged("other", true, false), "legacy policy-refused remote (path-empty is NOT reported: not accepted)"},
        {QStringLiteral("http://localhost/") + fffd(), wantUnchanged("", true, false), "legacy replacement character"},
        {QStringLiteral("http://localhost/v1") + nul() + QStringLiteral("tail"), wantUnchanged("", true, false), "legacy U+0000 with a tail"},
        {nbsp() + QStringLiteral("http://localhost/v1"), wantUnchanged("", true, false), "legacy NBSP"}};
    for (const Case& item : cases) {
        for (const QString& kind : {kLocal, kCompat}) {
            expectMap(inspectEdit(advisor, kind, item.stored, kind, item.stored), item.want, std::string("AC5 unchanged: ") + item.label + " (" + kind.toStdString() + ")");
        }
    }

    // not unchanged: create mode with the very same strings
    expectMap(inspectNew(advisor, kLocal, QStringLiteral("http://localhost:11434/v1")),
        wantValid("loopback", QStringLiteral("http://localhost:11434/v1"), false, false), "AC5 editMode=false is never unchanged");
    expectMap(advisor.inspect(kLocal, QString(), kLocal, QString(), false), wantEmpty(), "AC5 editMode=false with the same empty strings is empty");

    // kind change with the same text: validated as a changed address under the NEW kind
    expectMap(inspectEdit(advisor, kCompat, QString(), kLocal, QString()), wantEmpty(), "AC5 kind change, empty legacy: empty");
    expectMap(inspectEdit(advisor, kCompat, QStringLiteral("http://10.0.0.1/"), kLocal, QStringLiteral("http://10.0.0.1/")), wantPolicy("private_network"),
        "AC5 kind change, private legacy: policy_refused");
    expectMap(inspectEdit(advisor, kLocal, QStringLiteral("http://localhost:11434/v1"), kOpenai, QStringLiteral("http://localhost:11434/v1")),
        wantValid("loopback", QStringLiteral("http://localhost:11434/v1"), false, false), "AC5 cloud -> local with a valid text: valid");
    expectMap(inspectEdit(advisor, kLocal, QString(), kOpenai, QString()), wantEmpty(), "AC5 cloud -> local with an empty text: empty");
    expectMap(inspectEdit(advisor, kLocal, QStringLiteral("junk"), kAnthropic, QStringLiteral("junk")),
        wantInvalid("scheme", "invalid.scheme", "This is not a valid address: it must start with http:// or https://."), "AC5 cloud -> local with junk: invalid");
    expectMap(inspectEdit(advisor, kOpenai, QStringLiteral("junk"), kLocal, QStringLiteral("junk")), wantCloud(), "AC5 local -> cloud: not_applicable");
    expectMap(inspectEdit(advisor, kLocal, QStringLiteral("ftp://x"), kLocal, QString()), wantInvalid("scheme", "invalid.scheme", "This is not a valid address: it must start with http:// or https://."),
        "AC5 changed text with the same kind: judged");

    // whitespace-only changes of a snapshot are CHANGES (the form does not call them unchanged)
    const QString stored = QStringLiteral("http://localhost/v1");
    expectMap(inspectEdit(advisor, kLocal, stored + QLatin1Char(' '), kLocal, stored), wantValid("loopback", stored, true, false), "AC5 an added ASCII space: the parser removes it (valid, canonical differs)");
    expectMap(inspectEdit(advisor, kLocal, stored + nbsp(), kLocal, stored),
        wantInvalid("bad-character", "invalid.bad-character", "This is not a valid address: it contains a space, a control character or a character that is not ASCII."),
        "AC5 an added NBSP: invalid bad-character");

    // length-aware comparison: nothing is cut at U+0000 like a C string
    const QString withTail = QStringLiteral("http://localhost/v1") + nul() + QStringLiteral("tail");
    expectMap(inspectEdit(advisor, kLocal, QStringLiteral("http://localhost/v1"), kLocal, withTail),
        wantValid("loopback", QStringLiteral("http://localhost/v1"), false, false), "AC5 the text before U+0000 is NOT the snapshot with a tail");
    expectMap(inspectEdit(advisor, kLocal, withTail, kLocal, QStringLiteral("http://localhost/v1")),
        wantInvalid("bad-character", "invalid.bad-character", "This is not a valid address: it contains a space, a control character or a character that is not ASCII."),
        "AC5 the text with a tail is NOT the shorter snapshot");
    expectMap(inspectEdit(advisor, kLocal, withTail, kLocal, withTail), wantUnchanged("", true, false), "AC5 identical text with U+0000: unchanged, legacy");
    expectMap(inspectEdit(advisor, kLocal, QStringLiteral("http://localhost/") + fffd(), kLocal, QStringLiteral("http://localhost/") + fffd() + fffd()),
        wantInvalid("bad-character", "invalid.bad-character", "This is not a valid address: it contains a space, a control character or a character that is not ASCII."),
        "AC5 one replacement character is not two");
}

void ac6NoLeakAndNoStateInTheMeta()
{
    ProviderAddressAdvisor advisor;
    LogGuard log;

    // a secret-like sentinel in every place of the input never reaches a value of the map
    const QString secret = QStringLiteral("SECRETSENTINEL");
    const QStringList inputs = {QStringLiteral("http://user:") + secret + QStringLiteral("@localhost/v1?token=") + secret,
        QStringLiteral("http://localhost/") + secret + QStringLiteral("?k=") + secret, QStringLiteral("ftp://") + secret, secret,
        QStringLiteral("http://") + secret + QStringLiteral(".example.com/"), QStringLiteral("http://localhost/v1/") + secret + QStringLiteral("\x01")};
    for (const QString& input : inputs) {
        for (const QString& kind : {kLocal, kCompat, kOpenai, QStringLiteral("weird")}) {
            const QVariantMap map = inspectNew(advisor, kind, input);
            bool leak = false;
            for (const QString& key : kKeys) leak = leak || map.value(key).toString().contains(secret);
            check(!leak, "AC6 no value contains the secret sentinel (" + kind.toStdString() + ")");
            const QVariantMap editMap = inspectEdit(advisor, kind, input, kind, input);
            leak = false;
            for (const QString& key : kKeys) leak = leak || editMap.value(key).toString().contains(secret);
            check(!leak, "AC6 no value contains the secret sentinel in edit mode (" + kind.toStdString() + ")");
        }
    }
    // the only free-form output is the canonical address of an ACCEPTED loopback (no userinfo, no query)
    const QVariantMap accepted = inspectNew(advisor, kLocal, QStringLiteral("http://LOCALHOST:11434/v1"));
    check(stringIs(accepted, "canonical", QStringLiteral("http://localhost:11434/v1")), "AC6 the accepted canonical is the one allowed echo of address data");
    const QVariantMap refused = inspectNew(advisor, kLocal, QStringLiteral("http://user:") + secret + QStringLiteral("@localhost/?q=1"));
    check(stringIs(refused, "canonical", QString()), "AC6 a refused address has no canonical (no echo of userinfo/query)");

    // the hint table is closed: the sentences of every status/problem pair are the same on every call
    QSet<QString> idsSeen;
    for (const InvalidRow& row : invalidTable()) {
        for (const QString& input : row.inputs) {
            const QVariantMap map = inspectNew(advisor, kLocal, input);
            idsSeen.insert(map.value(QStringLiteral("hintId")).toString());
            check(stringIs(map, "text", q(row.text)), std::string("AC6 the sentence of ") + row.token + " is fixed for every input");
        }
    }
    check(idsSeen.size() == 14, "AC6 14 distinct invalid.<token> hint ids");

    check(log.messages() == 0, "AC6 no Qt message at all while the advisor works");

    // the meta object: ONE constant property, ONE invokable, no signal, no slot declared by the class (no timer, no worker, no event)
    const QMetaObject& meta = ProviderAddressAdvisor::staticMetaObject;
    int signalsDeclared = 0;
    int slotsDeclared = 0;
    int methodsDeclared = 0;
    for (int i = meta.methodOffset(); i < meta.methodCount(); ++i) {
        const QMetaMethod method = meta.method(i);
        if (method.methodType() == QMetaMethod::Signal) ++signalsDeclared;
        if (method.methodType() == QMetaMethod::Slot) ++slotsDeclared;
        if (method.methodType() == QMetaMethod::Method) ++methodsDeclared;
    }
    check(signalsDeclared == 0 && slotsDeclared == 0 && methodsDeclared == 1, "AC6 the class declares exactly one invokable and no signal/slot");
    check(meta.propertyCount() - meta.propertyOffset() == 1, "AC6 exactly one declared property");
    const int presetIndex = meta.indexOfProperty("ollamaPreset");
    check(presetIndex >= 0 && meta.property(presetIndex).isConstant() && !meta.property(presetIndex).hasNotifySignal() && !meta.property(presetIndex).isWritable(),
        "AC6 ollamaPreset is a read-only CONSTANT property without a notify signal");
    const int inspectIndex = meta.indexOfMethod("inspect(QString,QString,QString,QString,bool)");
    check(inspectIndex >= 0 && meta.method(inspectIndex).methodType() == QMetaMethod::Method && meta.method(inspectIndex).returnMetaType().id() == QMetaType::QVariantMap,
        "AC6 inspect(QString,QString,QString,QString,bool) is invokable and returns a QVariantMap");

    // the invokable works through the meta system with the same result (the way QML calls it)
    QVariantMap viaMeta;
    const bool invoked = QMetaObject::invokeMethod(&advisor, "inspect", Qt::DirectConnection, Q_RETURN_ARG(QVariantMap, viaMeta),
        Q_ARG(QString, kLocal), Q_ARG(QString, QStringLiteral("http://localhost:11434/v1")), Q_ARG(QString, QString()), Q_ARG(QString, QString()), Q_ARG(bool, false));
    check(invoked, "AC6 the invokable can be called through the meta object");
    expectMap(viaMeta, wantValid("loopback", QStringLiteral("http://localhost:11434/v1"), false, false), "AC6 the meta call gives the literal result");
    check(advisor.children().isEmpty() && advisor.parent() == nullptr, "AC6 inspect created no child object");
}

void ac7Preset()
{
    ProviderAddressAdvisor advisor;
    const QString preset = QStringLiteral("http://localhost:11434/v1");
    check(advisor.ollamaPreset() == preset, "AC7 the typed getter is exactly http://localhost:11434/v1");
    check(advisor.property("ollamaPreset").toString() == preset && advisor.property("ollamaPreset").typeId() == QMetaType::QString, "AC7 the property reads the same literal");
    check(advisor.ollamaPreset() == advisor.ollamaPreset(), "AC7 stable");
    // the preset is NOT the 13th key of the map, and it is a valid accepted address (a hint only: nothing is probed)
    expectMap(inspectNew(advisor, kLocal, advisor.ollamaPreset()), wantValid("loopback", preset, false, false), "AC7 the preset is accepted as a local address and is its own canonical form");
    expectMap(inspectNew(advisor, kCompat, advisor.ollamaPreset()), wantValid("loopback", preset, false, false), "AC7 and as an OpenAI-compatible address");
    check(!inspectNew(advisor, kLocal, preset).contains(QStringLiteral("ollamaPreset")), "AC7 the preset is a separate property, not a key of the map");
}

// ================================================================================================================================
// A-path: the real Qt catalog controller and the real service over in-memory repositories
// ================================================================================================================================

struct CatalogRig {
    app::InMemoryProviderRepository providers;
    app::InMemoryModelRepository models;
    app::ProviderCatalogService service {providers, models};
    ProviderCatalogController controller {service, nullptr};
};

/// Seeds a record straight into the repository: legacy bytes that the service itself would never store (a fixture bypass, never a product path).
void seed(CatalogRig& rig, const std::string& id, const std::string& name, const std::string& kind, const std::string& baseUrl,
    std::optional<std::string> reference)
{
    app::Provider provider;
    provider.id = id;
    provider.name = name;
    provider.kind = kind;
    provider.baseUrl = baseUrl;
    provider.enabled = true;
    provider.credentialReference = std::move(reference);
    provider.createdAt = std::chrono::system_clock::now();
    provider.updatedAt = provider.createdAt;
    const auto inserted = rig.providers.insert(std::move(provider));
    check(inserted.success(), "A-path fixture: seed " + id);
    rig.controller.refresh();
}

std::optional<app::Provider> current(CatalogRig& rig, const std::string& id)
{
    const auto found = rig.service.findProvider(id);
    if (!found.success() || !found.value().has_value()) return std::nullopt;
    return found.value();
}

/// The form's snapshot of a record: the VISIBLE values, exactly like openForEdit (QString::fromStdString of the stored values).
struct Snapshot {
    QString kind;
    QString baseUrl;
};

Snapshot snapshotOf(CatalogRig& rig, const std::string& id)
{
    const auto provider = current(rig, id);
    check(provider.has_value(), "A-path fixture: snapshot of " + id);
    if (!provider) return {};
    return {textOf(provider->kind), textOf(provider->baseUrl)};
}

struct Outcome {
    QVariantMap hint;
    bool saved = false;
};

/// advisor.inspect over the snapshot, then the REAL controller update with a valid name.
Outcome editThroughController(CatalogRig& rig, const ProviderAddressAdvisor& advisor, const std::string& id, const QString& name, const QString& kind,
    const QString& text, const Snapshot& snapshot)
{
    Outcome outcome;
    outcome.hint = advisor.inspect(kind, text, snapshot.kind, snapshot.baseUrl, true);
    outcome.saved = rig.controller.updateProvider(textOf(id), name, kind, text);
    return outcome;
}

constexpr const char* kRef = "opaque-synthetic-ref-1";

void ap1EditUnchangedPreservesBytes()
{
    ProviderAddressAdvisor advisor;
    struct Legacy { const char* label; std::string bytes; };
    const Legacy legacy[] = {
        {"empty", ""},
        {"whitespace", "  \t "},
        {"invalid scheme", "ftp://x"},
        {"non-canonical accepted", "HTTP://LOCALHOST:11434/v1/"},
        {"remote", "http://example.com/v1"},
        {"private", "http://192.168.1.5:11434/v1"},
        {"non-UTF-8 (0xFF 0xFE)", std::string("http://localhost/") + bytes({0xFF, 0xFE})},
        {"non-UTF-8 lone continuation", std::string("http://localhost/v1") + bytes({0x80})},
        {"embedded NUL with a tail", std::string("http://localhost/v1") + std::string(1, '\0') + "tail"},
        {"NUL only", std::string(1, '\0')},
        {"real U+FFFD bytes (EF BF BD)", std::string("http://localhost/") + bytes({0xEF, 0xBF, 0xBD})},
        {"NBSP bytes (C2 A0)", bytes({0xC2, 0xA0}) + "http://localhost/v1"}};
    int n = 0;
    for (const Legacy& item : legacy) {
        for (const char* kind : {"local", "openai_compatible"}) {
            CatalogRig rig;
            const std::string id = "p" + std::to_string(++n);
            seed(rig, id, "old name", kind, item.bytes, std::string(kRef));
            const Snapshot snapshot = snapshotOf(rig, id);
            const std::string label = std::string("AP1 ") + item.label + " (" + kind + ")";

            // rename with the unchanged visible text and kind
            const Outcome renamed = editThroughController(rig, advisor, id, QStringLiteral("renamed"), textOf(kind), snapshot.baseUrl, snapshot);
            check(stringIs(renamed.hint, "status", QStringLiteral("unchanged")) && boolIs(renamed.hint, "saveAllowed", true), label + ": the advisor says unchanged / save allowed");
            check(renamed.saved, label + ": the real controller accepted the rename (parity at a fixed record)");
            const auto after = current(rig, id);
            check(after.has_value() && after->baseUrl == item.bytes, label + ": the stored BYTES are exactly the legacy bytes after the rename");
            check(after.has_value() && after->name == "renamed" && after->kind == kind, label + ": the name changed, the kind did not");
            check(after.has_value() && after->credentialReference == std::optional<std::string>(kRef), label + ": the opaque reference is preserved");
            check(rig.controller.lastError().isEmpty(), label + ": no error recorded");
        }
    }
}

void ap2ChangedAddressAndKind()
{
    ProviderAddressAdvisor advisor;
    struct Change {
        const char* label;
        const char* storedKind;
        std::string storedBytes;
        const char* newKind;
        QString newText;
        bool allowed;
        std::string expectedBytes;   // when allowed: the canonical bytes; otherwise the (unchanged) stored bytes
    };
    const std::string exactTail = std::string("http://localhost/v1") + std::string(1, '\0') + "tail";
    const std::vector<Change> changes = {
        {"changed valid -> canonical", "local", "http://localhost/old", "local", QStringLiteral("HTTP://LOCALHOST:11434/v1/"), true, "http://localhost:11434/v1"},
        {"changed to a canonical text", "local", "ftp://legacy", "local", QStringLiteral("http://localhost:11434/v1"), true, "http://localhost:11434/v1"},
        {"changed invalid", "local", "http://localhost/ok", "local", QStringLiteral("ftp://x"), false, "http://localhost/ok"},
        {"changed policy-refused remote", "local", "http://localhost/ok", "local", QStringLiteral("http://example.com"), false, "http://localhost/ok"},
        {"changed policy-refused private", "local", "http://localhost/ok", "openai_compatible", QStringLiteral("http://192.168.1.5/v1"), false, "http://localhost/ok"},
        {"changed to empty", "local", "http://localhost/ok", "local", QString(), false, "http://localhost/ok"},
        {"changed to whitespace", "local", "http://localhost/ok", "local", QStringLiteral("   "), false, "http://localhost/ok"},
        {"kind change, same valid text", "local", "http://localhost/v1", "openai_compatible", QStringLiteral("http://localhost/v1"), true, "http://localhost/v1"},
        {"kind change, same non-canonical text", "local", "HTTP://LOCALHOST/v1/", "openai_compatible", QStringLiteral("HTTP://LOCALHOST/v1/"), true, "http://localhost/v1"},
        {"kind change, same invalid text", "local", "ftp://x", "openai_compatible", QStringLiteral("ftp://x"), false, "ftp://x"},
        {"kind change, same empty text", "local", "", "openai_compatible", QString(), false, ""},
        {"kind change, same private text", "openai_compatible", "http://10.0.0.1/", "local", QStringLiteral("http://10.0.0.1/"), false, "http://10.0.0.1/"},
        {"cloud -> local, empty text", "openai", "", "local", QString(), false, ""},
        {"cloud -> local, valid text", "openai", "http://localhost:11434/v1", "local", QStringLiteral("http://localhost:11434/v1"), true, "http://localhost:11434/v1"},
        {"cloud -> local, junk text", "anthropic", "junk", "local", QStringLiteral("junk"), false, "junk"},
        {"local -> cloud, same legacy junk", "local", "junk", "openai", QStringLiteral("junk"), true, "junk"},
        {"added ASCII space", "local", "http://localhost/v1", "local", QStringLiteral("http://localhost/v1 "), true, "http://localhost/v1"},
        {"added leading ASCII spaces and a tab", "local", "http://localhost/v1", "local", QStringLiteral("  \thttp://localhost/v1"), true, "http://localhost/v1"},
        {"added NBSP", "local", "http://localhost/v1", "local", QStringLiteral("http://localhost/v1") + nbsp(), false, "http://localhost/v1"},
        {"text before U+0000 vs a snapshot with a tail", "local", exactTail, "local", QStringLiteral("http://localhost/v1"), true, "http://localhost/v1"},
        {"text with a tail vs a clean snapshot", "local", "http://localhost/v1", "local", QStringLiteral("http://localhost/v1") + nul() + QStringLiteral("tail"), false, "http://localhost/v1"},
        {"non-UTF-8 record, kind changed, same visible text", "local", std::string("http://localhost/") + bytes({0xFF}), "openai_compatible",
            QStringLiteral("http://localhost/") + fffd(), false, std::string("http://localhost/") + bytes({0xFF})},
        {"non-UTF-8 record, address edited to a valid one", "local", std::string("http://localhost/") + bytes({0xFF}), "local",
            QStringLiteral("http://localhost:1234/v1"), true, "http://localhost:1234/v1"},
        {"NUL record, kind changed, same visible text", "local", exactTail, "openai_compatible", QStringLiteral("http://localhost/v1") + nul() + QStringLiteral("tail"), false, exactTail}};
    int n = 0;
    for (const Change& item : changes) {
        CatalogRig rig;
        const std::string id = "c" + std::to_string(++n);
        seed(rig, id, "n", item.storedKind, item.storedBytes, std::string(kRef));
        const Snapshot snapshot = snapshotOf(rig, id);
        // the text of an "unchanged"-looking kind change is the VISIBLE snapshot text where the case says so
        const std::string label = std::string("AP2 ") + item.label;
        const Outcome outcome = editThroughController(rig, advisor, id, QStringLiteral("n"), textOf(item.newKind), item.newText, snapshot);
        check(boolIs(outcome.hint, "saveAllowed", item.allowed), label + ": the advisor's saveAllowed is " + (item.allowed ? "true" : "false"));
        check(outcome.saved == item.allowed, label + ": the real controller agrees with the advisor (parity of the address decision)");
        const auto after = current(rig, id);
        check(after.has_value() && after->baseUrl == item.expectedBytes, label + ": the stored bytes are exactly the expected bytes");
        check(after.has_value() && after->kind == (item.allowed ? item.newKind : item.storedKind), label + ": the kind follows the decision");
        check(after.has_value() && after->credentialReference == std::optional<std::string>(kRef), label + ": the reference is preserved");
        if (item.allowed) {
            const bool canonicalExpected = stringIs(outcome.hint, "status", QStringLiteral("valid"));
            if (canonicalExpected) check(stringIs(outcome.hint, "canonical", textOf(item.expectedBytes)), label + ": the advisor's canonical equals the bytes the service stored");
        } else {
            check(!rig.controller.lastError().isEmpty(), label + ": a refusal records an error (the command did not run)");
        }
    }
}

void ap3CreateWithLiteralSubmitText()
{
    ProviderAddressAdvisor advisor;
    struct Create {
        const char* label;
        const char* kind;
        QString submitText;
        bool allowed;
        std::string expectedBytes;
    };
    const std::vector<Create> creates = {
        {"valid", "local", QStringLiteral("http://localhost:11434/v1"), true, "http://localhost:11434/v1"},
        {"non-canonical", "local", QStringLiteral("HTTP://LOCALHOST:11434/v1/"), true, "http://localhost:11434/v1"},
        {"ASCII padding left in the text (parser trims)", "openai_compatible", QStringLiteral("  http://localhost/v1  "), true, "http://localhost/v1"},
        // The future form JS-trims a create text: NBSP is removed by JS String.trim(). The literal below is the text that trim is EXPECTED to
        // produce; this test does not run the form and does not prove the trim. The untrimmed NBSP text is shown next as invalid/refused.
        {"expected JS-trimmed text (NBSP already removed)", "local", QStringLiteral("http://localhost:11434/v1"), true, "http://localhost:11434/v1"},
        {"untrimmed leading NBSP", "local", nbsp() + QStringLiteral("http://localhost:11434/v1"), false, ""},
        {"empty", "local", QString(), false, ""},
        {"whitespace only", "openai_compatible", QStringLiteral("  \t "), false, ""},
        {"invalid scheme", "local", QStringLiteral("ftp://localhost"), false, ""},
        {"userinfo", "local", QStringLiteral("http://u:p@localhost/"), false, ""},
        {"policy remote", "local", QStringLiteral("http://example.com/v1"), false, ""},
        {"policy private", "openai_compatible", QStringLiteral("http://192.168.0.2:1234/v1"), false, ""},
        {"too long", "local", QStringLiteral("http://localhost/") + QString(2100, QLatin1Char('a')), false, ""},
        {"unknown kind", "ollama", QStringLiteral("http://localhost:11434/v1"), false, ""},
        {"cloud with an empty text (the form's D10 may forbid Save; the service accepts)", "openai", QString(), true, ""},
        {"cloud with junk (kept as given, ignored)", "anthropic", QStringLiteral("not a url"), true, "not a url"}};
    for (const Create& item : creates) {
        CatalogRig rig;
        const std::string label = std::string("AP3 create ") + item.label;
        const QVariantMap hint = inspectNew(advisor, textOf(item.kind), item.submitText);
        const QString id = rig.controller.createProvider(QStringLiteral("name"), textOf(item.kind), item.submitText);
        check(boolIs(hint, "saveAllowed", item.allowed), label + ": the advisor's saveAllowed is " + (item.allowed ? "true" : "false"));
        check(id.isEmpty() != item.allowed, label + ": the real createProvider agrees with the advisor");
        const auto all = rig.service.listProviders();
        check(all.success() && all.value().size() == (item.allowed ? 1u : 0u), label + ": exactly the expected number of records exists");
        if (item.allowed && all.success() && all.value().size() == 1)
            check(all.value()[0].baseUrl == item.expectedBytes, label + ": the stored bytes are the expected canonical/given bytes");
        if (!item.allowed) check(!rig.controller.lastError().isEmpty(), label + ": the refusal is reported");
    }
}

void ap4CloudEditAndCommandBoundaries()
{
    ProviderAddressAdvisor advisor;
    {   // cloud edit: the advisor says not_applicable/allowed for any text; the service stores the given bytes
        for (const char* kind : {"openai", "anthropic"}) {
            for (const std::string& stored : {std::string(), std::string("junk"), std::string("http://x@y/?z")}) {
                CatalogRig rig;
                seed(rig, "k", "n", kind, stored, std::string(kRef));
                const Snapshot snapshot = snapshotOf(rig, "k");
                const std::string label = std::string("AP4 cloud ") + kind + " stored [" + stored + "]";
                const Outcome same = editThroughController(rig, advisor, "k", QStringLiteral("renamed"), textOf(kind), snapshot.baseUrl, snapshot);
                check(stringIs(same.hint, "status", QStringLiteral("not_applicable")) && boolIs(same.hint, "saveAllowed", true) && same.saved, label + ": rename allowed and accepted");
                check(current(rig, "k")->baseUrl == stored && current(rig, "k")->credentialReference == std::optional<std::string>(kRef), label + ": bytes and reference preserved");
                const Outcome cleared = editThroughController(rig, advisor, "k", QStringLiteral("renamed"), textOf(kind), QString(), snapshot);
                check(boolIs(cleared.hint, "saveAllowed", true) && cleared.saved && current(rig, "k")->baseUrl.empty(),
                    label + ": an empty cloud address is allowed by the advisor and accepted by the service (the form's D10 is a separate UI layer)");
            }
        }
    }

    {   // the snapshot and the CURRENT record differ: the advisor describes the snapshot, the real save decides on the current bytes
        ProviderAddressAdvisor adv;
        {   // (a) legacy invalid snapshot "unchanged"; meanwhile the record became valid and different -> save REFUSES (nothing rewritten)
            CatalogRig rig;
            seed(rig, "m1", "n", "local", "ftp://legacy", std::string(kRef));
            const Snapshot snapshot = snapshotOf(rig, "m1");
            const auto other = rig.service.updateProvider({"m1", "n", "local", "http://localhost:9/other", std::string(kRef)});
            check(other.success(), "AP4 mismatch (a): the record was changed by another call after the form was opened");
            const Outcome outcome = editThroughController(rig, adv, "m1", QStringLiteral("renamed"), QStringLiteral("local"), snapshot.baseUrl, snapshot);
            expectMap(outcome.hint, wantUnchanged("", true, false), "AP4 mismatch (a): the advisor still describes the SNAPSHOT (unchanged, legacy)");
            check(!outcome.saved, "AP4 mismatch (a): the real save compared with the CURRENT bytes, judged the old text and refused it");
            check(current(rig, "m1")->baseUrl == "http://localhost:9/other" && current(rig, "m1")->name == "n", "AP4 mismatch (a): the record keeps the other edit untouched (no silent preservation of the snapshot)");
        }
        {   // (b) non-canonical but acceptable snapshot "unchanged"; meanwhile changed -> save SUCCEEDS but writes the canonical form of the old text
            CatalogRig rig;
            seed(rig, "m2", "n", "local", "HTTP://LOCALHOST/V1", std::string(kRef));
            const Snapshot snapshot = snapshotOf(rig, "m2");
            const auto other = rig.service.updateProvider({"m2", "n", "local", "http://localhost:9/other", std::string(kRef)});
            check(other.success(), "AP4 mismatch (b): the record was changed by another call after the form was opened");
            const Outcome outcome = editThroughController(rig, adv, "m2", QStringLiteral("renamed"), QStringLiteral("local"), snapshot.baseUrl, snapshot);
            expectMap(outcome.hint, wantUnchanged("loopback", false, false), "AP4 mismatch (b): the advisor still says unchanged (kept as it is)");
            check(outcome.saved, "AP4 mismatch (b): the real save accepted (the text is acceptable)");
            check(current(rig, "m2")->baseUrl == "http://localhost/V1",
                "AP4 mismatch (b): the CANONICAL form of the old text was written over the other edit - the advisor cannot see this, only the real path decides");
        }
        {   // (c) the record disappeared / the name is empty: the advisor promises nothing about those errors
            CatalogRig rig;
            seed(rig, "m3", "n", "local", "http://localhost/v1", std::nullopt);
            const Snapshot snapshot = snapshotOf(rig, "m3");
            const QVariantMap hint = adv.inspect(QStringLiteral("local"), snapshot.baseUrl, snapshot.kind, snapshot.baseUrl, true);
            check(boolIs(hint, "saveAllowed", true), "AP4 boundary: the address is allowed");
            check(!rig.controller.updateProvider(QStringLiteral("m3"), QString(), QStringLiteral("local"), snapshot.baseUrl), "AP4 boundary: an empty NAME is refused by the real command, not predicted by the advisor");
            check(!rig.controller.updateProvider(QStringLiteral("no-such-id"), QStringLiteral("x"), QStringLiteral("local"), snapshot.baseUrl),
                "AP4 boundary: a missing record is refused by the real command, not predicted by the advisor");
            check(current(rig, "m3")->baseUrl == "http://localhost/v1" && current(rig, "m3")->name == "n", "AP4 boundary: both refusals changed nothing");
        }
    }
}

// ================================================================================================================================
// Bridge
// ================================================================================================================================

struct Workspace {
    fs::path root;
    explicit Workspace(const std::string& tag)
    {
        root = fs::temp_directory_path() / ("aio-l16c-" + tag + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root);
    }
    ~Workspace()
    {   // only OUR OWN verified root: a child of the temp directory whose name carries our prefix
        std::error_code ignored;
        // fs::equivalent: the temp directory may be spelled with a trailing separator (TEMP=C:\aio-t\), which a plain path == does not equate
        std::error_code same;
        const bool own = root.has_filename() && fs::equivalent(root.parent_path(), fs::temp_directory_path(), same) && !same
            && root.filename().string().rfind("aio-l16c-", 0) == 0;
        if (!own) {
            fault("refused to remove an unverified root: " + root.string());
            return;
        }
        fs::remove_all(root, ignored);
        if (fs::exists(root, ignored)) fault("the temporary root could not be removed: " + root.string());
    }
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
    [[nodiscard]] QString databasePath() const { return QString::fromStdWString((root / "state" / "orchestrator.sqlite3").wstring()); }
};

void checkBridgeAdvisor(BackendBridge& bridge, const std::string& label)
{
    ProviderAddressAdvisor& advisor = bridge.providerAddressAdvisor();
    check(bridge.providerAddress() != nullptr && bridge.providerAddress() == &advisor && bridge.providerAddress() == bridge.providerAddress(),
        label + ": the QObject* getter and the typed accessor are the same stable non-null object");
    check(bridge.property("providerAddress").value<QObject*>() == &advisor, label + ": the Q_PROPERTY reads the same object through the meta object");
    const int index = bridge.metaObject()->indexOfProperty("providerAddress");
    check(index >= 0 && bridge.metaObject()->property(index).isConstant(), label + ": providerAddress is a CONSTANT property");
    check(advisor.parent() == &bridge, label + ": the advisor is a child of the bridge (heap member)");
    check(qobject_cast<ProviderAddressAdvisor*>(bridge.providerAddress()) == &advisor, label + ": the QObject* is a ProviderAddressAdvisor");
    check(advisor.ollamaPreset() == QStringLiteral("http://localhost:11434/v1"), label + ": the preset through the bridge member");
    expectMap(advisor.inspect(QStringLiteral("local"), QStringLiteral("HTTP://LOCALHOST:11434/v1/"), QString(), QString(), false),
        wantValid("loopback", QStringLiteral("http://localhost:11434/v1"), true, false), label + ": the same pure result through the bridge");
    expectMap(advisor.inspect(QStringLiteral("openai"), QString(), QString(), QString(), false), wantCloud(), label + ": cloud through the bridge");
}

void bridgeCases()
{
    {   // a real heap bridge over its own temporary SQLite database
        Workspace work("bridge");
        auto bridge = std::make_unique<BackendBridge>(work.databasePath(), nullptr);
        check(bridge->storageAvailable(), "BRIDGE: the disposable database opened");
        checkBridgeAdvisor(*bridge, "BRIDGE");

        // the advisor is stateless: a catalog operation of the SAME bridge changes nothing in its answers and creates no object
        ProviderAddressAdvisor* before = &bridge->providerAddressAdvisor();
        const QVariantMap beforeMap = before->inspect(QStringLiteral("local"), QStringLiteral("http://localhost/v1"), QString(), QString(), false);
        const QString pid = bridge->providerCatalogController().createProvider(QStringLiteral("p"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:9/v1"));
        check(!pid.isEmpty(), "BRIDGE: a provider through the real catalog controller");
        check(&bridge->providerAddressAdvisor() == before, "BRIDGE: the advisor object is the same after a catalog change");
        check(before->inspect(QStringLiteral("local"), QStringLiteral("http://localhost/v1"), QString(), QString(), false) == beforeMap,
            "BRIDGE: the answer did not change after a catalog change (no catalog state)");
        // parity through the bridge's own controller at a fixed record
        const QVariantMap hint = before->inspect(QStringLiteral("local"), QStringLiteral("http://example.com"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:9/v1"), true);
        check(boolIs(hint, "saveAllowed", false) && !bridge->providerCatalogController().updateProvider(pid, QStringLiteral("p"), QStringLiteral("local"), QStringLiteral("http://example.com")),
            "BRIDGE: a refused address is refused by the bridge's real controller as well");
        bridge.reset();
    }
    {   // storage down: the advisor still exists and answers with the same pure result
        Workspace work("down");
        const fs::path blocker = work.root / "blocker";
        {
            std::ofstream file(blocker, std::ios::binary);
            file << "x";
        }
        auto bridge = std::make_unique<BackendBridge>(QString::fromStdWString((blocker / "sub" / "orchestrator.sqlite3").wstring()), nullptr);
        check(!bridge->storageAvailable(), "BRIDGE storage-down: the storage is unavailable");
        checkBridgeAdvisor(*bridge, "BRIDGE storage-down");
        bridge.reset();
    }
}

}  // namespace

void runAdvisorTests()
{
    ac1ClosedMapAndDefaults();
    ac2KindTable();
    ac3AllAddressProblems();
    ac4PolicyAndAccepted();
    ac5Unchanged();
    ac6NoLeakAndNoStateInTheMeta();
    ac7Preset();
    ap1EditUnchangedPreservesBytes();
    ap2ChangedAddressAndKind();
    ap3CreateWithLiteralSubmitText();
    ap4CloudEditAndCommandBoundaries();
    bridgeCases();
}
