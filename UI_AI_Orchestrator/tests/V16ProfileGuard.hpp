#pragma once

// L1-7b (design sections 95 rev2 and 98): the fail-closed PROFILE GUARD of the manual V16 host.
//
// One small, header-only responsibility: take the ONE value of `--profile-root`, decide whether it may become a NEW profile directory, create
// exactly that one directory atomically and write a marker of its origin. Nothing here opens a database, creates a runtime or a window, reads a
// key, logs or counts requests: the audit lives in V16RunAudit, the composition in V16ManualHostMain.
//
// Rules (every refusal is a FIXED code; there is no fallback and no "default" branch anywhere):
//   - the path must be absolute with a drive letter ("X:" followed by a separator); no UNC / "\\?\" / "\\.\" prefix, no control character,
//     no empty, "." or ".." component, no ':' beyond the drive letter (alternate streams), none of < > " | ? *, no trailing dot or space in a
//     component, no device name (CON, PRN, AUX, NUL, COM1-9, LPT1-9, with or without an extension) in any component, no trailing separator;
//   - the PARENT must exist and be a real directory; the LEAF must NOT exist (an existing leaf is refused unconditionally: no reuse, no
//     marker trust, no "empty directory is fine");
//   - no existing ancestor (drive root ... parent) may be a reparse point (junction / symlink): refused, not "followed to see where it goes";
//   - the canonical parent + leaf is compared COMPONENT-wise and case-insensitively with every protected root: equal, inside a protected root
//     and CONTAINING a protected root are refused ("AIOrchestrator2" is not inside "AIOrchestrator");
//   - only the leaf is created (one level, atomic: mkdir fails if it exists), then re-validated; the marker is created exclusively
//     (QIODevice::NewOnly). A failure never opens a database and never removes anything.
// The marker is evidence of ORIGIN for the run's evidence file, not a permission to reopen a profile.

#include <QByteArray>
#include <QChar>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <algorithm>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <knownfolders.h>
#endif

