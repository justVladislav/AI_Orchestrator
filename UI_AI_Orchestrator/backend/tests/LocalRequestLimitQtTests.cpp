// P2-2 (design section 169.5): the owner's control of the limit of simultaneous local requests at the Qt boundary.
//   Q1  the read-only view: No additional limit is the state of an EMPTY store, same-port aliases share one limit, another port / cloud / unknown /
//       missing / invalid-address providers never borrow it; identical display names are told apart by the provider id and the key
//   Q2  the explicit commands: set 1 / 32 and clear are exactly ONE service mutation; every malformed text is refused with zero writes; a provider whose
//       saved port moved between the view and the command is refused with zero mutations; refresh / view / catalog notification write nothing
//   Q3  failure honesty: stored_invalid / db.down / a queue out of step are "unavailable", never "No additional limit"; a failed store keeps the previous
//       policy; a readback failure after a durable write is "Saved, but..." without a second write; a failed publication is "not applied"; only an
//       explicit reload repairs, and it is exactly one reload; the texts are fixed and carry no repository detail
//   Q4  a private BackendRuntime without agent admission still configures the queue; an ordinary provider write never moves or erases a limit
//   Q5  the production BackendBridge: one controller object, catalog changes tell the views to read again, the limit survives a recreation of the bridge,
//       and an unavailable storage gives a controlled "unavailable"
// Everything runs on in-memory repositories (a counting double under the REAL LocalRequestLimitService and the REAL request registry) or on private
// temporary SQLite databases. No network, no owner profile. Every check throws, so the group stays active under NDEBUG and fails the executable.

#include "../../test_support/OwnedTempDirectory.hpp"
#include "../../test_support/QtTestSupport.hpp"

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/inmemory/InMemoryRepositories.hpp>
#include <ai/application/providers/LocalRequestLimit.hpp>
#include <ai/application/providers/LocalRequestLimitService.hpp>
#include <ai/backend/BackendRuntime.hpp>
#include <ai/http/RequestSlotRegistry.hpp>
#include <ai/ui/BackendBridge.hpp>
#include <ai/ui/LocalRequestLimitController.hpp>
#include <ai/ui/ProviderCatalogController.hpp>

#include <QChar>
#include <QObject>
#include <QString>
#include <QVariantMap>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {

namespace app = ai::application;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

template<typename T>
T must(ai::common::Result<T> result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error(what + ": " + result.error()->code);
    return std::move(result.value());
}

void mustVoid(const ai::common::Result<void>& result, const std::string& what)
{
    if (!result.success()) throw std::runtime_error(what + ": " + result.error()->code);
}

const std::chrono::system_clock::time_point kT0 {std::chrono::milliseconds(1000)};

// ---- the counting store under the REAL service ---------------------------------------------------------------------------------------------
class FakeRepository final : public app::ILocalRequestLimitRepository {
public:
    std::map<std::string, std::uint32_t> store;
    std::atomic<bool> failList {false};
    std::atomic<bool> failListAsInvalid {false};
    std::atomic<bool> failUpsert {false};
    std::atomic<bool> failRemove {false};
    // after the next successful upsert the store can no longer be read (the readback of the controller fails)
    std::atomic<bool> failListAfterUpsert {false};
    std::atomic<int> upsertCalls {0};
    std::atomic<int> removeCalls {0};

    [[nodiscard]] ai::common::Result<std::vector<app::LocalRequestLimitRecord>> listAll() const override
    {
        std::lock_guard lock(mutex_);
        if (failList.load()) return ai::common::Result<std::vector<app::LocalRequestLimitRecord>>::failure({"db.down", "SECRET-DETAIL 127.0.0.1:18080"});
        if (failListAsInvalid.load()) {
            return ai::common::Result<std::vector<app::LocalRequestLimitRecord>>::failure({app::kLocalLimitStoredInvalidCode, "SECRET-DETAIL"});
        }
        std::vector<app::LocalRequestLimitRecord> rows;
        for (const auto& [key, value] : store) {
            app::LocalRequestLimitRecord row;
            row.resourceKey = key;
            row.maxConcurrent = value;
            row.updatedAt = kT0;
            rows.push_back(row);
        }
        return ai::common::Result<std::vector<app::LocalRequestLimitRecord>>::ok(std::move(rows));
    }
    ai::common::Result<void> upsert(const app::LocalRequestLimitRecord& item) override
    {
        std::lock_guard lock(mutex_);
        ++upsertCalls;
        if (failUpsert.load()) return ai::common::Result<void>::failure({"db.down", "SECRET-DETAIL"});
        store[item.resourceKey] = item.maxConcurrent;
        if (failListAfterUpsert.exchange(false)) failList = true;
        return ai::common::Result<void>::ok();
    }
    ai::common::Result<bool> remove(const std::string& key) override
    {
        std::lock_guard lock(mutex_);
        ++removeCalls;
        if (failRemove.load()) return ai::common::Result<bool>::failure({"db.down", "SECRET-DETAIL"});
        return ai::common::Result<bool>::ok(store.erase(key) > 0);
    }

private:
    mutable std::mutex mutex_;
};

// the REAL request registry behind the service: counts every publication and every invalidation
struct Queue {
    ai::http::RequestSlotRegistry registry;
    std::atomic<int> published {0};
    std::atomic<int> invalidated {0};
    std::atomic<bool> throwOnPublish {false};
    std::atomic<int> snapshotReads {0};

    app::LocalRequestLimitService::PublishPolicy publish()
    {
        return [this](const app::LocalRequestLimitService::Limits& limits) {
            if (throwOnPublish.load()) throw std::runtime_error("publish failed");
            ++published;
            registry.publishPolicy(limits);
        };
    }
    app::LocalRequestLimitService::InvalidatePolicy invalidate()
    {
        return [this] {
            ++invalidated;
            registry.markPolicyUnavailable();
        };
    }
};

