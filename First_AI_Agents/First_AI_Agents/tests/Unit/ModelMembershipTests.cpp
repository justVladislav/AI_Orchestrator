// L1-6b: the pure exact membership of discovered model ids in the provider catalog (ModelMembership). No Qt, no threads, no I/O.
// Every expected value is written by hand as a literal (bytes as byte lists), never computed by the code under test.
//
// What is proved: exact byte equality (M1), case (M2), leading/trailing space (M3), NFC vs NFD (M4), ids whose DISPLAY text would
// coincide (control byte vs U+FFFD; two long ids with a common prefix) judged independently (M5), the provider partition (M6),
// a disabled model still being "in catalog" (M7), ResultFailure / Exception giving Unknown rows with fixed codes and no error
// text (M8 / M8b), an empty catalog or empty id list (M9), repeated ids (M10), order and rows.size() == raw.size() in all three
// statuses (M11), and the closed tokens.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/application/providers/ModelMembership.hpp"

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

Model model(const std::string& provider, const std::string& apiId, bool enabled = true)
{
    Model result;
    result.id = provider + "/" + std::to_string(apiId.size());   // the catalog id is irrelevant for membership
    result.providerId = provider;
    result.apiModelId = apiId;
    result.enabled = enabled;
    return result;
}

CatalogReadOutcome ok(std::vector<Model> models)
{
    CatalogReadOutcome outcome;
    outcome.status = CatalogReadStatus::Ok;
    outcome.models = std::move(models);
    return outcome;
}

CatalogReadOutcome failedResult()
{
    CatalogReadOutcome outcome;
    outcome.status = CatalogReadStatus::ResultFailure;
    return outcome;
}

CatalogReadOutcome threw()
{
    CatalogReadOutcome outcome;
    outcome.status = CatalogReadStatus::Exception;
    return outcome;
}

bool rowIs(const ModelMembershipResult& result, std::size_t index, ModelMembership membership, bool enabled)
{
    return index < result.rows.size() && result.rows[index].membership == membership && result.rows[index].catalogEnabled == enabled;
}

void m1Exact()
{
    const auto result = computeModelMembership("p", {"alpha", "beta", "gamma"}, ok({model("p", "alpha"), model("p", "gamma")}));
    check(result.catalogRead, "M1 catalogRead");
    check(result.catalogErrorCode.empty(), "M1 no error code");
    check(result.rows.size() == 3, "M1 three rows");
    check(rowIs(result, 0, ModelMembership::InCatalog, true), "M1 alpha in catalog");
    check(rowIs(result, 1, ModelMembership::NotInCatalog, false), "M1 beta not in catalog");
    check(rowIs(result, 2, ModelMembership::InCatalog, true), "M1 gamma in catalog");
}

void m2Case()
{
    const auto result = computeModelMembership("p", {"GPT-X", "gpt-x"}, ok({model("p", "gpt-x")}));
    check(rowIs(result, 0, ModelMembership::NotInCatalog, false), "M2 upper case differs");
    check(rowIs(result, 1, ModelMembership::InCatalog, true), "M2 exact case matches");
}

void m3Space()
{
    const auto result = computeModelMembership("p", {" m", "m ", "m", "m\t"}, ok({model("p", "m")}));
    check(rowIs(result, 0, ModelMembership::NotInCatalog, false), "M3 leading space differs");
    check(rowIs(result, 1, ModelMembership::NotInCatalog, false), "M3 trailing space differs");
    check(rowIs(result, 2, ModelMembership::InCatalog, true), "M3 exact matches");
    check(rowIs(result, 3, ModelMembership::NotInCatalog, false), "M3 trailing tab differs");
}

void m4Normalisation()
{
    const std::string nfc = bytes({'c', 'a', 'f', 0xC3, 0xA9});          // "cafe" with U+00E9
    const std::string nfd = bytes({'c', 'a', 'f', 'e', 0xCC, 0x81});     // "cafe" + U+0301
    const auto result = computeModelMembership("p", {nfc, nfd}, ok({model("p", nfc)}));
    check(rowIs(result, 0, ModelMembership::InCatalog, true), "M4 NFC matches NFC");
    check(rowIs(result, 1, ModelMembership::NotInCatalog, false), "M4 NFD is another byte string");
}

