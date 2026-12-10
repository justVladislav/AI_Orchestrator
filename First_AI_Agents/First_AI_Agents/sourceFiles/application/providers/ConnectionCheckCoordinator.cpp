#include "ai/application/providers/ConnectionCheckCoordinator.hpp"

#include <algorithm>
#include <cassert>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ai::application {

namespace {

constexpr std::size_t kRefusalRingSize = 16;

enum class RecordKind { Report, Error, Stale, Cancelled };

// The closed refusal code of a failed capture: the three codes the gate/catalog define, everything else is a storage failure.
std::string refusalCodeOfCapture(const common::Error& error)
{
    if (error.code == kErrorConfigBusy) return kErrorConfigBusy;
    if (error.code == kErrorConfigChanged) return kErrorConfigChanged;
    if (error.code == kErrorProviderNotFound) return kErrorProviderNotFound;
    return kErrorStorage;
}

} // namespace

// ---- private types -------------------------------------------------------------------------------------------------

struct ConnectionCheckCoordinator::Shared {
    std::atomic<bool> alive {true};
    std::thread::id owner;   // set once in the constructor, never changed: readable from any thread
    std::atomic<int> observerFailures {0};
    std::atomic<int> ignoredWrongThreadPokes {0};
};

struct ConnectionCheckCoordinator::Mailbox {
    std::mutex mutex;
    std::atomic<bool> done {false};   // set (release) AFTER outcome and requestId are stored, BEFORE any attempt to notify
    std::uint64_t requestId = 0;
    ConnectionOutcomeView outcome;
};

struct ConnectionCheckCoordinator::Intent {
    std::uint64_t id = 0;
    ProviderId provider;
    ProviderConfigSnapshot snapshot;
    bool launched = false;   // invariant: launched => a Worker with the same id exists
};

struct ConnectionCheckCoordinator::Worker {
    std::jthread thread;
    std::shared_ptr<Mailbox> mailbox;
    std::uint64_t id = 0;
    ProviderId provider;
};

struct ConnectionCheckCoordinator::Record {
    RecordKind kind = RecordKind::Stale;
    std::uint64_t requestId = 0;
    std::uint64_t epoch = 0;
    ConnectionOutcomeView view;   // meaningful for Report and Error only
};

struct ConnectionCheckCoordinator::Entry {
    Phase before = Phase::Idle;
    Notification note;
};

// ---- construction --------------------------------------------------------------------------------------------------

ConnectionCheckCoordinator::ConnectionCheckCoordinator(
    IModelDiscovery& discovery,
    const ProviderCatalogService& catalog,
    Post post,
    Observer observer,
    Options options)
    : discovery_(discovery)
    , catalog_(catalog)
    , post_(std::move(post))
    , observer_(std::move(observer))
    , spawn_(std::move(options.spawn))
    , shared_(std::make_shared<Shared>())
    , nextId_(options.firstRequestId == 0 ? 1 : options.firstRequestId)
{
    shared_->owner = std::this_thread::get_id();
}

ConnectionCheckCoordinator::~ConnectionCheckCoordinator()
{
    // 1. Every poke that is still queued, or will still be issued by the worker, becomes empty.
    shared_->alive.store(false);
    // 2. Unfinished requests are dropped silently: no terminal, no Observer.
    intent_.reset();
    // 3./4. Stop and join the single worker; nothing here waits for an owner dispatch, nothing is detached.
    if (worker_) {
        worker_->thread.request_stop();
        if (worker_->thread.joinable()) worker_->thread.join();
        worker_.reset();
    }
}

// ---- helpers -------------------------------------------------------------------------------------------------------

ConnectionCheckCoordinator::Freshness ConnectionCheckCoordinator::classify(std::uint64_t epoch, const GateState& state) noexcept
{
    if (state.mutating > 0) return Freshness::Busy;
    if (state.epoch == epoch) return Freshness::Fresh;
    return Freshness::Stale;
}