namespace v16 {

// ---- the command line ---------------------------------------------------------------------------------------------------

struct HostArguments {
    bool ok = false;
    QString code;          // fixed code when !ok
    QString profileRoot;   // exactly the value given, when ok
};

/// `args` are the arguments AFTER the program name. The ONLY accepted form is `--profile-root <value>` (two tokens). `--reuse`, a duplicate,
/// a missing/empty value, `--profile-root=<value>` and anything else are refused with a fixed code.
[[nodiscard]] inline HostArguments parseHostArguments(const QStringList& args)
{
    HostArguments result;
    bool seen = false;
    QString value;
    for (int i = 0; i < args.size(); ++i) {
        const QString& token = args[i];
        if (token == QLatin1String("--reuse")) {
            result.code = QStringLiteral("cli.reuse_rejected");
            return result;
        }
        if (token == QLatin1String("--profile-root")) {
            if (seen) {
                result.code = QStringLiteral("cli.profile_root_duplicate");
                return result;
            }
            seen = true;
            if (i + 1 >= args.size()) {
                result.code = QStringLiteral("cli.profile_root_missing_value");
                return result;
            }
            value = args[++i];
            if (value.isEmpty()) {
                result.code = QStringLiteral("cli.profile_root_empty");
                return result;
            }
            continue;
        }
        result.code = QStringLiteral("cli.unknown_argument");
        return result;
    }
    if (!seen) {
        result.code = QStringLiteral("cli.profile_root_required");
        return result;
    }
    result.ok = true;
    result.profileRoot = value;
    return result;
}

// ---- protected roots ----------------------------------------------------------------------------------------------------

/// The roots of the OWNER's profile: `<Roaming>\AIOrchestrator` and `<Local>\AIOrchestrator`, from the Windows KNOWN-FOLDER API (the same
/// source Qt uses), never from %APPDATA% or any environment variable. Nothing under them is read, listed or opened. Empty + a fixed code on
/// any failure; non-Windows: always a failure (the host is a Windows tool).
[[nodiscard]] inline QStringList knownFolderProtectedRoots(QString* errorCode)
{
    QStringList roots;
#if defined(_WIN32)
    const KNOWNFOLDERID* ids[] = {&FOLDERID_RoamingAppData, &FOLDERID_LocalAppData};
    for (const KNOWNFOLDERID* id : ids) {
        PWSTR raw = nullptr;
        const HRESULT status = SHGetKnownFolderPath(*id, KF_FLAG_DONT_VERIFY, nullptr, &raw);
        if (FAILED(status) || raw == nullptr) {
            if (raw != nullptr) CoTaskMemFree(raw);
            if (errorCode != nullptr) *errorCode = QStringLiteral("known_folder.failed");
            return {};
        }
        const QString base = QString::fromWCharArray(raw);
        CoTaskMemFree(raw);
        if (base.isEmpty()) {
            if (errorCode != nullptr) *errorCode = QStringLiteral("known_folder.empty");
            return {};
        }
        roots.push_back(QDir::cleanPath(base + QStringLiteral("/AIOrchestrator")));
    }
    if (errorCode != nullptr) errorCode->clear();
#else
    if (errorCode != nullptr) *errorCode = QStringLiteral("known_folder.unsupported_platform");
#endif
    return roots;
}

// ---- the profile --------------------------------------------------------------------------------------------------------

struct ProfileResult {
    bool ok = false;
    QString code;           // fixed code when !ok
    QString root;           // canonical new leaf (forward slashes)
    QString markerPath;
    QString databasePath;   // <root>/orchestrator.sqlite
    QString evidencePath;   // <root>/v16-evidence.jsonl
    QString runId;
    QString utc;
};

namespace detail {

inline bool isDeviceName(QString component)
{
    // the name before the first dot, trailing spaces trimmed, any case
    const int dot = component.indexOf(QLatin1Char('.'));
    if (dot >= 0) component.truncate(dot);
    component = component.trimmed().toUpper();
    if (component == QLatin1String("CON") || component == QLatin1String("PRN") || component == QLatin1String("AUX") || component == QLatin1String("NUL"))
        return true;
    if (component.size() == 4 && (component.startsWith(QLatin1String("COM")) || component.startsWith(QLatin1String("LPT")))
        && component[3] >= QLatin1Char('1') && component[3] <= QLatin1Char('9'))
        return true;
    return false;
}

/// Lower-case components of a cleaned absolute path ("C:/a/b" -> {"c:", "a", "b"}).
inline QStringList componentsOf(const QString& path)
{
    QString cleaned = QDir::cleanPath(path);
    QStringList parts = cleaned.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (QString& part : parts) part = part.toLower();
    return parts;
}

[[nodiscard]] inline bool isPrefix(const QStringList& shorter, const QStringList& longer)
{
    if (shorter.size() > longer.size()) return false;
    for (int i = 0; i < shorter.size(); ++i) {
        if (shorter[i] != longer[i]) return false;
    }
    return true;
}

#if defined(_WIN32)
/// -1: the attributes cannot be read and the item is NOT simply absent; -2: absent; otherwise the attribute bits.
inline qint64 attributesOf(const QString& nativePath)
{
    const DWORD attributes = GetFileAttributesW(reinterpret_cast<LPCWSTR>(nativePath.utf16()));
    if (attributes != INVALID_FILE_ATTRIBUTES) return static_cast<qint64>(attributes);
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return -2;
    return -1;
}
#endif

/// Lexical validation. On success fills the drive ("C:") and the components after it (>= 1: the last one is the leaf).
inline QString validateLexical(const QString& requested, QString* drive, QStringList* components)
{
    if (requested.isEmpty()) return QStringLiteral("path.empty");
    for (const QChar c : requested) {
        if (c.unicode() < 0x20 || c.unicode() == 0x7F) return QStringLiteral("path.control_char");
    }
    if (requested.startsWith(QLatin1String("\\\\")) || requested.startsWith(QLatin1String("//"))) return QStringLiteral("path.unc_or_prefix");
    const bool driveForm = requested.size() >= 3 && requested[0].isLetter() && requested[0].unicode() < 0x80 && requested[1] == QLatin1Char(':')
        && (requested[2] == QLatin1Char('\\') || requested[2] == QLatin1Char('/'));
    if (!driveForm) return QStringLiteral("path.not_absolute");
    if (requested.endsWith(QLatin1Char('\\')) || requested.endsWith(QLatin1Char('/'))) return QStringLiteral("path.trailing_separator");

    QString rest = requested.mid(3);
    rest.replace(QLatin1Char('\\'), QLatin1Char('/'));
    const QStringList parts = rest.split(QLatin1Char('/'));
    if (parts.isEmpty() || (parts.size() == 1 && parts[0].isEmpty())) return QStringLiteral("path.no_leaf");
    for (const QString& part : parts) {
        if (part.isEmpty()) return QStringLiteral("path.empty_component");
        if (part == QLatin1String(".") || part == QLatin1String("..")) return QStringLiteral("path.dot_component");
        if (part.contains(QLatin1Char(':'))) return QStringLiteral("path.stream_or_colon");
        for (const QChar c : part) {
            if (c == QLatin1Char('<') || c == QLatin1Char('>') || c == QLatin1Char('"') || c == QLatin1Char('|') || c == QLatin1Char('?') || c == QLatin1Char('*'))
                return QStringLiteral("path.bad_character");
        }
        if (part.endsWith(QLatin1Char('.')) || part.endsWith(QLatin1Char(' '))) return QStringLiteral("path.trailing_dot_space");
        if (isDeviceName(part)) return QStringLiteral("path.device_name");
    }
    *drive = requested.left(2).toUpper();
    *components = parts;
    return {};
}

/// The protected-root rule on a canonical leaf path.
inline bool touchesProtectedRoot(const QString& canonicalLeaf, const QStringList& protectedRoots)
{
    const QStringList leaf = componentsOf(canonicalLeaf);
    for (const QString& root : protectedRoots) {
        QStringList forms;
        forms.push_back(QDir::cleanPath(root));
        const QString canonical = QFileInfo(root).canonicalFilePath();   // empty when the root does not exist
        if (!canonical.isEmpty()) forms.push_back(canonical);
        for (const QString& form : forms) {
            const QStringList protectedParts = componentsOf(form);
            if (protectedParts.isEmpty()) continue;
            if (isPrefix(protectedParts, leaf) || isPrefix(leaf, protectedParts)) return true;   // equal / inside / containing
        }
    }
    return false;
}

} // namespace detail

/// Validates `requested`, creates the new leaf and its marker. `protectedRoots` are explicit (tests pass substitutes). Never opens a database.
[[nodiscard]] inline ProfileResult prepareProfile(const QString& requested, const QStringList& protectedRoots)
{
    ProfileResult result;
    auto fail = [&result](const char* code) {
        result.ok = false;
        result.code = QString::fromLatin1(code);
        return result;
    };

#if !defined(_WIN32)
    Q_UNUSED(requested)
    Q_UNUSED(protectedRoots)
    return fail("platform.unsupported");
#else
    QString drive;
    QStringList components;
    const QString lexical = detail::validateLexical(requested, &drive, &components);
    if (!lexical.isEmpty()) {
        result.code = lexical;
        return result;
    }
    const QString leafName = components.last();
    // the native path of the drive root plus the first `count` components (count 0: "C:\", count n-1: the parent, count n: the leaf)
    const auto nativeOf = [&](int count) { return drive + QStringLiteral("\\") + components.mid(0, count).join(QLatin1Char('\\')); };
    const int last = static_cast<int>(components.size());
    const QString parentNative = nativeOf(last - 1);

    // every existing ancestor from the drive root to the parent: a real directory, not a reparse point
    for (int count = 0; count <= last - 1; ++count) {
        const qint64 attributes = detail::attributesOf(nativeOf(count));
        if (attributes == -2) return fail(count == last - 1 ? "parent.missing" : "ancestor.missing");
        if (attributes < 0) return fail("ancestor.unreadable");
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return fail("ancestor.reparse");
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) return fail("ancestor.not_directory");
    }