void m5DisplayCollisions()
{
    // Both ids would be shown as "a" + U+FFFD + "b": one has a control byte, the other the real U+FFFD.
    const std::string control = bytes({'a', 0x01, 'b'});
    const std::string replacement = bytes({'a', 0xEF, 0xBF, 0xBD, 'b'});
    const std::string invalid = bytes({'a', 0xFF, 'b'});   // non-UTF-8 byte: also shown as U+FFFD
    {
        const auto result = computeModelMembership("p", {control, replacement, invalid}, ok({model("p", replacement)}));
        check(rowIs(result, 0, ModelMembership::NotInCatalog, false), "M5 control byte is not the replacement char");
        check(rowIs(result, 1, ModelMembership::InCatalog, true), "M5 replacement char matches itself");
        check(rowIs(result, 2, ModelMembership::NotInCatalog, false), "M5 invalid byte is not the replacement char");
    }
    {
        const auto result = computeModelMembership("p", {control, replacement, invalid}, ok({model("p", control), model("p", invalid)}));
        check(rowIs(result, 0, ModelMembership::InCatalog, true), "M5 control byte matches the control model");
        check(rowIs(result, 1, ModelMembership::NotInCatalog, false), "M5 replacement char not matched by the others");
        check(rowIs(result, 2, ModelMembership::InCatalog, true), "M5 invalid byte matches the invalid model");
    }
    // Two long ids (longer than the 125-byte display limit) with a common 130-byte prefix.
    const std::string prefix(130, 'x');
    const std::string longA = prefix + "A";
    const std::string longB = prefix + "B";
    const auto result = computeModelMembership("p", {longA, longB, prefix}, ok({model("p", longB)}));
    check(rowIs(result, 0, ModelMembership::NotInCatalog, false), "M5 long id A is not B");
    check(rowIs(result, 1, ModelMembership::InCatalog, true), "M5 long id B matches B");
    check(rowIs(result, 2, ModelMembership::NotInCatalog, false), "M5 the bare prefix is not B");
}

void m6ProviderPartition()
{
    const auto result = computeModelMembership(
        "p", {"shared", "only-q", "only-p"}, ok({model("q", "shared"), model("q", "only-q"), model("p", "only-p")}));
    check(rowIs(result, 0, ModelMembership::NotInCatalog, false), "M6 the same apiModelId of another provider does not count");
    check(rowIs(result, 1, ModelMembership::NotInCatalog, false), "M6 a model only of another provider does not count");
    check(rowIs(result, 2, ModelMembership::InCatalog, true), "M6 own model counts");
    // The provider id itself is compared by bytes as well.
    const auto other = computeModelMembership("P", {"only-p"}, ok({model("p", "only-p")}));
    check(rowIs(other, 0, ModelMembership::NotInCatalog, false), "M6 provider id is case sensitive");
}

void m7Disabled()
{
    const auto result = computeModelMembership("p", {"off", "on", "none"}, ok({model("p", "off", false), model("p", "on", true)}));
    check(rowIs(result, 0, ModelMembership::InCatalog, false), "M7 a disabled model is still in the catalog, enabled=false");
    check(rowIs(result, 1, ModelMembership::InCatalog, true), "M7 an enabled model has enabled=true");
    check(rowIs(result, 2, ModelMembership::NotInCatalog, false), "M7 a missing model has enabled=false");
}

void m8ResultFailure()
{
    const auto result = computeModelMembership("p", {"a", "b", "c"}, failedResult());
    check(!result.catalogRead, "M8 catalogRead is false");
    check(result.catalogErrorCode == "catalog.read_failed", "M8 fixed code catalog.read_failed");
    check(result.rows.size() == 3, "M8 three rows");
    for (std::size_t i = 0; i < 3; ++i) check(rowIs(result, i, ModelMembership::Unknown, false), "M8 row is Unknown, enabled=false");
    // A failed outcome that (wrongly) carries models still yields only Unknown rows.
    CatalogReadOutcome withModels = failedResult();
    withModels.models.push_back(model("p", "a"));
    const auto guarded = computeModelMembership("p", {"a"}, withModels);
    check(rowIs(guarded, 0, ModelMembership::Unknown, false), "M8 models of a failed outcome are ignored");
    check(!guarded.catalogRead, "M8 failed outcome is never read");
}

void m8bException()
{
    const auto result = computeModelMembership("p", {"a", "b"}, threw());
    check(!result.catalogRead, "M8b catalogRead is false");
    check(result.catalogErrorCode == "catalog.read_exception", "M8b fixed code catalog.read_exception");
    check(result.rows.size() == 2, "M8b two rows");
    for (std::size_t i = 0; i < 2; ++i) check(rowIs(result, i, ModelMembership::Unknown, false), "M8b row is Unknown, enabled=false");
    check(std::string(kCatalogReadFailedCode) != std::string(kCatalogReadExceptionCode), "M8b the two codes differ");
}