// the real catalog service over in-memory repositories
struct Catalog {
    app::InMemoryProviderRepository providers;
    app::InMemoryModelRepository models {providers};
    app::ProviderCatalogService service {providers, models};

    std::string add(const char* name, const char* kind, const char* url) { return must(service.createProvider({name, kind, url, true, std::nullopt}), "create a provider"); }
    // a record the service would refuse (an unknown kind, a non-loopback address): written straight to the repository
    std::string addRaw(const char* id, const char* name, const char* kind, const char* url)
    {
        app::Provider value;
        value.id = id;
        value.name = name;
        value.kind = kind;
        value.baseUrl = url;
        value.enabled = true;
        value.createdAt = kT0;
        value.updatedAt = kT0;
        must(providers.insert(value), "insert a raw provider");
        return id;
    }
    void moveTo(const std::string& id, const char* url)
    {
        const auto stored = must(service.findProvider(id), "find the provider");
        require(stored.has_value(), "the provider exists");
        app::UpdateProviderRequest request;
        request.id = id;
        request.name = stored->name;
        request.kind = stored->kind;
        request.baseUrl = url;
        request.credentialReference = stored->credentialReference;
        mustVoid(service.updateProvider(request), "move the provider");
    }
    void rename(const std::string& id, const char* name)
    {
        const auto stored = must(service.findProvider(id), "find the provider");
        require(stored.has_value(), "the provider exists");
        app::UpdateProviderRequest request;
        request.id = id;
        request.name = name;
        request.kind = stored->kind;
        request.baseUrl = stored->baseUrl;
        request.credentialReference = stored->credentialReference;
        mustVoid(service.updateProvider(request), "rename the provider");
    }
};

// everything one case needs: the REAL service + registry, the REAL controller, counters of its three emitted
struct Fixture {
    FakeRepository repository;
    Queue queue;
    app::LocalRequestLimitService service {repository, queue.publish(), queue.invalidate()};
    Catalog catalog;
    LocalRequestLimitController controller {service, catalog.service, [this](const std::string& key) {
                                                ++queue.snapshotReads;
                                                return queue.registry.snapshot(key);
                                            }};
    int limitsSignals {0};
    int viewsSignals {0};
    int errorSignals {0};

    Fixture()
    {
        QObject::connect(&controller, &LocalRequestLimitController::limitsChanged, [this] { ++limitsSignals; });
        QObject::connect(&controller, &LocalRequestLimitController::viewsChanged, [this] { ++viewsSignals; });
        QObject::connect(&controller, &LocalRequestLimitController::lastErrorChanged, [this] { ++errorSignals; });
        mustVoid(service.reload(), "the first reload (a runtime does it at startup)");
    }
    QVariantMap view(const std::string& providerId) const { return controller.viewForProvider(QString::fromStdString(providerId)); }
    bool set(const std::string& providerId, const std::string& expectedKey, const char* text)
    {
        return controller.setLimit(QString::fromStdString(providerId), QString::fromStdString(expectedKey), QString::fromLatin1(text));
    }
    bool clear(const std::string& providerId, const std::string& expectedKey)
    {
        return controller.clearLimit(QString::fromStdString(providerId), QString::fromStdString(expectedKey));
    }
};

QString text(const QVariantMap& map, const char* key) { return map.value(QString::fromLatin1(key)).toString(); }
bool flagOf(const QVariantMap& map, const char* key) { return map.value(QString::fromLatin1(key)).toBool(); }
int numberOf(const QVariantMap& map, const char* key) { return map.value(QString::fromLatin1(key)).toInt(); }

// the texts and the details that must never reach a view or an error
void requireSafe(const QString& value, const std::string& where)
{
    for (const char* secret : {"SECRET-DETAIL", "127.0.0.1", "localhost", "18080", "loopback:", "http", "db.down"}) {
        require(!value.contains(QString::fromLatin1(secret)), where + ": the text contains " + secret + ": " + value.toStdString());
    }
}

void requireViewShape(const QVariantMap& view, const std::string& what)
{
    require(view.size() == 12, what + ": exactly twelve keys, got " + std::to_string(view.size()));
    for (const char* key : {"providerId", "applicable", "available", "state", "resourceKey", "port", "hasLimit", "limit", "policyReady", "canEdit", "reason", "message"}) {
        require(view.contains(QString::fromLatin1(key)), what + ": the key is missing: " + key);
    }
}