    const QString leafNative = nativeOf(last);
    const qint64 leafAttributes = detail::attributesOf(leafNative);
    if (leafAttributes == -1) return fail("leaf.unreadable");
    if (leafAttributes != -2) return fail("leaf.exists");

    const QString canonicalParent = QFileInfo(parentNative).canonicalFilePath();
    if (canonicalParent.isEmpty()) return fail("canonical.failed");
    const QString canonicalLeaf = QDir::cleanPath(canonicalParent + QLatin1Char('/') + leafName);
    if (detail::touchesProtectedRoot(canonicalLeaf, protectedRoots)) return fail("path.protected_root");

    // the ONE atomic creation: a single directory level; it fails when the leaf appeared in the meantime
    if (!QDir(canonicalParent).mkdir(leafName)) return fail("create.failed");

    // re-validate what was created (the window between the check and the creation); nothing is removed on failure
    const qint64 created = detail::attributesOf(QDir::toNativeSeparators(canonicalLeaf));
    if (created < 0 || (created & FILE_ATTRIBUTE_DIRECTORY) == 0 || (created & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return fail("create.revalidate_failed");
    const QString createdCanonical = QFileInfo(canonicalLeaf).canonicalFilePath();
    if (createdCanonical.isEmpty() || detail::componentsOf(createdCanonical) != detail::componentsOf(canonicalLeaf)) return fail("create.path_mismatch");
    if (detail::touchesProtectedRoot(createdCanonical, protectedRoots)) return fail("create.revalidate_failed");

    result.runId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    result.utc = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    result.root = createdCanonical;
    result.markerPath = createdCanonical + QStringLiteral("/V16_PROFILE_MARKER");
    result.databasePath = createdCanonical + QStringLiteral("/orchestrator.sqlite");
    result.evidencePath = createdCanonical + QStringLiteral("/v16-evidence.jsonl");

    QFile marker(result.markerPath);
    if (!marker.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return fail("marker.failed");
    QJsonObject body;
    body.insert(QStringLiteral("version"), 1);
    body.insert(QStringLiteral("runId"), result.runId);
    body.insert(QStringLiteral("utc"), result.utc);
    body.insert(QStringLiteral("profileRoot"), result.root);
    const QByteArray bytes = QJsonDocument(body).toJson(QJsonDocument::Compact) + '\n';
    if (marker.write(bytes) != bytes.size() || !marker.flush()) return fail("marker.failed");
    marker.close();
    if (marker.error() != QFileDevice::NoError) return fail("marker.failed");

    result.ok = true;
    result.code.clear();
    return result;
#endif
}

} // namespace v16
