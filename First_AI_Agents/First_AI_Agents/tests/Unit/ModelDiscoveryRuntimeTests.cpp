// L1-4c: the composition of the model-discovery port in BackendRuntime. Every check goes through the PUBLIC runtime
// (BackendRuntime::modelDiscovery(), providerCatalogService()), never through a directly built RealModelDiscovery. No
// network, no OS credential store, no Ollama; every runtime owns its own temporary database. The SAME source is built with and
// without real providers: AIO_TEST_EXPECT_REAL_PROVIDERS (a PRIVATE definition of this target, derived from the build option)
// selects the expectation.
//
// Both builds:  1. the accessor is one stable object per runtime, two live runtimes are independent, and it is available
//                  when the storage is not (a deterministic path below an ordinary file).
// Real build:   2. a request with an already stopped token reaches the adapter and ends Cancelled/NotChecked with nothing
//                  submitted; the catalog's own gate gives provider.config_busy / provider.config_changed; a scope of ANOTHER
//                  runtime does not invalidate the snapshot.
// Without real: 3. every call is the one fixed error provider_runtime.unavailable (also for a stopped token and for an
//                  intentionally invalid request) and the catalog is untouched.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped a scenario.

#include "ai/backend/BackendRuntime.hpp"

#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#ifndef AIO_TEST_EXPECT_REAL_PROVIDERS
#error "AIO_TEST_EXPECT_REAL_PROVIDERS must be defined (1 or 0) by the build of this target"
#endif

namespace fs = std::filesystem;
using namespace ai::application;
using ai::backend::BackendRuntime;
using ai::backend::BackendRuntimeConfig;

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

constexpr bool kRealBuild = AIO_TEST_EXPECT_REAL_PROVIDERS != 0;

// A unique directory outside every owner profile; removed (best effort) AFTER every runtime of the scenario is gone, because
// the Workspace is declared before them.
struct Workspace {
    fs::path root;
    explicit Workspace(const std::string& tag)
    {
        root = fs::temp_directory_path() /
               ("aio-l14c-" + tag + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root);
    }
    ~Workspace()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
};

// The runtime goes on the heap (the established caution about its size on the stack).
std::unique_ptr<BackendRuntime> makeRuntime(const fs::path& databasePath)
{
    BackendRuntimeConfig config;
    config.databasePath = databasePath;
    return std::make_unique<BackendRuntime>(std::move(config));
}

// A local provider with a loopback address that nothing listens on and that no test of this file ever contacts.
std::optional<ProviderId> addLocalProvider(BackendRuntime& runtime, const std::string& name)
{
    const auto created = runtime.providerCatalogService().createProvider(
        CreateProviderRequest {name, "local", "http://127.0.0.1:9/v1", true, std::nullopt});
    check(created.success(), name + ": the provider can be created in the runtime catalog");
    if (!created.success()) return std::nullopt;
    return created.value();
}

std::stop_token stoppedToken()
{
    std::stop_source source;
    source.request_stop();
    return source.get_token();
}

std::string codeOf(const ai::common::Result<ModelDiscoveryReport>& result)
{
    return result.success() ? std::string("<success>") : result.error()->code;
}

std::size_t providerCount(BackendRuntime& runtime)
{
    const auto listed = runtime.providerCatalogService().listProviders();
    check(listed.success(), "the providers can be listed");
    return listed.success() ? listed.value().size() : 0;
}

std::size_t modelCount(BackendRuntime& runtime)
{
    const auto listed = runtime.providerCatalogService().listModels();
    check(listed.success(), "the models can be listed");
    return listed.success() ? listed.value().size() : 0;
}

// ---- 1. accessor and ownership (both builds) -----------------------------------------------------------------------------