// ---- Q1 ------------------------------------------------------------------------------------------------------------------------------------------
void testTheViewIsNoAdditionalLimitOnlyForAReadableEmptyStoreAndAliasesShareOneKey()
{
    Fixture f;
    const std::string localA = f.catalog.add("Same name", "local", "http://127.0.0.1:18080/v1");
    const std::string compatA = f.catalog.add("Compat alias", "openai_compatible", "http://localhost:18080");
    const std::string localB = f.catalog.add("Same name", "local", "http://127.0.0.1:18081/v1");
    const std::string cloud = f.catalog.add("Cloud", "openai", "https://api.openai.com");
    const std::string unknown = f.catalog.addRaw("raw-unknown", "Weird", "weird", "http://127.0.0.1:18080");
    const std::string invalid = f.catalog.addRaw("raw-invalid", "Remote", "local", "http://example.com:11434");

    const int publishedAtStart = f.queue.published;
    const QVariantMap emptyStore = f.view(localA);
    requireViewShape(emptyStore, "empty store");
    require(text(emptyStore, "state") == "no_limit" && flagOf(emptyStore, "applicable") && flagOf(emptyStore, "available") && !flagOf(emptyStore, "hasLimit")
                && numberOf(emptyStore, "limit") == 0 && flagOf(emptyStore, "policyReady") && flagOf(emptyStore, "canEdit") && text(emptyStore, "reason").isEmpty(),
        "Q1: an empty, readable store is 'no additional limit'");
    require(text(emptyStore, "resourceKey") == "loopback:18080" && numberOf(emptyStore, "port") == 18080 && text(emptyStore, "providerId") == QString::fromStdString(localA),
        "Q1: the key and the port of the saved address");
    require(text(emptyStore, "message") == "No additional limit.", "Q1: the fixed sentence of an absent limit");
    require(f.repository.upsertCalls == 0 && f.repository.store.empty(), "Q1: no default was written (no row appears by looking)");

    // two provider entries on one port, written differently, are one resource; another port is another resource
    require(text(f.view(compatA), "resourceKey") == "loopback:18080" && text(f.view(localB), "resourceKey") == "loopback:18081", "Q1: the keys of the aliases and of another port");
    require(f.set(localA, "loopback:18080", "3"), "Q1: set 3 on the first entry");
    for (const std::string& id : {localA, compatA}) {
        const QVariantMap view = f.view(id);
        require(text(view, "state") == "limited" && numberOf(view, "limit") == 3 && flagOf(view, "hasLimit") && text(view, "message") == "Limit: 3 simultaneous requests.",
            "Q1: an alias shows the SAME limit: " + id);
    }
    require(text(f.view(localB), "state") == "no_limit", "Q1: another port does not borrow it (identical display names)");
    require(f.queue.registry.snapshot("loopback:18080").limit == 3u && !f.queue.registry.snapshot("loopback:18081").limit.has_value(), "Q1: the live queue holds exactly that");

    // never limited, never borrowing
    for (const std::string& id : {cloud, unknown}) {
        const QVariantMap view = f.view(id);
        requireViewShape(view, "not applicable " + id);
        require(text(view, "state") == "not_applicable" && !flagOf(view, "applicable") && flagOf(view, "available") && text(view, "resourceKey").isEmpty()
                    && !flagOf(view, "canEdit") && text(view, "message").isEmpty(),
            "Q1: a cloud / unknown provider is not applicable: " + id);
    }
    const QVariantMap missing = f.view("no-such-provider");
    require(text(missing, "state") == "unavailable" && text(missing, "reason") == "provider_missing" && !flagOf(missing, "available") && !flagOf(missing, "hasLimit"),
        "Q1: a missing provider is unavailable, not 'no limit'");
    const QVariantMap badAddress = f.view(invalid);
    require(text(badAddress, "state") == "unavailable" && text(badAddress, "reason") == "address_invalid" && flagOf(badAddress, "applicable") && !flagOf(badAddress, "canEdit")
                && text(badAddress, "resourceKey").isEmpty(),
        "Q1: an address that is not valid gives no key");
    for (const std::string& id : {localA, compatA, localB, cloud, unknown, invalid, std::string("no-such-provider")}) requireSafe(text(f.view(id), "message"), "Q1 view " + id);

    // looking changed nothing: no write, no publication, no reload, no signal of a command
    require(f.repository.upsertCalls == 1 && f.repository.removeCalls == 0 && f.queue.published == publishedAtStart + 1 && f.queue.invalidated == 0, "Q1: only the one explicit set mutated");
    require(f.limitsSignals == 1 && f.viewsSignals == 0, "Q1: one limitsChanged for the one command; reading emits nothing");
}

