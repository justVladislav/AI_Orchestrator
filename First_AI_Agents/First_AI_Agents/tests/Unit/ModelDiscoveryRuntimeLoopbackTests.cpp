// L1-4c: ONE model-list request through BackendRuntime::modelDiscovery() of a REAL runtime (its own temporary SQLite database, its
// own catalog and gate, the product HttpClient) against this test's OWN loopback listener on 127.0.0.1 with an OS-chosen port. No
// Ollama, no port 11434, no external address, no OS credential store, no key (the provider has no credential reference). The
// fixture is the accepted L1-4b CaptureServer, unchanged; the matrix of the adapter (parser, redirects, proxy, timeouts) stays
// with L1-4b and is not repeated here.
//
// Windows only (Winsock fixture); the CMake target exists on Windows with real providers only, never as an empty pass.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped, 5 the fixture could not start.

#ifdef _WIN32

#include "ModelDiscoveryLoopbackServer.hpp"   // first: it pulls in winsock2.h before any windows.h

#include "ai/backend/BackendRuntime.hpp"

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace ai::application;
using namespace ai::testing;
using ai::backend::BackendRuntime;
using ai::backend::BackendRuntimeConfig;
using namespace std::chrono_literals;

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

const std::string kListBody = R"json({"object":"list","data":[{"id":"alpha","owned_by":"vendor"},{"id":"beta"}]})json";

std::string httpReply(const std::string& body)
{
    return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\nConnection: close\r\n\r\n" + body;
}

std::string requestLine(const std::string& head)
{
    return head.substr(0, head.find("\r\n"));
}

bool hasHeader(std::string head, std::string name)
{
    for (char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return head.find("\r\n" + name + ":") != std::string::npos;
}

struct Workspace {
    fs::path root;
    Workspace()
    {
        root = fs::temp_directory_path() /
               ("aio-l14c-loop-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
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

int scenario()
{
    Workspace work;   // declared first: removed after the runtime is gone
    CaptureServer server({{httpReply(kListBody), 0}});
    if (!server.ready()) {
        std::cerr << "the fixture could not start: " << server.failureText() << '\n';
        return 5;
    }

    BackendRuntimeConfig config;
    config.databasePath = work.root / "state" / "orchestrator.sqlite3";
    auto runtime = std::make_unique<BackendRuntime>(std::move(config));
    check(runtime->storageAvailable(), "the temporary database opened");

    // The accessor itself does no I/O.
    IModelDiscovery& port = runtime->modelDiscovery();
    check(&port == &runtime->modelDiscovery(), "the accessor is stable");

    const auto created = runtime->providerCatalogService().createProvider(
        CreateProviderRequest {"loopback-l14c", "local", server.base(), true, std::nullopt});
    check(created.success(), "the local provider (no credential reference) can be created on the loopback /v1 address");
    if (!created.success()) return 1;
    const ProviderId id = created.value();
    const std::size_t modelsBefore = runtime->providerCatalogService().listModels().success()
                                         ? runtime->providerCatalogService().listModels().value().size()
                                         : 0;

    const auto snapshot = captureProviderConfig(runtime->providerCatalogService(), id);
    check(snapshot.success(), "a snapshot can be captured");
    if (!snapshot.success()) return 1;

    // Nothing has been asked yet: neither the accessor, nor the creation, nor the capture touched the server.
    std::this_thread::sleep_for(300ms);
    check(server.accepts() == 0 && server.requests() == 0 && server.bytesReceived() == 0,
          "before discover() the server saw no connection and no byte");

    // The ONE call.
    const auto result = port.discover(ModelDiscoveryRequest {snapshot.value(), {}});

    // Audit only after the join.
    server.finish();
    check(server.ready(), "the fixture started");
    check(server.listenerNonBlocking(), "the listener was non-blocking before the worker started");
    check(server.faults() == FaultCounts {}, "the fixture recorded no fault, got " + server.failureText());
    check(!server.workerFailed(), "workerFailed() agrees with the fault record");
    check(server.accepts() == 1 && server.requests() == 1, "exactly one connection and one request");
    const std::vector<std::string> heads = server.heads();
    check(heads.size() == 1, "exactly one captured head");
    if (heads.size() == 1) {
        check(requestLine(heads[0]) == "GET /v1/models HTTP/1.1", "the request line, got " + requestLine(heads[0]));
        check(!hasHeader(heads[0], "Authorization"), "no Authorization header");
        check(!hasHeader(heads[0], "Content-Length") && !hasHeader(heads[0], "Transfer-Encoding"), "no body is announced");
    }
    check(!server.sawAuthorization(), "the server saw no Authorization at all");

    check(result.success(), "a report");
    if (result.success()) {
        const ModelDiscoveryReport& report = result.value();
        check(report.reachability == Reachability::Reachable && report.verdict == ProtocolVerdict::ModelListOk, "reachable, model-list-ok");
        check(report.httpStatus == 200, "HTTP 200");
        check(report.requestsSubmitted == 1, "one request submitted");
        check(report.transportCause == std::optional<TransportCause>(TransportCause::None), "the transport reported no typed failure");
        check(report.providerId == id && report.epoch == snapshot.value().epoch, "the identity of the snapshot");
        check(report.list.listPublished && report.list.models.size() == 2 && report.list.models[0].apiModelId == "alpha" &&
                  report.list.models[1].apiModelId == "beta" && report.list.completeness.kind == CompletenessKind::Complete,
              "the published Complete list alpha, beta");
        check(report.checkedUrl == std::optional<std::string>(server.url()), "checkedUrl is the loopback /v1/models");
    }

    // No import: the discovery changed nothing in the catalog.
    const auto modelsAfter = runtime->providerCatalogService().listModels();
    check(modelsAfter.success() && modelsAfter.value().size() == modelsBefore && modelsBefore == 0, "the model catalog is unchanged (no import)");

    runtime.reset();   // before the temporary files go
    return failures == 0 ? 0 : 1;
}

} // namespace

int main()
{
    WinsockSession winsock;   // outlives the fixture of scenario()
    if (!winsock.ok()) {
        std::cerr << "Winsock could not start" << std::endl;
        return 5;
    }
    try {
        const int code = scenario();
        std::cout << "checks=" << checks << " failures=" << failures << '\n';
        return code;
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    } catch (...) {
        std::cerr << "UNKNOWN EXCEPTION\n";
        return 3;
    }
}

#else

int main() { return 0; }

#endif
