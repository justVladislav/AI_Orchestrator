// L1-7b (design sections 95 rev2 and 98): tests of the V16 profile guard (V16ProfileGuard.hpp).
//
// Headless, filesystem only inside this test's OWN temporary directory (QTemporaryDir). The protected roots are SUBSTITUTES inside that directory:
// nothing of the owner's profile (Roaming/Local AIOrchestrator, its database, backups, locks) is read, listed or opened, no database, no
// BackendBridge/BackendRuntime, no QGuiApplication, no QML. Expected values are literal fixed codes and literal paths, never recomputed by the
// guard itself. Own counters (exported through the three functions at the end); a failure prints its label and never aborts.

#include "V16ProfileGuard.hpp"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#if defined(_WIN32)
#include <winioctl.h>
#endif

#include <cstddef>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;
int g_skips = 0;

void check(bool condition, const std::string& what)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

void skip(const std::string& what)
{
    ++g_skips;
    std::cerr << "SKIP: " << what << '\n';
}

std::string str(const QString& text)
{
    return text.toStdString();
}

QStringList entriesOf(const QString& dir)
{
    return QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
}

QByteArray bytesOf(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return file.readAll();
}

bool writeFile(const QString& path, const QByteArray& content)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    return file.write(content) == content.size();
}

#if defined(_WIN32)
/// The layout of the mount-point (junction) reparse buffer; the DDK header that declares REPARSE_DATA_BUFFER is not part of the SDK.
struct MountPointBuffer {
    ULONG reparseTag;
    USHORT reparseDataLength;
    USHORT reserved;
    USHORT substituteNameOffset;
    USHORT substituteNameLength;
    USHORT printNameOffset;
    USHORT printNameLength;
    WCHAR pathBuffer[1];
};

/// Creates `link` (a new directory) as a junction to the existing directory `target`. false when the volume or the rights do not allow it.
bool makeJunction(const QString& link, const QString& target)
{
    const std::wstring linkNative = QDir::toNativeSeparators(link).toStdWString();
    const std::wstring targetNative = QDir::toNativeSeparators(target).toStdWString();
    if (!CreateDirectoryW(linkNative.c_str(), nullptr)) return false;
    HANDLE handle = CreateFileW(linkNative.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        RemoveDirectoryW(linkNative.c_str());
        return false;
    }
    const std::wstring substitute = L"\\??\\" + targetNative;
    const std::wstring print = targetNative;
    const USHORT substituteBytes = static_cast<USHORT>(substitute.size() * sizeof(WCHAR));
    const USHORT printBytes = static_cast<USHORT>(print.size() * sizeof(WCHAR));
    const std::size_t pathBytes = static_cast<std::size_t>(substituteBytes) + sizeof(WCHAR) + printBytes + sizeof(WCHAR);
    const std::size_t total = offsetof(MountPointBuffer, pathBuffer) + pathBytes;
    std::vector<char> raw(total, 0);
    auto* buffer = reinterpret_cast<MountPointBuffer*>(raw.data());
    buffer->reparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    buffer->reparseDataLength = static_cast<USHORT>(total - 8);   // everything after the 8-byte header
    buffer->substituteNameOffset = 0;
    buffer->substituteNameLength = substituteBytes;
    buffer->printNameOffset = static_cast<USHORT>(substituteBytes + sizeof(WCHAR));
    buffer->printNameLength = printBytes;
    std::memcpy(buffer->pathBuffer, substitute.data(), substituteBytes);
    std::memcpy(reinterpret_cast<char*>(buffer->pathBuffer) + substituteBytes + sizeof(WCHAR), print.data(), printBytes);
    DWORD returned = 0;
    const BOOL ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, raw.data(), static_cast<DWORD>(total), nullptr, 0, &returned, nullptr);
    CloseHandle(handle);
    if (!ok) {
        RemoveDirectoryW(linkNative.c_str());
        return false;
    }
    return true;
}

/// Removes the junction ITSELF (never its target).
void removeJunction(const QString& link)
{
    RemoveDirectoryW(QDir::toNativeSeparators(link).toStdWString().c_str());
}
#endif