void ConnectionCheckCoordinator::requireOwner() const
{
    assert(std::this_thread::get_id() == shared_->owner && "ConnectionCheckCoordinator: owner-thread-only member");
}

ConnectionCheckCoordinator::Entry ConnectionCheckCoordinator::begin() const
{
    Entry entry;
    entry.before = phase();
    return entry;
}

void ConnectionCheckCoordinator::touchView(Entry& entry, const ProviderId& provider) const
{
    auto& list = entry.note.viewsChanged;
    if (std::find(list.begin(), list.end(), provider) == list.end()) list.push_back(provider);
}

void ConnectionCheckCoordinator::terminal(
    Entry& entry, std::uint64_t id, const ProviderId& provider, TerminalKind kind, std::string errorCode)
{
    TerminalEvent event;
    event.requestId = id;
    event.providerId = provider;
    event.kind = kind;
    event.errorCode = std::move(errorCode);
    entry.note.events.emplace_back(std::move(event));
    touchView(entry, provider);
}

void ConnectionCheckCoordinator::refuse(Entry& entry, const ProviderId& provider, std::string code)
{
    // Newest refusal per provider; a ring of at most 16 providers. Never touches the outcome records.
    removeRefusal(provider);
    refusals_.push_back(RefusalRecord {provider, code, ++refusalSeq_});
    while (refusals_.size() > kRefusalRingSize) refusals_.pop_front();

    RefusalEvent event;
    event.providerId = provider;
    event.code = std::move(code);
    entry.note.events.emplace_back(std::move(event));
    touchView(entry, provider);
}

void ConnectionCheckCoordinator::removeRefusal(const ProviderId& provider)
{
    refusals_.erase(std::remove_if(refusals_.begin(), refusals_.end(),
                        [&](const RefusalRecord& record) { return record.provider == provider; }),
        refusals_.end());
}

void ConnectionCheckCoordinator::storeRecord(const ProviderId& provider, Record record)
{
    records_[provider] = std::make_unique<Record>(std::move(record));
}

void ConnectionCheckCoordinator::finish(Entry& entry)
{
    entry.note.phaseChanged = phase() != entry.before;
    Notification& note = entry.note;
    const bool empty = note.events.empty() && note.viewsChanged.empty() && !note.phaseChanged && !note.selectionChanged &&
                       !note.allViewsMayDiffer;
    if (empty || !observer_) return;

    // Last action of an entry: the payload is moved out, the callable and the shared state are copied, and nothing of
    // *this is touched afterwards - the Observer may call back in, and may even destroy the coordinator.
    Observer observer = observer_;
    std::shared_ptr<Shared> shared = shared_;
    Notification payload = std::move(note);
    try {
        observer(std::move(payload));
    } catch (...) {
        shared->observerFailures.fetch_add(1);
    }
}

// ---- worker start and completion -----------------------------------------------------------------------------------