// ---- Q2 ------------------------------------------------------------------------------------------------------------------------------------------
void testExplicitCommandsAreOneMutationAndEveryMalformedTextOrStaleKeyWritesNothing()
{
    Fixture f;
    const std::string id = f.catalog.add("Local", "local", "http://127.0.0.1:18080/v1");
    const std::string key = "loopback:18080";

    // set 1, set 32, clear: exactly one mutation, one publication and one signal each
    for (const char* value : {"1", "32", "7"}) {
        const int writes = f.repository.upsertCalls;
        const int publications = f.queue.published;
        const int emitted = f.limitsSignals;
        require(f.set(id, key, value), std::string("Q2: set ") + value);
        require(f.repository.upsertCalls == writes + 1 && f.queue.published == publications + 1 && f.limitsSignals == emitted + 1 && f.repository.removeCalls == 0,
            std::string("Q2: exactly one mutation for set ") + value);
        const QVariantMap view = f.view(id);
        require(text(view, "state") == "limited" && numberOf(view, "limit") == std::stoi(value) && flagOf(view, "policyReady"), std::string("Q2: read back ") + value);
        require(f.controller.lastError().isEmpty() && f.controller.lastErrorCode().isEmpty(), "Q2: a success leaves no error");
    }
    {
        const int removals = f.repository.removeCalls;
        const int publications = f.queue.published;
        require(f.clear(id, key), "Q2: clear");
        require(f.repository.removeCalls == removals + 1 && f.queue.published == publications + 1 && f.repository.upsertCalls == 3, "Q2: exactly one mutation for clear");
        require(text(f.view(id), "state") == "no_limit" && f.repository.store.empty(), "Q2: clear is the absence of a row, never a stored 0");
    }

    // every malformed text: refused by name, nothing written, no signal of a command
    std::vector<QString> bad;
    for (const char* ascii : {"0", "33", "-1", "2.5", "1e1", "01", "", " 2", "2 ", "+2", "99999999999999999999", "1,0", "0x10", "100", "3\n"}) {
        bad.push_back(QString::fromLatin1(ascii));
    }
    // digits that are not ASCII digits (built from code points: the source stays ASCII), and a no-break space after a digit
    bad.push_back(QString(QChar(0x0663)));
    bad.push_back(QString(QChar(0xFF11)));
    bad.push_back(QString(QChar(0x0663)) + QString(QChar(0x0663)));
    bad.push_back(QStringLiteral("1") + QString(QChar(0x00A0)));
    const int writesBefore = f.repository.upsertCalls;
    const int signalsBefore = f.limitsSignals;
    const int publicationsBefore = f.queue.published;
    for (const QString& value : bad) {
        const bool ok = f.controller.setLimit(QString::fromStdString(id), QString::fromStdString(key), value);
        require(!ok && f.controller.lastErrorCode() == QStringLiteral("local_limit.invalid_value") && f.controller.lastError() == QStringLiteral("Enter a whole number from 1 to 32.")
                    && f.controller.lastErrorProviderId() == QString::fromStdString(id),
            "Q2: refused by name: '" + value.toStdString() + "'");
    }
    require(f.repository.upsertCalls == writesBefore && f.queue.published == publicationsBefore && f.limitsSignals == signalsBefore && f.repository.store.empty(),
        "Q2: no malformed text reached the service");

    // looking, refreshing and a catalog notification write nothing and never reload
    const int errorsBefore = f.errorSignals;
    const QString errorBefore = f.controller.lastError();
    for (int index = 0; index < 5; ++index) static_cast<void>(f.view(id));
    f.controller.refreshViews();
    f.controller.notifyCatalogChanged();
    require(f.viewsSignals == 2, "Q2: the two notifications emit viewsChanged and nothing else");
    require(f.repository.upsertCalls == writesBefore && f.repository.removeCalls == 1 && f.queue.published == publicationsBefore && f.queue.invalidated == 0
                && f.limitsSignals == signalsBefore,
        "Q2: viewing, refreshing and a catalog notification neither write nor reload");
    require(f.controller.lastError() == errorBefore && f.errorSignals == errorsBefore, "Q2: a passive read does not clear the last error");

    // a saved provider that moved to another port between the view and the command: stale key, zero mutations, both ports untouched
    require(f.set(id, key, "4"), "Q2: set 4 on the old port");
    f.catalog.moveTo(id, "http://localhost:18082/v1");
    const int writes = f.repository.upsertCalls;
    const int removals = f.repository.removeCalls;
    const int publications = f.queue.published;
    const int emitted = f.limitsSignals;
    require(!f.set(id, key, "9") && f.controller.lastErrorCode() == QStringLiteral("local_limit.stale_key")
                && f.controller.lastError() == QStringLiteral("The server address changed. Reload these settings before saving."),
        "Q2: a set with the old key is stale");
    require(!f.clear(id, key) && f.controller.lastErrorCode() == QStringLiteral("local_limit.stale_key"), "Q2: a clear with the old key is stale");
    require(f.repository.upsertCalls == writes && f.repository.removeCalls == removals && f.queue.published == publications && f.limitsSignals == emitted,
        "Q2: stale commands made zero mutations");
    require(f.repository.store.size() == 1 && f.repository.store.at("loopback:18080") == 4 && !f.repository.store.count("loopback:18082"), "Q2: the old port kept its limit, the new one has none");
    const QVariantMap moved = f.view(id);
    require(text(moved, "resourceKey") == "loopback:18082" && text(moved, "state") == "no_limit", "Q2: the view follows the saved address; the old draft is not carried to the new port");
    require(f.set(id, "loopback:18082", "2") && f.repository.store.at("loopback:18080") == 4 && f.repository.store.at("loopback:18082") == 2, "Q2: with the new key the new port is set; the old one stays");

    // not applicable / missing / not valid: no record is created
    const std::string cloud = f.catalog.add("Cloud", "openai", "https://api.openai.com");
    const std::string invalid = f.catalog.addRaw("raw-invalid", "Remote", "local", "http://example.com:11434");
    const int writesAfter = f.repository.upsertCalls;
    for (const std::string& other : {cloud, invalid, std::string("missing")}) {
        require(!f.set(other, "loopback:18080", "3") && f.controller.lastErrorCode() == QStringLiteral("local_limit.not_available"), "Q2: a set for " + other + " is refused");
        require(!f.clear(other, "loopback:18080") && f.controller.lastErrorCode() == QStringLiteral("local_limit.not_available"), "Q2: a clear for " + other + " is refused");
        requireSafe(f.controller.lastError(), "Q2 not available " + other);
    }
    require(f.repository.upsertCalls == writesAfter && f.repository.removeCalls == removals, "Q2: nothing was written for them");

    // a metadata edit (the old editor path) never moves, copies or erases a limit
    f.catalog.rename(id, "Renamed");
    require(f.repository.store.size() == 2 && f.repository.store.at("loopback:18082") == 2, "Q2: a rename leaves the limits as they are");
}