// ---- the command line ----------------------------------------------------------------------------------------------------

void commandLineTests()
{
    struct Row {
        QStringList args;
        QString code;   // empty: accepted
        QString value;
    };
    const std::vector<Row> rows = {
        {{}, QStringLiteral("cli.profile_root_required"), {}},
        {{QStringLiteral("--profile-root")}, QStringLiteral("cli.profile_root_missing_value"), {}},
        {{QStringLiteral("--profile-root"), QString()}, QStringLiteral("cli.profile_root_empty"), {}},
        {{QStringLiteral("--profile-root"), QStringLiteral("C:\\a"), QStringLiteral("--profile-root"), QStringLiteral("C:\\b")}, QStringLiteral("cli.profile_root_duplicate"), {}},
        {{QStringLiteral("--reuse")}, QStringLiteral("cli.reuse_rejected"), {}},
        {{QStringLiteral("--profile-root"), QStringLiteral("C:\\a"), QStringLiteral("--reuse")}, QStringLiteral("cli.reuse_rejected"), {}},
        {{QStringLiteral("--reuse"), QStringLiteral("--profile-root"), QStringLiteral("C:\\a")}, QStringLiteral("cli.reuse_rejected"), {}},
        {{QStringLiteral("--profile-root=C:\\a")}, QStringLiteral("cli.unknown_argument"), {}},
        {{QStringLiteral("C:\\a")}, QStringLiteral("cli.unknown_argument"), {}},
        {{QStringLiteral("--PROFILE-ROOT"), QStringLiteral("C:\\a")}, QStringLiteral("cli.unknown_argument"), {}},
        {{QStringLiteral("--profile-root"), QStringLiteral("C:\\a"), QStringLiteral("extra")}, QStringLiteral("cli.unknown_argument"), {}},
        {{QStringLiteral("--profile-root"), QStringLiteral("C:\\a")}, QString(), QStringLiteral("C:\\a")},
    };
    int index = 0;
    for (const Row& row : rows) {
        const v16::HostArguments parsed = v16::parseHostArguments(row.args);
        const std::string label = "cli row " + std::to_string(index++);
        if (row.code.isEmpty()) {
            check(parsed.ok && parsed.code.isEmpty() && parsed.profileRoot == row.value, label + ": accepted with exactly the given value");
        } else {
            check(!parsed.ok && parsed.code == row.code && parsed.profileRoot.isEmpty(), label + ": refused with " + str(row.code) + " (got " + str(parsed.code) + ")");
        }
    }
    // A value that looks like a flag is a VALUE (the next token after --profile-root); the path rules then refuse it.
    const v16::HostArguments flagLike = v16::parseHostArguments({QStringLiteral("--profile-root"), QStringLiteral("--reuse")});
    check(flagLike.ok && flagLike.profileRoot == QStringLiteral("--reuse"), "cli: the token after --profile-root is the value, even when it looks like a flag");
    const v16::ProfileResult refused = v16::prepareProfile(flagLike.profileRoot, {});
    check(!refused.ok && refused.code == QStringLiteral("path.not_absolute"), "cli: such a value is refused by the path rules (path.not_absolute)");
}

void knownFolderTests()
{
    QString code = QStringLiteral("preset");
    const QStringList roots = v16::knownFolderProtectedRoots(&code);
    check(roots.size() == 2 && code.isEmpty(), "known folders: exactly two roots (Roaming, Local), no error code");
    for (const QString& root : roots) {
        check(QDir::isAbsolutePath(root) && root.toLower().endsWith(QStringLiteral("/aiorchestrator")), "known folders: an absolute '<known folder>/AIOrchestrator': " + str(root));
        check(!root.contains(QLatin1Char('\\')), "known folders: forward-slash form: " + str(root));
    }
}

// ---- the path rules (no filesystem change may result) --------------------------------------------------------------------