void ConnectionCheckCoordinator::launch(Entry& entry)
{
    assert(intent_ && !intent_->launched && !worker_);
    const std::uint64_t id = intent_->id;
    const ProviderId provider = intent_->provider;
    const std::uint64_t epoch = intent_->snapshot.epoch;

    // One observation of the gate for the decision (rule P, before the worker exists).
    const Freshness freshness = classify(epoch, catalog_.configGate().read(provider));
    if (freshness != Freshness::Fresh) {
        intent_.reset();
        Record record;
        record.kind = RecordKind::Stale;
        record.requestId = id;
        record.epoch = epoch;
        storeRecord(provider, std::move(record));
        terminal(entry, id, provider, freshness == Freshness::Busy ? TerminalKind::Busy : TerminalKind::Stale);
        return;
    }

    auto worker = std::make_unique<Worker>();
    try {
        worker->mailbox = std::make_shared<Mailbox>();
        worker->id = id;
        worker->provider = provider;

        std::function<void(std::stop_token)> body =
            [port = &discovery_, snapshot = intent_->snapshot, id, mailbox = worker->mailbox, post = post_, shared = shared_,
                self = this, fallback = makeErrorView(kErrorUnexpected)](std::stop_token token) mutable {
                ConnectionOutcomeView outcome;
                try {
                    common::Result<ModelDiscoveryReport> result = port->discover(ModelDiscoveryRequest {snapshot, token});
                    outcome = projectDiscoveryResult(result);
                } catch (...) {
                    outcome = std::move(fallback);   // prepared on the owner thread: this branch allocates nothing new
                }
                {
                    std::lock_guard<std::mutex> lock(mailbox->mutex);
                    mailbox->outcome = std::move(outcome);
                    mailbox->requestId = id;
                }
                // From here on the result cannot be lost, whatever happens to the notification below.
                mailbox->done.store(true, std::memory_order_release);
                try {
                    [[maybe_unused]] const bool accepted =
                        post(std::function<void()>([shared, self] { ConnectionCheckCoordinator::poke(shared, self); }));
                } catch (...) {
                    // A throwing Post is a rejected Post: the owner collects at its next pump.
                }
            };

        std::jthread thread = spawn_ ? spawn_(body) : std::jthread(body);
        if (!thread.joinable()) throw std::runtime_error("the worker thread was not started");
        worker->thread = std::move(thread);
    } catch (...) {
        intent_.reset();
        ConnectionOutcomeView view = makeErrorView(kErrorThreadStartFailed);
        view.requestId = id;
        Record record;
        record.kind = RecordKind::Error;
        record.requestId = id;
        record.epoch = epoch;
        record.view = std::move(view);
        storeRecord(provider, std::move(record));
        terminal(entry, id, provider, TerminalKind::Error, kErrorThreadStartFailed);
        return;
    }
    worker_ = std::move(worker);
    intent_->launched = true;
}

void ConnectionCheckCoordinator::collect(Entry& entry)
{
    if (!worker_) return;
    if (!worker_->mailbox->done.load(std::memory_order_acquire)) return;

    ConnectionOutcomeView outcome;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(worker_->mailbox->mutex);
        outcome = std::move(worker_->mailbox->outcome);
        id = worker_->mailbox->requestId;
    }
    const ProviderId workerProvider = worker_->provider;
    // The worker has published its result; it may still be leaving Post. Post never waits for the owner, so this ends.
    if (worker_->thread.joinable()) worker_->thread.join();
    worker_.reset();
    touchView(entry, workerProvider);

    if (intent_ && intent_->launched && intent_->id == id) {
        // C1: the worker of the current intent. Rule P with ONE observation of the gate.
        const std::uint64_t epoch = intent_->snapshot.epoch;
        const ProviderId provider = intent_->provider;
        intent_.reset();
        const Freshness freshness = classify(epoch, catalog_.configGate().read(provider));

        Record record;
        record.requestId = id;
        record.epoch = epoch;
        outcome.requestId = id;
        if (freshness == Freshness::Fresh) {
            if (outcome.state == ConnectionState::Report) {
                record.kind = RecordKind::Report;
                record.view = std::move(outcome);
                storeRecord(provider, std::move(record));
                terminal(entry, id, provider, TerminalKind::Report);
            } else if (outcome.errorCode == kErrorConfigChanged) {
                record.kind = RecordKind::Stale;
                storeRecord(provider, std::move(record));
                terminal(entry, id, provider, TerminalKind::Stale);
            } else if (outcome.errorCode == kErrorConfigBusy) {
                record.kind = RecordKind::Stale;
                storeRecord(provider, std::move(record));
                terminal(entry, id, provider, TerminalKind::Busy);
            } else {
                const std::string code = outcome.errorCode;
                record.kind = RecordKind::Error;
                record.view = std::move(outcome);
                storeRecord(provider, std::move(record));
                terminal(entry, id, provider, TerminalKind::Error, code);
            }
        } else {
            record.kind = RecordKind::Stale;
            storeRecord(provider, std::move(record));
            terminal(entry, id, provider, freshness == Freshness::Busy ? TerminalKind::Busy : TerminalKind::Stale);
        }
        return;
    }

    // C2: a drain. The result belongs to a request that already ended; nothing is published. The unlaunched intent, if any,
    // starts now (still within this entry, so busy() never drops in between).
    if (intent_ && !intent_->launched) launch(entry);
}