// ---- Q3 ------------------------------------------------------------------------------------------------------------------------------------------
void testUnavailableIsNeverNoLimitAndEveryFailureIsHonestAndOnlyAnExplicitReloadRepairs()
{
    Fixture f;
    const std::string id = f.catalog.add("Local", "local", "http://127.0.0.1:18080/v1");
    const std::string key = "loopback:18080";
    require(f.set(id, key, "3"), "Q3: a limit of 3");

    // a stored row that is not valid: unavailable (the reason is kept), never "no limit"; reading is passive
    f.repository.failListAsInvalid = true;
    const int publishedBefore = f.queue.published;
    const int invalidatedBefore = f.queue.invalidated;
    const int signalsBefore = f.limitsSignals;
    QVariantMap view = f.view(id);
    require(text(view, "state") == "unavailable" && text(view, "reason") == "stored_invalid" && !flagOf(view, "available") && !flagOf(view, "hasLimit") && !flagOf(view, "canEdit"),
        "Q3: stored_invalid is unavailable");
    require(text(view, "message") == "A saved limit is not valid. Reload saved limits." && !text(view, "message").contains("server"), "Q3: the sentence names a saved setting, not an unreachable server");
    f.repository.failListAsInvalid = false;
    f.repository.failList = true;
    view = f.view(id);
    require(text(view, "state") == "unavailable" && text(view, "reason") == "limits_read_failed" && !flagOf(view, "hasLimit"), "Q3: an unreadable store is unavailable");
    requireSafe(text(view, "message"), "Q3 read failed");
    require(f.queue.published == publishedBefore && f.queue.invalidated == invalidatedBefore && f.limitsSignals == signalsBefore && f.service.policyInSync(),
        "Q3: reading did not publish, invalidate, signal or change the service");
    f.repository.failList = false;
    require(text(f.view(id), "state") == "limited", "Q3: the view is read afresh every time");

    // a queue that is not in step with the store (published behind the service's back) is unavailable, and an explicit reload repairs it: ONE reload
    f.queue.registry.publishPolicy({{"loopback:18080", 9}});
    view = f.view(id);
    require(text(view, "state") == "unavailable" && text(view, "reason") == "queue_mismatch" && !flagOf(view, "policyReady"), "Q3: a queue out of step is unavailable");
    const int publicationsBeforeReload = f.queue.published;
    const int signalsBeforeReload = f.limitsSignals;
    require(f.controller.reloadSavedLimits(), "Q3: the explicit reload");
    require(f.queue.published == publicationsBeforeReload + 1 && f.limitsSignals == signalsBeforeReload + 1 && text(f.view(id), "state") == "limited" && f.queue.registry.snapshot(key).limit == 3u,
        "Q3: exactly one reload, one signal, the queue is back in step");

    // a failed store keeps the previous policy: nothing published, nothing invalidated, no signal of a command
    f.repository.failUpsert = true;
    const int writes = f.repository.upsertCalls;
    const int publications = f.queue.published;
    const int emitted = f.limitsSignals;
    require(!f.set(id, key, "8") && f.controller.lastErrorCode() == QString::fromLatin1(app::kLocalLimitStoreFailedCode)
                && f.controller.lastError() == QStringLiteral("The limit could not be saved. The previous limit stays in force."),
        "Q3: a failed save");
    requireSafe(f.controller.lastError(), "Q3 failed save");
    require(f.repository.upsertCalls == writes + 1 && f.queue.published == publications && f.queue.invalidated == invalidatedBefore && f.limitsSignals == emitted && f.service.policyInSync(),
        "Q3: a failed save changed nothing and did not fail-close the queue");
    require(text(f.view(id), "state") == "limited" && numberOf(f.view(id), "limit") == 3, "Q3: the previous limit is still shown and in force");
    f.repository.failUpsert = false;
    f.repository.failRemove = true;
    require(!f.clear(id, key) && f.controller.lastError() == QStringLiteral("The limit could not be removed. The previous limit stays in force.") && f.queue.published == publications,
        "Q3: a failed remove");
    f.repository.failRemove = false;

    // a durable write that cannot be read back: "Saved, but ...", no second write, no clear, no rollback, one signal
    f.repository.failListAfterUpsert = true;
    const int upsertsBeforeReadback = f.repository.upsertCalls;
    const int removalsBeforeReadback = f.repository.removeCalls;
    const int signalsBeforeReadback = f.limitsSignals;
    require(!f.set(id, key, "6") && f.controller.lastErrorCode() == QStringLiteral("local_limit.readback_failed")
                && f.controller.lastError() == QStringLiteral("Saved, but the state could not be read; reload before continuing."),
        "Q3: the readback failure answers false with 'Saved, but'");
    require(f.repository.upsertCalls == upsertsBeforeReadback + 1 && f.repository.removeCalls == removalsBeforeReadback && f.limitsSignals == signalsBeforeReadback + 1
                && f.repository.store.at("loopback:18080") == 6,
        "Q3: one write, no second write, no clear, the durable value stays, one signal");
    require(text(f.view(id), "state") == "unavailable", "Q3: the unreadable store is unavailable");
    f.repository.failList = false;
    require(numberOf(f.view(id), "limit") == 6, "Q3: once readable, the saved value is what the store holds");

    // an explicit reload that FAILS fail-closes the queue; a passive read does not heal it; the next explicit reload does, with exactly one reload
    f.repository.failList = true;
    const int invalidations = f.queue.invalidated;
    require(!f.controller.reloadSavedLimits() && f.controller.lastErrorCode() == QString::fromLatin1(app::kLocalLimitStoreFailedCode) && f.controller.lastErrorProviderId().isEmpty()
                && f.controller.lastError() == QStringLiteral("The saved limits could not be read. New local requests are held; reload saved limits to try again."),
        "Q3: a failed reload");
    require(f.queue.invalidated == invalidations + 1 && !f.queue.registry.snapshot(key).policyReady, "Q3: the live policy was invalidated (new local requests are held)");
    f.repository.failList = false;
    const int publicationsWhileDown = f.queue.published;
    for (int index = 0; index < 3; ++index) {
        view = f.view(id);
        require(text(view, "state") == "unavailable" && text(view, "reason") == "policy_unavailable" && !flagOf(view, "canEdit"), "Q3: a passive read does not repair the queue");
    }
    require(f.queue.published == publicationsWhileDown && !f.service.policyInSync(), "Q3: reading never reloads");
    const int upsertsWhileDown = f.repository.upsertCalls;
    require(!f.set(id, key, "2") && f.controller.lastErrorCode() == QString::fromLatin1(app::kLocalLimitPolicyUnavailableCode)
                && f.controller.lastError() == QStringLiteral("The saved limits are not loaded. Reload saved limits first.") && f.repository.upsertCalls == upsertsWhileDown,
        "Q3: a save is refused before the store while the policy is not loaded");
    require(f.controller.reloadSavedLimits() && f.queue.published == publicationsWhileDown + 1 && text(f.view(id), "state") == "limited" && f.controller.lastError().isEmpty(),
        "Q3: the explicit reload repairs, with exactly one publication");

    // a failed publication after a durable write: saved, not applied, the queue holds new requests, one signal; an explicit reload applies it
    f.queue.throwOnPublish = true;
    const int signalsBeforeSync = f.limitsSignals;
    require(!f.set(id, key, "5") && f.controller.lastErrorCode() == QString::fromLatin1(app::kLocalLimitRuntimeSyncFailedCode)
                && f.controller.lastError() == QStringLiteral("Saved, but not applied. New local requests are held; reload saved limits before continuing."),
        "Q3: saved but not applied");
    require(f.repository.store.at("loopback:18080") == 5 && f.limitsSignals == signalsBeforeSync + 1 && !f.queue.registry.snapshot(key).policyReady && !f.service.policyInSync(),
        "Q3: the durable value is there, the queue is closed, one signal");
    require(text(f.view(id), "reason") == "policy_unavailable", "Q3: the view says the policy is unavailable");
    f.queue.throwOnPublish = false;
    require(f.controller.reloadSavedLimits() && text(f.view(id), "state") == "limited" && numberOf(f.view(id), "limit") == 5, "Q3: an explicit reload applies the stored value");
    requireSafe(f.controller.lastError(), "Q3 end");
}