void lexicalTests(const QString& base)
{
    const QStringList before = entriesOf(base);
    struct Row {
        QString requested;
        const char* code;
    };
    const std::vector<Row> rows = {
        {QString(), "path.empty"},
        {QStringLiteral("relative\\x"), "path.not_absolute"},
        {QStringLiteral("x"), "path.not_absolute"},
        {QStringLiteral("C:"), "path.not_absolute"},
        {QStringLiteral("C:x"), "path.not_absolute"},
        {QStringLiteral("1:\\x"), "path.not_absolute"},
        {QStringLiteral("\\x"), "path.not_absolute"},
        {QStringLiteral("\\\\server\\share\\x"), "path.unc_or_prefix"},
        {QStringLiteral("//server/share/x"), "path.unc_or_prefix"},
        {QStringLiteral("\\\\?\\C:\\x"), "path.unc_or_prefix"},
        {QStringLiteral("\\\\.\\C:\\x"), "path.unc_or_prefix"},
        {QStringLiteral("C:\\"), "path.trailing_separator"},
        {QStringLiteral("C:\\x\\"), "path.trailing_separator"},
        {QStringLiteral("C:/x/"), "path.trailing_separator"},
        {QStringLiteral("C:\\a\\..\\b"), "path.dot_component"},
        {QStringLiteral("C:\\a\\.\\b"), "path.dot_component"},
        {QStringLiteral("C:\\.."), "path.dot_component"},
        {QStringLiteral("C:\\a\\\\b"), "path.empty_component"},
        {QStringLiteral("C:\\a:b"), "path.stream_or_colon"},
        {QStringLiteral("C:\\a\\b:stream"), "path.stream_or_colon"},
        {QStringLiteral("C:\\a<b"), "path.bad_character"},
        {QStringLiteral("C:\\a>b"), "path.bad_character"},
        {QStringLiteral("C:\\a\"b"), "path.bad_character"},
        {QStringLiteral("C:\\a|b"), "path.bad_character"},
        {QStringLiteral("C:\\a?b"), "path.bad_character"},
        {QStringLiteral("C:\\a*b"), "path.bad_character"},
        {QStringLiteral("C:\\a."), "path.trailing_dot_space"},
        {QStringLiteral("C:\\a "), "path.trailing_dot_space"},
        {QStringLiteral("C:\\a\\b. "), "path.trailing_dot_space"},
        {QStringLiteral("C:\\CON"), "path.device_name"},
        {QStringLiteral("C:\\x\\nul.txt"), "path.device_name"},
        {QStringLiteral("C:\\x\\Com1"), "path.device_name"},
        {QStringLiteral("C:\\x\\LPT9.log"), "path.device_name"},
        {QStringLiteral("C:\\aux\\y"), "path.device_name"},
        {QStringLiteral("C:\\x\\PRN"), "path.device_name"},
        {QStringLiteral("C:\\a") + QChar(QLatin1Char('\x01')) + QStringLiteral("b"), "path.control_char"},
        {QStringLiteral("C:\\a\tb"), "path.control_char"},
        {QStringLiteral("C:\\a") + QChar(QLatin1Char('\x7f')), "path.control_char"},
        {base + QStringLiteral("/CON"), "path.device_name"},
        {base + QStringLiteral("/a/../b"), "path.dot_component"},
    };
    int index = 0;
    for (const Row& row : rows) {
        const v16::ProfileResult result = v16::prepareProfile(row.requested, {});
        const std::string label = "lexical row " + std::to_string(index++);
        check(!result.ok && result.code == QString::fromLatin1(row.code) && result.root.isEmpty() && result.markerPath.isEmpty(),
            label + ": refused with " + row.code + " (got " + str(result.code) + ")");
    }
    check(entriesOf(base) == before, "lexical refusals created nothing in the test directory");
}

// ---- the filesystem rules ------------------------------------------------------------------------------------------------