// ---- entries --------------------------------------------------------------------------------------------------------

ConnectionCheckCoordinator::RequestAdmission ConnectionCheckCoordinator::request(const ProviderId& providerId)
{
    requireOwner();
    Entry entry = begin();
    collect(entry);

    RequestAdmission admission;
    if (nextId_ == std::numeric_limits<std::uint64_t>::max()) {
        refuse(entry, providerId, kErrorRequestIdExhausted);
        admission.refusal = RefusalEvent {providerId, kErrorRequestIdExhausted};
    } else {
        const common::Result<ProviderConfigSnapshot> captured = captureProviderConfig(catalog_, providerId);
        if (!captured.success()) {
            const std::string code = refusalCodeOfCapture(captured.error().value_or(common::Error {}));
            refuse(entry, providerId, code);
            admission.refusal = RefusalEvent {providerId, code};
        } else {
            const std::uint64_t id = nextId_++;
            removeRefusal(providerId);
            auto fresh = std::make_unique<Intent>();
            fresh->id = id;
            fresh->provider = providerId;
            fresh->snapshot = captured.value();

            if (intent_) {
                // The previous latest intent ends now; its result (if its worker is running) will be a drain.
                terminal(entry, intent_->id, intent_->provider, TerminalKind::Superseded);
                if (intent_->launched && worker_) worker_->thread.request_stop();
            }
            const bool idle = !worker_;
            intent_ = std::move(fresh);
            touchView(entry, providerId);
            if (idle) launch(entry);
            admission.requestId = id;
        }
    }
    finish(entry);
    return admission;
}

bool ConnectionCheckCoordinator::cancel()
{
    requireOwner();
    Entry entry = begin();
    collect(entry);

    bool cancelled = false;
    if (intent_) {
        // Identity is copied BEFORE the intent is reset.
        const std::uint64_t id = intent_->id;
        const ProviderId provider = intent_->provider;
        const std::uint64_t epoch = intent_->snapshot.epoch;
        const bool launched = intent_->launched;
        intent_.reset();
        if (launched && worker_) worker_->thread.request_stop();

        Record record;
        record.kind = RecordKind::Cancelled;
        record.requestId = id;
        record.epoch = epoch;
        storeRecord(provider, std::move(record));
        terminal(entry, id, provider, TerminalKind::Cancelled);
        cancelled = true;
    }
    finish(entry);
    return cancelled;
}

void ConnectionCheckCoordinator::revalidate()
{
    requireOwner();
    Entry entry = begin();
    collect(entry);

    bool ended = false;
    if (intent_) {
        const std::uint64_t epoch = intent_->snapshot.epoch;
        const ProviderId provider = intent_->provider;
        const Freshness freshness = classify(epoch, catalog_.configGate().read(provider));   // one observation
        if (freshness != Freshness::Fresh) {
            const std::uint64_t id = intent_->id;
            const bool launched = intent_->launched;
            intent_.reset();   // the snapshot is NOT replaced by a new capture
            if (launched && worker_) worker_->thread.request_stop();

            Record record;
            record.kind = RecordKind::Stale;
            record.requestId = id;
            record.epoch = epoch;
            storeRecord(provider, std::move(record));
            terminal(entry, id, provider, freshness == Freshness::Busy ? TerminalKind::Busy : TerminalKind::Stale);
            ended = true;
        }
    }
    if (!ended) entry.note.allViewsMayDiffer = true;
    finish(entry);
}