// ---- Q3b (P2-2-R1) -------------------------------------------------------------------------------------------------------------------------------
// A command must not bypass the state its own view calls unavailable: set / clear read the SAVED provider's state afresh and refuse, with ZERO
// mutations, publications, invalidations and signals, while the state is not editable. Only the explicit reload repairs it; then the commands work.
void testACommandNeverRepairsAnUnavailableStateByMutatingAndOnlyAnExplicitReloadRestoresIt()
{
    Fixture f;
    const std::string id = f.catalog.add("Local", "local", "http://127.0.0.1:18080/v1");
    const std::string key = "loopback:18080";
    require(f.set(id, key, "3"), "Q3b: a limit of 3");
    const auto mutations = [&] {
        return std::make_tuple(f.repository.upsertCalls.load(), f.repository.removeCalls.load(), f.queue.published.load(), f.queue.invalidated.load(), f.limitsSignals);
    };
    const auto refused = [&](const char* what, const char* expectedCode) {
        const auto before = mutations();
        const std::map<std::string, std::uint32_t> storeBefore = f.repository.store;
        const auto liveBefore = f.queue.registry.snapshot(key);
        const QVariantMap view = f.view(id);
        require(!flagOf(view, "canEdit") && text(view, "state") == "unavailable", std::string("Q3b ") + what + ": the view says it is not editable");
        for (const bool clearIt : {false, true}) {
            const bool ok = clearIt ? f.clear(id, key) : f.set(id, key, "4");
            const std::string command = clearIt ? "clear" : "set 4";
            require(!ok, std::string("Q3b ") + what + ": " + command + " is refused");
            require(f.controller.lastErrorCode() == QString::fromLatin1(expectedCode) && f.controller.lastErrorProviderId() == QString::fromStdString(id),
                std::string("Q3b ") + what + ": " + command + " has the consistent code, got " + f.controller.lastErrorCode().toStdString());
            require(f.controller.lastError().contains(QStringLiteral("Reload")), std::string("Q3b ") + what + ": " + command + " says to reload");
            requireSafe(f.controller.lastError(), std::string("Q3b ") + what + " " + command);
            require(mutations() == before, std::string("Q3b ") + what + ": " + command + " made no write, publication, invalidation or signal");
            require(f.repository.store == storeBefore, std::string("Q3b ") + what + ": " + command + " left the store as it was");
            const auto liveAfter = f.queue.registry.snapshot(key);
            require(liveAfter.limit == liveBefore.limit && liveAfter.policyReady == liveBefore.policyReady, std::string("Q3b ") + what + ": " + command + " left the live queue as it was");
        }
    };
    const auto repairedByReloadOnly = [&](const char* what) {
        const int publications = f.queue.published;
        require(f.controller.reloadSavedLimits(), std::string("Q3b ") + what + ": the explicit reload");
        require(f.queue.published == publications + 1 && text(f.view(id), "state") == "limited" && flagOf(f.view(id), "canEdit"), std::string("Q3b ") + what + ": one reload repaired it");
        const int writes = f.repository.upsertCalls;
        require(f.set(id, key, "3") && f.repository.upsertCalls == writes + 1 && f.queue.registry.snapshot(key).limit == 3u, std::string("Q3b ") + what + ": an ordinary Save works again");
    };

    // (1) the queue holds another limit than the store while the service believes it is in step (published behind its back)
    f.queue.registry.publishPolicy({{key, 9}});
    require(text(f.view(id), "reason") == "queue_mismatch", "Q3b: a queue out of step");
    refused("queue mismatch", "local_limit.policy_unavailable");
    require(f.repository.store.at(key) == 3 && f.queue.registry.snapshot(key).limit == 9u, "Q3b: the store keeps 3 and the queue keeps 9 until an explicit reload");
    repairedByReloadOnly("queue mismatch");
    // (2) the store cannot be read while the service is still in step
    f.repository.failList = true;
    require(text(f.view(id), "reason") == "limits_read_failed", "Q3b: an unreadable store");
    refused("unreadable store", "local_limit.policy_unavailable");
    f.repository.failList = false;
    require(text(f.view(id), "state") == "limited", "Q3b: readable again");
    // (3) a stored row that is not valid
    f.repository.failListAsInvalid = true;
    require(text(f.view(id), "reason") == "stored_invalid", "Q3b: a stored row that is not valid");
    refused("stored invalid", "local_limit.stored_invalid");
    f.repository.failListAsInvalid = false;
    // (4) the live queue is not ready while the service believes it is in step
    f.queue.registry.markPolicyUnavailable();
    require(text(f.view(id), "reason") == "policy_unavailable", "Q3b: a queue that is not ready");
    refused("queue not ready", "local_limit.policy_unavailable");
    repairedByReloadOnly("queue not ready");
    // an editable state is still an ordinary command: Remove works and is one remove
    const int removals = f.repository.removeCalls;
    require(f.clear(id, key) && f.repository.removeCalls == removals + 1 && f.repository.store.empty(), "Q3b: Remove still works in an editable state");
}