void accessorAndOwnership()
{
    Workspace work("acc");
    auto first = makeRuntime(work.root / "a" / "orchestrator.sqlite3");
    auto second = makeRuntime(work.root / "b" / "orchestrator.sqlite3");
    check(first->storageAvailable() && second->storageAvailable(), "accessor: both temporary databases opened");

    IModelDiscovery* firstPort = &first->modelDiscovery();
    IModelDiscovery* secondPort = &second->modelDiscovery();
    check(firstPort == &first->modelDiscovery() && secondPort == &second->modelDiscovery(), "accessor: the same object on every call");
    check(firstPort != secondPort, "accessor: two live runtimes own two different discovery objects");
    check(&first->providerCatalogService() != &second->providerCatalogService() &&
              &first->providerConfigGate() != &second->providerConfigGate(),
          "accessor: two live runtimes have independent catalogs and gates");
    check(&first->providerConfigGate() == &first->providerCatalogService().configGate(),
          "accessor: the runtime's gate is the catalog's one gate");

    // Storage that cannot be opened: a database path BELOW an ordinary file (no ACL change, deterministic).
    const fs::path blocker = work.root / "blocker";
    {
        std::ofstream file(blocker, std::ios::binary);
        file << "x";
    }
    auto broken = makeRuntime(blocker / "sub" / "orchestrator.sqlite3");
    check(!broken->storageAvailable(), "storage-down: the runtime reports unavailable storage");
    IModelDiscovery* brokenPort = &broken->modelDiscovery();
    check(brokenPort == &broken->modelDiscovery() && brokenPort != firstPort && brokenPort != secondPort,
          "storage-down: the accessor still returns its own live object");

    const auto snapshot = captureProviderConfig(broken->providerCatalogService(), "no-such-provider");
    if (kRealBuild) {
        // The existing catalog path reports the storage failure; it is not replaced by a successful empty list.
        check(!snapshot.success(), "storage-down (real): capture reports the existing storage error");
        if (!snapshot.success()) {
            check(snapshot.error()->code != "provider.not_found" && snapshot.error()->code != "provider_runtime.unavailable",
                  "storage-down (real): the capture error is the storage's own, got " + snapshot.error()->code);
        }
    } else {
        const auto result = broken->modelDiscovery().discover(ModelDiscoveryRequest {});
        check(!result.success() && codeOf(result) == "provider_runtime.unavailable",
              "storage-down (off): discover is the fixed unavailable error, got " + codeOf(result));
    }

    // Completed calls, then an orderly destruction of everything (broken, second, first).
    broken.reset();
    second.reset();
    first.reset();
    check(true, "accessor: the runtimes were destroyed in an order other than creation");
}

// ---- 2. real build: composition, no transport ---------------------------------------------------------------------------

void realCompositionWithoutTransport()
{
    Workspace work("on");
    auto runtime = makeRuntime(work.root / "a" / "orchestrator.sqlite3");
    auto other = makeRuntime(work.root / "b" / "orchestrator.sqlite3");
    check(runtime->storageAvailable() && other->storageAvailable(), "on: both temporary databases opened");

    const auto id = addLocalProvider(*runtime, "local-a");
    if (!id) return;
    const std::size_t providersBefore = providerCount(*runtime);
    const std::size_t modelsBefore = modelCount(*runtime);

    auto captured = captureProviderConfig(runtime->providerCatalogService(), *id);
    check(captured.success(), "on: a snapshot of the runtime catalog can be captured");
    if (!captured.success()) return;
    const ProviderConfigSnapshot snapshot = captured.value();

    // A stopped token: the adapter is reached and stops before any transport.
    const auto cancelled = runtime->modelDiscovery().discover(ModelDiscoveryRequest {snapshot, stoppedToken()});
    check(cancelled.success(), "on: a stopped token still gives a report, got " + codeOf(cancelled));
    if (cancelled.success()) {
        const ModelDiscoveryReport& report = cancelled.value();
        check(report.reachability == Reachability::Cancelled && report.verdict == ProtocolVerdict::NotChecked,
              "on: Cancelled / NotChecked");
        check(report.requestsSubmitted == 0 && report.transportAttempts == 0 && report.connectAttempts == 0,
              "on: nothing was submitted");
        check(!report.transportCause.has_value(), "on: no transport cause, the transport was not called");
        check(!report.list.listPublished && report.list.models.empty(), "on: no list");
        check(report.providerId == *id && report.epoch == snapshot.epoch, "on: the report keeps the identity of the snapshot");
    }

    // The runtime catalog's own gate: an open scope is "busy", a closed scope makes the old snapshot "changed".
    {
        std::optional<MutationScope> scope;
        const auto opened = runtime->providerCatalogService().openMutationScope(scope, *id);
        check(!opened.has_value() && scope.has_value(), "on: a scope of the runtime catalog can be opened");
        const auto busy = runtime->modelDiscovery().discover(ModelDiscoveryRequest {snapshot, stoppedToken()});
        check(codeOf(busy) == "provider.config_busy", "on: an open scope of the runtime gate gives provider.config_busy, got " + codeOf(busy));
        scope.reset();
    }
    const auto changed = runtime->modelDiscovery().discover(ModelDiscoveryRequest {snapshot, stoppedToken()});
    check(codeOf(changed) == "provider.config_changed",
          "on: the old snapshot after a closed scope gives provider.config_changed, got " + codeOf(changed));

    auto fresh = captureProviderConfig(runtime->providerCatalogService(), *id);
    check(fresh.success() && fresh.value().epoch != snapshot.epoch, "on: a new capture sees a new epoch");
    if (fresh.success()) {
        const auto again = runtime->modelDiscovery().discover(ModelDiscoveryRequest {fresh.value(), stoppedToken()});
        check(again.success() && again.value().reachability == Reachability::Cancelled && again.value().requestsSubmitted == 0,
              "on: the new snapshot is admitted again and is cancelled before any transport, got " + codeOf(again));
    }

    // A scope of ANOTHER runtime (even on the same provider id text) does not touch this runtime's snapshot.
    auto stable = captureProviderConfig(runtime->providerCatalogService(), *id);
    check(stable.success(), "on: a snapshot before the other runtime's scope");
    if (stable.success()) {
        std::optional<MutationScope> foreign;
        const auto opened = other->providerCatalogService().openMutationScope(foreign, *id);
        check(!opened.has_value() && foreign.has_value(), "on: a scope of the other runtime can be opened");
        const auto during = runtime->modelDiscovery().discover(ModelDiscoveryRequest {stable.value(), stoppedToken()});
        check(during.success() && during.value().reachability == Reachability::Cancelled,
              "on: a scope of another runtime does not make this runtime busy, got " + codeOf(during));
        foreign.reset();
        const auto after = runtime->modelDiscovery().discover(ModelDiscoveryRequest {stable.value(), stoppedToken()});
        check(after.success() && after.value().reachability == Reachability::Cancelled,
              "on: nor does it invalidate the snapshot after it closed, got " + codeOf(after));
    }

    check(providerCount(*runtime) == providersBefore && modelCount(*runtime) == modelsBefore,
          "on: nothing was imported, the catalog is unchanged by these calls");
}