void ConnectionCheckCoordinator::select(const ProviderId& providerId)
{
    requireOwner();
    Entry entry = begin();
    collect(entry);
    if (selected_ != providerId) {
        selected_ = providerId;
        entry.note.selectionChanged = true;
    }
    touchView(entry, providerId);
    finish(entry);
}

void ConnectionCheckCoordinator::pump()
{
    if (std::this_thread::get_id() != shared_->owner) {
        shared_->ignoredWrongThreadPokes.fetch_add(1);
        return;
    }
    Entry entry = begin();
    collect(entry);
    finish(entry);
}

void ConnectionCheckCoordinator::poke(const std::shared_ptr<Shared>& shared, ConnectionCheckCoordinator* self)
{
    // Before ANY access to *self: the coordinator must still be alive and this must be its owner thread.
    if (!shared->alive.load()) return;
    if (std::this_thread::get_id() != shared->owner) {
        shared->ignoredWrongThreadPokes.fetch_add(1);
        return;
    }
    self->pump();
}

// ---- reads ---------------------------------------------------------------------------------------------------------

ConnectionCheckCoordinator::Phase ConnectionCheckCoordinator::phase() const
{
    requireOwner();
    if (intent_) return Phase::Checking;
    if (worker_) return Phase::Cancelling;
    return Phase::Idle;
}

bool ConnectionCheckCoordinator::busy() const
{
    requireOwner();
    return intent_ != nullptr || worker_ != nullptr;
}

std::optional<ProviderId> ConnectionCheckCoordinator::checkingProvider() const
{
    requireOwner();
    if (intent_) return intent_->provider;
    return std::nullopt;
}

ConnectionOutcomeView ConnectionCheckCoordinator::view(const ProviderId& providerId) const
{
    requireOwner();
    std::optional<GateState> observed;
    auto gate = [&]() -> const GateState& {
        if (!observed.has_value()) observed = catalog_.configGate().read(providerId);   // ONE observation per call
        return *observed;
    };

    ConnectionOutcomeView out;
    if (intent_ && intent_->provider == providerId) {
        out.state = ConnectionState::Checking;
        out.requestId = intent_->id;
    } else if (!intent_ && worker_ && worker_->provider == providerId) {
        out.state = ConnectionState::Cancelling;
        out.requestId = worker_->id;
    } else {
        const auto found = records_.find(providerId);
        if (found == records_.end()) {
            out.state = ConnectionState::NotChecked;
        } else {
            const Record& record = *found->second;
            out.requestId = record.requestId;
            if (record.kind == RecordKind::Cancelled) {
                out.state = ConnectionState::Cancelled;
            } else {
                switch (classify(record.epoch, gate())) {
                case Freshness::Fresh:
                    if (record.kind == RecordKind::Report || record.kind == RecordKind::Error) {
                        out = record.view;
                        out.requestId = record.requestId;
                    } else {
                        out.state = ConnectionState::Stale;
                    }
                    break;
                case Freshness::Busy:
                    out.state = ConnectionState::Busy;    // a mutation is open NOW: nothing of the old outcome is shown
                    break;
                case Freshness::Stale:
                    out.state = ConnectionState::Stale;   // a mutation has passed: nothing of the old outcome is shown
                    break;
                }
            }
        }
    }

    for (const RefusalRecord& refusal : refusals_) {
        if (refusal.provider != providerId) continue;
        ConnectionRefusalView refusalView;
        refusalView.code = refusal.code;
        refusalView.retryable =
            (refusal.code == kErrorConfigBusy || refusal.code == kErrorConfigChanged) && gate().mutating == 0;
        out.refusal = std::move(refusalView);
        break;
    }
    return out;
}

int ConnectionCheckCoordinator::observerFailures() const noexcept
{
    return shared_->observerFailures.load();
}

int ConnectionCheckCoordinator::ignoredWrongThreadPokes() const noexcept
{
    return shared_->ignoredWrongThreadPokes.load();
}

} // namespace ai::application