void creationTests(const QString& base)
{
    // 1. the happy path: one new leaf, exactly the marker inside, nothing else.
    const QString requested = base + QStringLiteral("/profile-a");
    const v16::ProfileResult created = v16::prepareProfile(requested, {});
    check(created.ok && created.code.isEmpty(), "create: a new leaf under an existing parent is accepted (code '" + str(created.code) + "')");
    const QString canonicalBase = QFileInfo(base).canonicalFilePath();
    check(created.root == canonicalBase + QStringLiteral("/profile-a"), "create: the root is the canonical parent plus the leaf: " + str(created.root));
    check(created.markerPath == created.root + QStringLiteral("/V16_PROFILE_MARKER"), "create: marker path is the literal <root>/V16_PROFILE_MARKER");
    check(created.databasePath == created.root + QStringLiteral("/orchestrator.sqlite"), "create: database path is the literal <root>/orchestrator.sqlite");
    check(created.evidencePath == created.root + QStringLiteral("/v16-evidence.jsonl"), "create: evidence path is the literal <root>/v16-evidence.jsonl");
    check(QFileInfo(created.root).isDir(), "create: the leaf exists as a directory");
    check(entriesOf(created.root) == QStringList {QStringLiteral("V16_PROFILE_MARKER")}, "create: the leaf holds exactly the marker (no database, no evidence file was created by the guard)");
    check(!QFile::exists(created.databasePath) && !QFile::exists(created.evidencePath), "create: the guard never creates or opens the database");
    check(created.runId.size() == 36 && created.runId.count(QLatin1Char('-')) == 4, "create: the run id is a hyphenated UUID: " + str(created.runId));
    check(created.utc.endsWith(QLatin1Char('Z')), "create: the UTC time is in UTC form: " + str(created.utc));

    const QByteArray markerBytes = bytesOf(created.markerPath);
    const QJsonDocument marker = QJsonDocument::fromJson(markerBytes);
    check(marker.isObject() && markerBytes.endsWith('\n') && markerBytes.count('\n') == 1, "create: the marker is exactly one JSON line");
    const QJsonObject body = marker.object();
    check(body.value(QStringLiteral("version")).toInt() == 1 && body.value(QStringLiteral("runId")).toString() == created.runId
            && body.value(QStringLiteral("utc")).toString() == created.utc && body.value(QStringLiteral("profileRoot")).toString() == created.root,
        "create: the marker carries version 1, the run id, the UTC time and the root");
    check(body.keys().size() == 4, "create: the marker has exactly four keys (no host data, no names)");

    // 2. the SAME path again: an existing leaf is refused unconditionally and nothing changes (no reuse).
    const v16::ProfileResult again = v16::prepareProfile(requested, {});
    check(!again.ok && again.code == QStringLiteral("leaf.exists"), "reuse: an existing leaf (even one the guard made) is refused: " + str(again.code));
    check(bytesOf(created.markerPath) == markerBytes && entriesOf(created.root) == QStringList {QStringLiteral("V16_PROFILE_MARKER")}, "reuse: the refusal changed nothing");
    // same leaf, different spelling and case
    const v16::ProfileResult spelled = v16::prepareProfile(QDir::toNativeSeparators(base) + QStringLiteral("\\PROFILE-A"), {});
    check(!spelled.ok && spelled.code == QStringLiteral("leaf.exists"), "reuse: backslashes and another case reach the same leaf and are refused: " + str(spelled.code));

    // 3. an existing EMPTY directory and an existing FILE as the leaf
    check(QDir(base).mkdir(QStringLiteral("empty-leaf")), "fixture: empty-leaf");
    const v16::ProfileResult emptyLeaf = v16::prepareProfile(base + QStringLiteral("/empty-leaf"), {});
    check(!emptyLeaf.ok && emptyLeaf.code == QStringLiteral("leaf.exists") && entriesOf(base + QStringLiteral("/empty-leaf")).isEmpty(), "reuse: an empty directory is not 'fine': refused and still empty: " + str(emptyLeaf.code));
    check(writeFile(base + QStringLiteral("/file-leaf"), "keep"), "fixture: file-leaf");
    const v16::ProfileResult fileLeaf = v16::prepareProfile(base + QStringLiteral("/file-leaf"), {});
    check(!fileLeaf.ok && fileLeaf.code == QStringLiteral("leaf.exists") && bytesOf(base + QStringLiteral("/file-leaf")) == "keep", "reuse: an existing file as the leaf is refused and untouched: " + str(fileLeaf.code));

    // 4. the parent and the ancestors
    const v16::ProfileResult noParent = v16::prepareProfile(base + QStringLiteral("/nope/leaf"), {});
    check(!noParent.ok && noParent.code == QStringLiteral("parent.missing") && !QFileInfo::exists(base + QStringLiteral("/nope")), "parent: a missing parent is refused and NOT created: " + str(noParent.code));
    const v16::ProfileResult noGrand = v16::prepareProfile(base + QStringLiteral("/n1/n2/leaf"), {});
    check(!noGrand.ok && noGrand.code == QStringLiteral("ancestor.missing") && !QFileInfo::exists(base + QStringLiteral("/n1")), "parent: a missing grandparent is refused and NOT created: " + str(noGrand.code));
    const v16::ProfileResult fileParent = v16::prepareProfile(base + QStringLiteral("/file-leaf/leaf"), {});
    check(!fileParent.ok && fileParent.code == QStringLiteral("ancestor.not_directory"), "parent: a file as the parent is refused: " + str(fileParent.code));
    const v16::ProfileResult missingDrive = v16::prepareProfile(QStringLiteral("Q:\\v16-no-such-drive\\leaf"), {});
    check(!missingDrive.ok && missingDrive.root.isEmpty() && !missingDrive.code.isEmpty(), "parent: a path on a drive that does not exist is refused with a fixed code: " + str(missingDrive.code));

    // 5. spellings: forward slashes and backslashes both create
    const v16::ProfileResult forward = v16::prepareProfile(base + QStringLiteral("/fwd"), {});
    check(forward.ok && forward.root == canonicalBase + QStringLiteral("/fwd"), "spelling: forward slashes are accepted: " + str(forward.code));
    const v16::ProfileResult backward = v16::prepareProfile(QDir::toNativeSeparators(base) + QStringLiteral("\\bwd"), {});
    check(backward.ok && backward.root == canonicalBase + QStringLiteral("/bwd"), "spelling: backslashes are accepted: " + str(backward.code));
    check(forward.runId != backward.runId && forward.runId != created.runId, "spelling: every profile gets its own run id");
}