// ---- 3. build without real providers: the one fixed error ----------------------------------------------------------------

void unavailableWithoutRealProviders()
{
    Workspace work("off");
    auto runtime = makeRuntime(work.root / "a" / "orchestrator.sqlite3");
    check(runtime->storageAvailable(), "off: the temporary database opened");

    const auto id = addLocalProvider(*runtime, "local-off");
    if (!id) return;
    const std::size_t providersBefore = providerCount(*runtime);
    const std::size_t modelsBefore = modelCount(*runtime);

    auto captured = captureProviderConfig(runtime->providerCatalogService(), *id);
    check(captured.success(), "off: a snapshot of an existing local provider can be captured");
    if (!captured.success()) return;

    const auto valid = runtime->modelDiscovery().discover(ModelDiscoveryRequest {captured.value(), {}});
    check(!valid.success() && codeOf(valid) == "provider_runtime.unavailable", "off: a valid snapshot gives the fixed error, got " + codeOf(valid));
    const auto stopped = runtime->modelDiscovery().discover(ModelDiscoveryRequest {captured.value(), stoppedToken()});
    check(!stopped.success() && codeOf(stopped) == "provider_runtime.unavailable", "off: a stopped token gives the same error, got " + codeOf(stopped));
    const auto invalid = runtime->modelDiscovery().discover(ModelDiscoveryRequest {});
    check(!invalid.success() && codeOf(invalid) == "provider_runtime.unavailable", "off: an invalid request gives the same error, got " + codeOf(invalid));
    if (!valid.success() && !stopped.success() && !invalid.success()) {
        check(valid.error()->message == stopped.error()->message && valid.error()->message == invalid.error()->message,
              "off: the message is one fixed sentence");
    }

    check(providerCount(*runtime) == providersBefore && modelCount(*runtime) == modelsBefore,
          "off: the catalog is unchanged by these calls");
}

template <typename Scenario>
void run(const char* name, Scenario scenario)
{
    try {
        scenario();
    } catch (const std::exception& error) {
        ++failures;
        std::cerr << "EXCEPTION in " << name << ": " << error.what() << '\n';
        std::cerr << "checks=" << checks << " failures=" << failures << '\n';
        std::exit(3);
    } catch (...) {
        ++failures;
        std::cerr << "UNKNOWN EXCEPTION in " << name << '\n';
        std::exit(3);
    }
}

} // namespace

int main()
{
    std::cout << "ModelDiscoveryRuntime_tests: " << (kRealBuild ? "real providers build" : "build without real providers") << '\n';
    run("accessorAndOwnership", accessorAndOwnership);
    if (kRealBuild)
        run("realCompositionWithoutTransport", realCompositionWithoutTransport);
    else
        run("unavailableWithoutRealProviders", unavailableWithoutRealProviders);
    std::cout << "checks=" << checks << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