// ---- Q4 ------------------------------------------------------------------------------------------------------------------------------------------
struct TempWorkspace {
    ai::ui::test_support::OwnedTempDirectory directory {"aio-p22-"};
    fs::path databasePath(const char* name) const { return directory.file(std::string("state/") + name); }
};

void testAPrivateRuntimeWithoutAgentAdmissionStillConfiguresTheQueueAndOrdinaryWritesLeaveIt()
{
    TempWorkspace workspace;
    {
        ai::backend::BackendRuntime runtime({workspace.databasePath("runtime.sqlite")});
        require(runtime.storageAvailable(), "Q4: a private runtime on its own database");
        require(!runtime.agentAdmissionAvailable(), "Q4: the default composition has no agent admission (chat alone uses the queue)");
        LocalRequestLimitController controller(runtime.localRequestLimitService(), runtime.providerCatalogService(),
            [&runtime](const std::string& key) { return runtime.localRequestSlotSnapshot(key); });
        auto& catalog = runtime.providerCatalogService();
        const std::string id = must(catalog.createProvider({"Local", "local", "http://127.0.0.1:18080/v1", true, std::nullopt}), "provider");
        const std::string other = must(catalog.createProvider({"Other", "openai_compatible", "http://localhost:18081", true, std::nullopt}), "other provider");

        const QVariantMap start = controller.viewForProvider(QString::fromStdString(id));
        require(text(start, "state") == "no_limit" && flagOf(start, "policyReady") && flagOf(start, "canEdit"), "Q4: the startup reload made the policy ready and empty");
        require(controller.setLimit(QString::fromStdString(id), QStringLiteral("loopback:18080"), QStringLiteral("2")), "Q4: a limit without agent admission");
        require(runtime.localRequestSlotSnapshot("loopback:18080").limit == 2u && runtime.localRequestSlotSnapshot("loopback:18080").policyReady
                    && !runtime.localRequestSlotSnapshot("loopback:18081").limit.has_value(),
            "Q4: the runtime's own queue holds the limit of that port only");
        const auto durable = must(runtime.localRequestLimitService().list(), "list");
        require(durable.size() == 1 && durable[0].resourceKey == "loopback:18080" && durable[0].maxConcurrent == 2, "Q4: one durable row");

        // ordinary provider writes: a rename, another provider moved, a model added - the limit stays where it is
        const auto stored = must(catalog.findProvider(id), "find");
        app::UpdateProviderRequest rename;
        rename.id = id;
        rename.name = "Renamed";
        rename.kind = stored->kind;
        rename.baseUrl = stored->baseUrl;
        rename.credentialReference = stored->credentialReference;
        mustVoid(catalog.updateProvider(rename), "rename");
        app::CreateModelRequest model;
        model.providerId = other;
        model.apiModelId = "m-1";
        model.displayName = "M";
        must(catalog.createModel(model), "a model");
        const auto after = must(runtime.localRequestLimitService().list(), "list again");
        require(after.size() == 1 && after[0].maxConcurrent == 2 && runtime.localRequestSlotSnapshot("loopback:18080").limit == 2u, "Q4: ordinary writes leave the limit alone");
        require(text(controller.viewForProvider(QString::fromStdString(other)), "state") == "no_limit", "Q4: the other port still has none");
    }
    require(workspace.directory.finish(), "Q4: the owned temporary directory was cleaned");
}