void protectedRootTests(const QString& base)
{
    // equal (another case), the root itself does not exist
    {
        const QStringList roots = {base + QStringLiteral("/Prot")};
        const v16::ProfileResult result = v16::prepareProfile(base + QStringLiteral("/prot"), roots);
        check(!result.ok && result.code == QStringLiteral("path.protected_root") && !QFileInfo::exists(base + QStringLiteral("/Prot")), "protected: equal to a protected root in another case is refused and NOT created: " + str(result.code));
    }
    // inside an existing protected root
    {
        check(QDir(base).mkdir(QStringLiteral("Prot2")), "fixture: Prot2");
        const QStringList roots = {base + QStringLiteral("/Prot2")};
        const v16::ProfileResult result = v16::prepareProfile(base + QStringLiteral("/prot2/child"), roots);
        check(!result.ok && result.code == QStringLiteral("path.protected_root") && entriesOf(base + QStringLiteral("/Prot2")).isEmpty(), "protected: a child of a protected root is refused and nothing appears inside it: " + str(result.code));
    }
    // CONTAINING a protected root (the leaf does not exist yet, the root lies below it)
    {
        const QStringList roots = {base + QStringLiteral("/Outer/Inner")};
        const v16::ProfileResult result = v16::prepareProfile(base + QStringLiteral("/outer"), roots);
        check(!result.ok && result.code == QStringLiteral("path.protected_root") && !QFileInfo::exists(base + QStringLiteral("/Outer")), "protected: a leaf that CONTAINS a protected root is refused and NOT created: " + str(result.code));
    }
    // a sibling with the same prefix is NOT inside ("AIOrchestrator2" next to "AIOrchestrator")
    {
        const QStringList roots = {base + QStringLiteral("/Sib")};
        const v16::ProfileResult result = v16::prepareProfile(base + QStringLiteral("/Sib2"), roots);
        check(result.ok && QFileInfo(base + QStringLiteral("/Sib2")).isDir(), "protected: a sibling sharing a name prefix is not inside the protected root: " + str(result.code));
    }
    // the root is given with backslashes, the request with forward slashes and another case
    {
        const QStringList roots = {QDir::toNativeSeparators(base) + QStringLiteral("\\ProtB")};
        const v16::ProfileResult result = v16::prepareProfile(base + QStringLiteral("/protb"), roots);
        check(!result.ok && result.code == QStringLiteral("path.protected_root"), "protected: spelling and case of the substitute root do not matter: " + str(result.code));
    }
    // the SECOND of several roots matches
    {
        const QStringList roots = {base + QStringLiteral("/Other1"), base + QStringLiteral("/ProtC")};
        const v16::ProfileResult result = v16::prepareProfile(base + QStringLiteral("/ProtC"), roots);
        check(!result.ok && result.code == QStringLiteral("path.protected_root"), "protected: every root of the list is compared, not only the first: " + str(result.code));
    }
}