void m9Empty()
{
    const auto emptyCatalog = computeModelMembership("p", {"a", "b"}, ok({}));
    check(emptyCatalog.catalogRead, "M9 an empty catalog is a successful read");
    check(emptyCatalog.catalogErrorCode.empty(), "M9 an empty catalog has no error code");
    check(rowIs(emptyCatalog, 0, ModelMembership::NotInCatalog, false), "M9 empty catalog: not in catalog");
    check(rowIs(emptyCatalog, 1, ModelMembership::NotInCatalog, false), "M9 empty catalog: not in catalog (2)");

    const auto noIds = computeModelMembership("p", {}, ok({model("p", "a")}));
    check(noIds.catalogRead && noIds.rows.empty(), "M9 no ids: read ok, no rows");
    const auto noIdsFailed = computeModelMembership("p", {}, failedResult());
    check(!noIdsFailed.catalogRead && noIdsFailed.rows.empty() && noIdsFailed.catalogErrorCode == "catalog.read_failed",
          "M9 no ids with a failed read: code kept, no rows");
    const auto noIdsThrew = computeModelMembership("p", {}, threw());
    check(!noIdsThrew.catalogRead && noIdsThrew.rows.empty() && noIdsThrew.catalogErrorCode == "catalog.read_exception",
          "M9 no ids with an exception: code kept, no rows");
    const auto emptyId = computeModelMembership("p", {""}, ok({model("p", "")}));
    check(rowIs(emptyId, 0, ModelMembership::InCatalog, true), "M9 the empty id is compared like any other byte string");
}

void m10Repeats()
{
    const auto result = computeModelMembership("p", {"a", "a", "x", "a"}, ok({model("p", "a")}));
    check(result.rows.size() == 4, "M10 four rows for four ids");
    check(rowIs(result, 0, ModelMembership::InCatalog, true), "M10 first repeat");
    check(rowIs(result, 1, ModelMembership::InCatalog, true), "M10 second repeat");
    check(rowIs(result, 2, ModelMembership::NotInCatalog, false), "M10 other id between repeats");
    check(rowIs(result, 3, ModelMembership::InCatalog, true), "M10 third repeat");
}

void m11OrderAndSize()
{
    const std::vector<std::string> raw = {"z", "m", "a", "m", "q"};
    const auto okResult = computeModelMembership("p", raw, ok({model("p", "a"), model("p", "z", false)}));
    check(okResult.rows.size() == raw.size(), "M11 ok: rows.size == raw.size");
    check(rowIs(okResult, 0, ModelMembership::InCatalog, false), "M11 ok: z first (disabled)");
    check(rowIs(okResult, 1, ModelMembership::NotInCatalog, false), "M11 ok: m second");
    check(rowIs(okResult, 2, ModelMembership::InCatalog, true), "M11 ok: a third");
    check(rowIs(okResult, 3, ModelMembership::NotInCatalog, false), "M11 ok: m fourth");
    check(rowIs(okResult, 4, ModelMembership::NotInCatalog, false), "M11 ok: q fifth");
    check(computeModelMembership("p", raw, failedResult()).rows.size() == raw.size(), "M11 ResultFailure: rows.size == raw.size");
    check(computeModelMembership("p", raw, threw()).rows.size() == raw.size(), "M11 Exception: rows.size == raw.size");

    check(std::string(modelMembershipToken(ModelMembership::InCatalog)) == "in_catalog", "M11 token in_catalog");
    check(std::string(modelMembershipToken(ModelMembership::NotInCatalog)) == "not_in_catalog", "M11 token not_in_catalog");
    check(std::string(modelMembershipToken(ModelMembership::Unknown)) == "unknown", "M11 token unknown");
}

} // namespace

int main()
{
    try {
        m1Exact();
        m2Case();
        m3Space();
        m4Normalisation();
        m5DisplayCollisions();
        m6ProviderPartition();
        m7Disabled();
        m8ResultFailure();
        m8bException();
        m9Empty();
        m10Repeats();
        m11OrderAndSize();
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    } catch (...) {
        std::cerr << "EXCEPTION: unknown\n";
        return 3;
    }
    std::cout << "ModelMembership_tests: " << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