// ---- Q5 ------------------------------------------------------------------------------------------------------------------------------------------
void testTheProductionBridgeHasOneControllerAndTheLimitSurvivesARecreation()
{
    TempWorkspace workspace;
    const QString path = QString::fromStdWString(workspace.databasePath("bridge.sqlite").wstring());
    QString providerId;
    QString secondId;
    {
        BackendBridge bridge(path);
        require(bridge.storageAvailable(), "Q5: the bridge has its own storage");
        require(bridge.localRequestLimits() != nullptr && bridge.localRequestLimits() == static_cast<QObject*>(&bridge.localRequestLimitController()),
            "Q5: the property and the typed accessor are the same object");
        LocalRequestLimitController& controller = bridge.localRequestLimitController();
        int viewsSignals = 0;
        int limitsSignals = 0;
        QObject::connect(&controller, &LocalRequestLimitController::viewsChanged, [&] { ++viewsSignals; });
        QObject::connect(&controller, &LocalRequestLimitController::limitsChanged, [&] { ++limitsSignals; });

        providerId = bridge.providerCatalogController().createProvider(QStringLiteral("Local"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:18080/v1"));
        require(!providerId.isEmpty(), "Q5: a provider through the real catalog controller");
        require(viewsSignals >= 1, "Q5: a catalog change tells the views to read again");
        require(text(controller.viewForProvider(providerId), "state") == "no_limit", "Q5: nothing is limited by default");
        require(controller.setLimit(providerId, QStringLiteral("loopback:18080"), QStringLiteral("5")) && limitsSignals == 1, "Q5: set through the bridge's controller");
        require(text(controller.viewForProvider(providerId), "state") == "limited" && numberOf(controller.viewForProvider(providerId), "limit") == 5
                    && flagOf(controller.viewForProvider(providerId), "policyReady"),
            "Q5: service, store and queue agree");

        // the saved address moves: the views are told, the key follows, the old port keeps its limit and a second entry on it sees it
        const int viewsBefore = viewsSignals;
        require(bridge.providerCatalogController().updateProvider(providerId, QStringLiteral("Local"), QStringLiteral("local"), QStringLiteral("http://127.0.0.1:18082/v1")),
            "Q5: the address is saved");
        require(viewsSignals > viewsBefore, "Q5: the saved address change notifies the views (also with the same selection)");
        require(text(controller.viewForProvider(providerId), "resourceKey") == "loopback:18082" && text(controller.viewForProvider(providerId), "state") == "no_limit",
            "Q5: the moved provider is on the new port, without the old draft");
        secondId = bridge.providerCatalogController().createProvider(QStringLiteral("Second"), QStringLiteral("openai_compatible"), QStringLiteral("http://localhost:18080"));
        require(numberOf(controller.viewForProvider(secondId), "limit") == 5, "Q5: the old port kept its limit and a new entry on it shows it");
    }
    {
        // a new bridge on the same file: the startup reload published the stored limit
        BackendBridge bridge(path);
        require(bridge.storageAvailable(), "Q5: reopened");
        LocalRequestLimitController& controller = bridge.localRequestLimitController();
        const QVariantMap view = controller.viewForProvider(secondId);
        require(text(view, "state") == "limited" && numberOf(view, "limit") == 5 && flagOf(view, "policyReady"), "Q5: the limit survives a recreation of the bridge");
        require(controller.clearLimit(secondId, QStringLiteral("loopback:18080")), "Q5: clear");
    }
    {
        BackendBridge bridge(path);
        require(text(bridge.localRequestLimitController().viewForProvider(secondId), "state") == "no_limit", "Q5: the removal survives a recreation too");
    }
    require(workspace.directory.finish(), "Q5: the owned temporary directory was cleaned");

    // an unavailable storage: a controlled "unavailable", never a crash and never "no limit"
    TempWorkspace broken;
    {
        BackendBridge bridge(QString::fromStdWString(broken.directory.file("state").wstring()));   // a directory, not a database file
        require(!bridge.storageAvailable() && bridge.localRequestLimits() != nullptr, "Q5: the storage is unavailable and the controller still exists");
        LocalRequestLimitController& controller = bridge.localRequestLimitController();
        const QVariantMap view = controller.viewForProvider(QStringLiteral("any"));
        require(text(view, "state") == "unavailable" && !flagOf(view, "hasLimit") && !flagOf(view, "canEdit"), "Q5: unavailable storage is unavailable");
        require(!controller.setLimit(QStringLiteral("any"), QStringLiteral("loopback:18080"), QStringLiteral("2")) && !controller.lastError().isEmpty()
                    && !controller.reloadSavedLimits() && !controller.lastError().isEmpty(),
            "Q5: the commands refuse with a fixed text");
        requireSafe(controller.lastError(), "Q5 broken storage");
    }
    require(broken.directory.finish(), "Q5: the second temporary directory was cleaned");
}

} // namespace

int runLocalRequestLimitQtTests()
{
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        {"testTheViewIsNoAdditionalLimitOnlyForAReadableEmptyStoreAndAliasesShareOneKey", testTheViewIsNoAdditionalLimitOnlyForAReadableEmptyStoreAndAliasesShareOneKey},
        {"testExplicitCommandsAreOneMutationAndEveryMalformedTextOrStaleKeyWritesNothing", testExplicitCommandsAreOneMutationAndEveryMalformedTextOrStaleKeyWritesNothing},
        {"testUnavailableIsNeverNoLimitAndEveryFailureIsHonestAndOnlyAnExplicitReloadRepairs", testUnavailableIsNeverNoLimitAndEveryFailureIsHonestAndOnlyAnExplicitReloadRepairs},
        {"testACommandNeverRepairsAnUnavailableStateByMutatingAndOnlyAnExplicitReloadRestoresIt", testACommandNeverRepairsAnUnavailableStateByMutatingAndOnlyAnExplicitReloadRestoresIt},
        {"testAPrivateRuntimeWithoutAgentAdmissionStillConfiguresTheQueueAndOrdinaryWritesLeaveIt", testAPrivateRuntimeWithoutAgentAdmissionStillConfiguresTheQueueAndOrdinaryWritesLeaveIt},
        {"testTheProductionBridgeHasOneControllerAndTheLimitSurvivesARecreation", testTheProductionBridgeHasOneControllerAndTheLimitSurvivesARecreation},
    };
    int failures = 0;
    auto& sink = ai::ui::test_support::FaultSink::shared();
    for (const auto& item : cases) {
        const std::size_t faultsBefore = sink.count();
        try {
            item.run();
        } catch (const std::exception& exception) {
            std::cerr << "FAILED " << item.name << ": " << exception.what() << std::endl;
            ++failures;
        }
        // the case is over: every object it owned is destroyed, so its temporary directory has been cleaned. A cleanup fault is a failure.
        if (sink.count() != faultsBefore) {
            for (std::size_t index = faultsBefore; index < sink.count(); ++index) {
                std::cerr << "FAILED " << item.name << ": fixture fault: " << sink.messages()[index] << std::endl;
            }
            ++failures;
        }
    }
    if (failures == 0) std::cerr << "[local-request-limits-qt] " << std::size(cases) << " cases passed" << std::endl;
    return failures == 0 ? 0 : 1;
}