void reparseTests(const QString& base)
{
#if defined(_WIN32)
    const QString target = base + QStringLiteral("/junction-target");
    const QString link = base + QStringLiteral("/junction-link");
    check(QDir(base).mkdir(QStringLiteral("junction-target")), "fixture: junction-target");
    if (!makeJunction(link, target)) {
        skip("reparse: this volume/account cannot create a junction; the ancestor.reparse and leaf-junction rules were NOT exercised");
        return;
    }
    // a junction as the PARENT: refused, and nothing appears in its target
    const v16::ProfileResult viaJunction = v16::prepareProfile(link + QStringLiteral("/leaf"), {});
    check(!viaJunction.ok && viaJunction.code == QStringLiteral("ancestor.reparse"), "reparse: a junction in the ancestor chain is refused, not followed: " + str(viaJunction.code));
    check(entriesOf(target).isEmpty(), "reparse: nothing was created inside the junction's target");
    // a junction as the LEAF: it exists, so it is refused as an existing leaf
    const v16::ProfileResult asLeaf = v16::prepareProfile(link, {});
    check(!asLeaf.ok && asLeaf.code == QStringLiteral("leaf.exists"), "reparse: a junction as the leaf is an existing leaf: " + str(asLeaf.code));
    check(entriesOf(target).isEmpty(), "reparse: the junction's target is untouched by the leaf refusal");
    removeJunction(link);   // the junction only, never the target's contents
    check(!QFileInfo::exists(link) && QFileInfo(target).isDir(), "reparse: the junction is gone, the target is still there");
#else
    skip("reparse: not a Windows build");
#endif
}

} // namespace

namespace v16tests {

void runProfileGuardTests()
{
    commandLineTests();
    knownFolderTests();
    QTemporaryDir directory(QDir::tempPath() + QStringLiteral("/v16-guard-XXXXXX"));
    check(directory.isValid(), "fixture: the temporary test directory exists");
    if (!directory.isValid()) return;
    directory.setAutoRemove(true);
    const QString base = QFileInfo(directory.path()).canonicalFilePath();
    lexicalTests(base);
    creationTests(base);
    protectedRootTests(base);
    reparseTests(base);

    // Across ALL cases above (accepted and refused): the guard never created a database or an evidence file anywhere in its test tree.
    int databases = 0;
    int evidenceFiles = 0;
    int markers = 0;
    QDirIterator walk(base, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (walk.hasNext()) {
        const QString name = QFileInfo(walk.next()).fileName();
        if (name == QStringLiteral("orchestrator.sqlite")) ++databases;
        if (name == QStringLiteral("v16-evidence.jsonl")) ++evidenceFiles;
        if (name == QStringLiteral("V16_PROFILE_MARKER")) ++markers;
    }
    check(databases == 0 && evidenceFiles == 0, "whole tree: no database and no evidence file was created by any guard call");
    check(markers == 4, "whole tree: exactly four markers exist (profile-a, fwd, bwd, Sib2), one per ACCEPTED profile (got " + std::to_string(markers) + ")");
}

int profileGuardChecks() { return g_checks; }
int profileGuardFailures() { return g_failures; }
int profileGuardSkips() { return g_skips; }

} // namespace v16tests
