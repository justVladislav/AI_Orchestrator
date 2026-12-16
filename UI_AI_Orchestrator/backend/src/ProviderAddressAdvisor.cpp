#include <ai/ui/ProviderAddressAdvisor.hpp>

#include <ai/application/providers/ProviderEndpoint.hpp>

#include <QByteArray>

#include <algorithm>
#include <string>

namespace {

namespace app = ai::application;

/// The ONE definition of the Ollama address of the form.
constexpr const char* kOllamaPreset = "http://localhost:11434/v1";

/// One entry of the closed hint table: a stable id and a FIXED sentence. No sentence contains the input, the kind, a secret or any text
/// of an Application error; the same id always gives the same sentence.
struct Hint {
    const char* id;
    const char* text;
};

constexpr Hint kUnknownKind {"unknown-kind", "Unknown provider kind."};
constexpr Hint kNotApplicable {"not-applicable", "This kind uses a fixed endpoint; the address is not used."};
constexpr Hint kEmpty {"empty", "Enter the address of a server on this computer."};
constexpr Hint kPolicyRefused {
    "policy-refused", "Only an address on this computer is accepted (localhost, 127.0.0.1 or [::1])."};
constexpr Hint kValid {"valid", "The address is accepted."};
constexpr Hint kValidCanonical {"valid-canonical", "It will be saved in its canonical form."};
constexpr Hint kUnchanged {"unchanged", "The stored address is kept as it is."};
constexpr Hint kUnchangedLegacy {
    "unchanged-legacy", "The stored address would not be accepted today; a connection check will report it."};

/// The exhaustive table of the syntax problems that make status `invalid` (Empty has its own status and hint). The id is spelled out here
/// (it is the same spelling as addressProblemToken; a test pins every pair) and the sentence is a fixed reason per enumerator.
/// A value outside the enumerators (impossible today) falls to the last entry of the table, never to free text.
constexpr Hint kInvalidUnknown {"invalid.unknown", "This is not a valid address."};

Hint invalidHint(app::AddressProblem problem)
{
    switch (problem) {
    case app::AddressProblem::TooLong:
        return {"invalid.too-long", "This is not a valid address: it is too long."};
    case app::AddressProblem::BadCharacter:
        return {"invalid.bad-character",
            "This is not a valid address: it contains a space, a control character or a character that is not ASCII."};
    case app::AddressProblem::Backslash:
        return {"invalid.backslash", "This is not a valid address: it contains a backslash."};
    case app::AddressProblem::Percent:
        return {"invalid.percent", "This is not a valid address: it contains a percent sign."};
    case app::AddressProblem::Scheme:
        return {"invalid.scheme", "This is not a valid address: it must start with http:// or https://."};
    case app::AddressProblem::QueryOrFragment:
        return {"invalid.query-or-fragment", "This is not a valid address: it contains a query or a fragment."};
    case app::AddressProblem::Userinfo:
        return {"invalid.userinfo", "This is not a valid address: it contains a user name or a password."};
    case app::AddressProblem::Host:
        return {"invalid.host", "This is not a valid address: the host name is not valid."};
    case app::AddressProblem::Ipv4Form:
        return {"invalid.ipv4-form", "This is not a valid address: the IPv4 address is not valid."};
    case app::AddressProblem::Ipv6:
        return {"invalid.ipv6", "This is not a valid address: the IPv6 address is not valid."};
    case app::AddressProblem::Port:
        return {"invalid.port", "This is not a valid address: the port is not valid."};
    case app::AddressProblem::PathDotSegment:
        return {"invalid.path-dot-segment", "This is not a valid address: the path contains a . or .. segment."};
    case app::AddressProblem::EmptyPathSegment:
        return {"invalid.empty-path-segment", "This is not a valid address: the path contains an empty segment."};
    case app::AddressProblem::PathCharacter:
        return {"invalid.path-character", "This is not a valid address: the path contains a character that is not allowed."};
    case app::AddressProblem::None:
    case app::AddressProblem::Empty:
        break;
    }
    return kInvalidUnknown;
}

/// The enum mapping of section 76 (note the underscore: it is NOT addressClassName, which spells private-network with a hyphen).
QString classToken(app::AddressClass addressClass)
{
    switch (addressClass) {
    case app::AddressClass::Loopback: return QStringLiteral("loopback");
    case app::AddressClass::PrivateNetwork: return QStringLiteral("private_network");
    case app::AddressClass::Other: return QStringLiteral("other");
    }
    return QStringLiteral("other");
}

/// Exact UTF-8 of the visible text, length-aware (an embedded U+0000 stays one NUL byte; nothing is cut like a C string).
std::string utf8(const QString& value)
{
    const QByteArray bytes = value.toUtf8();
    return std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

bool hasPathEmptyNote(const std::vector<std::string>& notes)
{
    return std::find(notes.begin(), notes.end(), std::string(app::kEndpointNotePathEmpty)) != notes.end();
}

/// Every field starts from an explicit default; nothing of an earlier call exists (the map is built whole here).
struct Fields {
    QString status;
    QString code;
    QString problem;
    QString addressClass;
    QString canonical;
    bool canonicalDiffers {false};
    bool pathEmpty {false};
    bool legacyInvalid {false};
    QString requirement;
    bool saveAllowed {false};
    Hint hint {kUnknownKind};
};

QVariantMap toMap(const Fields& fields)
{
    QVariantMap map;
    map.insert(QStringLiteral("status"), fields.status);
    map.insert(QStringLiteral("code"), fields.code);
    map.insert(QStringLiteral("problem"), fields.problem);
    map.insert(QStringLiteral("addressClass"), fields.addressClass);
    map.insert(QStringLiteral("canonical"), fields.canonical);
    map.insert(QStringLiteral("canonicalDiffers"), fields.canonicalDiffers);
    map.insert(QStringLiteral("pathEmpty"), fields.pathEmpty);
    map.insert(QStringLiteral("legacyInvalid"), fields.legacyInvalid);
    map.insert(QStringLiteral("requirement"), fields.requirement);
    map.insert(QStringLiteral("saveAllowed"), fields.saveAllowed);
    map.insert(QStringLiteral("hintId"), QString::fromLatin1(fields.hint.id));
    map.insert(QStringLiteral("text"), QString::fromLatin1(fields.hint.text));
    return map;
}

/// The whole decision of the hint. Pure: it reads only its arguments and the existing Application functions.
Fields inspectAddress(
    const QString& kind, const QString& text, const QString& storedKind, const QString& storedBaseUrl, bool editMode)
{
    Fields fields;
    const std::string kindBytes = utf8(kind);

    // 1. The kind first. An unknown kind is never "optional by default" and never unchanged, whatever the edit snapshot says.
    const auto configurable = app::usesConfigurableEndpoint(kindBytes);
    const auto requirement = app::credentialRequirement(kindBytes);
    if (!configurable.success() || !requirement.success()) {
        fields.status = QStringLiteral("unknown_kind");
        fields.code = QStringLiteral("provider.unknown_kind");
        fields.requirement = QStringLiteral("unknown");
        fields.hint = kUnknownKind;
        return fields;
    }
    fields.requirement = requirement.value() == app::CredentialRequirement::Required ? QStringLiteral("required")
                                                                                     : QStringLiteral("optional");

    // 2. A fixed-endpoint (cloud) kind: the address is not used and is neither validated nor canonicalised.
    if (!configurable.value()) {
        fields.status = QStringLiteral("not_applicable");
        fields.saveAllowed = true;
        fields.hint = kNotApplicable;
        return fields;
    }

    const std::string textBytes = utf8(text);

    // 3. "Unchanged" is a statement about the VISIBLE form snapshot (kind and text, QString equality), not about stored bytes.
    //    The parse below is information only (class, path note, legacy warning); it never forbids the save.
    if (editMode && kind == storedKind && text == storedBaseUrl) {
        fields.status = QStringLiteral("unchanged");
        fields.saveAllowed = true;
        const auto accepted = app::parseProviderEndpoint(kindBytes, textBytes);
        const auto syntax = app::parseEndpointSyntax(textBytes);
        if (syntax.endpoint.has_value()) fields.addressClass = classToken(syntax.endpoint->addressClass);
        if (accepted.success()) {
            fields.pathEmpty = hasPathEmptyNote(accepted.value().notes);
            fields.hint = kUnchanged;
        } else {
            fields.legacyInvalid = true;
            fields.hint = kUnchangedLegacy;
        }
        return fields;
    }

    // 4. A new or changed configurable address: parseProviderEndpoint DECIDES, parseEndpointSyntax only EXPLAINS the refusal.
    const auto accepted = app::parseProviderEndpoint(kindBytes, textBytes);
    if (accepted.success()) {
        const app::ParsedProviderEndpoint& parsed = accepted.value();
        fields.status = QStringLiteral("valid");
        fields.saveAllowed = true;
        fields.addressClass = classToken(parsed.endpoint.addressClass);
        fields.canonical = QString::fromStdString(parsed.endpoint.canonical());
        fields.canonicalDiffers = fields.canonical != text;
        fields.pathEmpty = hasPathEmptyNote(parsed.notes);
        fields.hint = fields.canonicalDiffers ? kValidCanonical : kValid;
        return fields;
    }

    const auto syntax = app::parseEndpointSyntax(textBytes);
    if (syntax.problem == app::AddressProblem::Empty) {
        fields.status = QStringLiteral("empty");
        fields.code = QStringLiteral("provider.address_invalid");
        fields.hint = kEmpty;
    } else if (syntax.problem != app::AddressProblem::None) {
        fields.status = QStringLiteral("invalid");
        fields.code = QStringLiteral("provider.address_invalid");
        fields.problem = QString::fromLatin1(app::addressProblemToken(syntax.problem));
        fields.hint = invalidHint(syntax.problem);
    } else {
        // Valid syntax, refused by the policy of the first sub-stage.
        fields.status = QStringLiteral("policy_refused");
        fields.code = QStringLiteral("provider.address_policy_refused");
        if (syntax.endpoint.has_value()) fields.addressClass = classToken(syntax.endpoint->addressClass);
        fields.hint = kPolicyRefused;
    }
    return fields;
}

} // namespace

ProviderAddressAdvisor::ProviderAddressAdvisor(QObject* parent)
    : QObject(parent)
{
}

ProviderAddressAdvisor::~ProviderAddressAdvisor() = default;

QString ProviderAddressAdvisor::ollamaPreset() const
{
    return QString::fromLatin1(kOllamaPreset);
}

QVariantMap ProviderAddressAdvisor::inspect(
    const QString& kind, const QString& text, const QString& storedKind, const QString& storedBaseUrl, bool editMode) const
{
    return toMap(inspectAddress(kind, text, storedKind, storedBaseUrl, editMode));
}
