#pragma once

#include "ai/application/providers/RoleLoopProbeDeadline.hpp"
#include "ai/application/providers/RoleLoopProbeRunner.hpp"
#include "ai/application/providers/RoleLoopProbeStore.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <vector>

namespace ai::application {

/**
 * R1-B/C 3d.2: the coordinator of role-loop checks. It hands out TICKETS, lets exactly one of them use the runner at a time, and publishes the
 * result of the ticket that is still the newest into RoleLoopProbeStore. It starts no thread of its own: accept() and run() are synchronous
 * calls, and the worker thread that calls run() is step 4's business (the one fixed-size place for it is one call to run() per ticket).
 *
 * ---- tickets ----------------------------------------------------------------------------------------------------------------------------
 * accept(request) is the ACCEPTANCE of the request: it takes the gate words of the provider (before any catalog read), fixes the 180 s deadline
 * (RoleLoopProbeDeadline: the wait for the runner and for the local request slot are inside it), draws a new generation (never reused) and makes
 * the record of the key Running in the store. A ticket has ONE attempt: run() executes it once; a second call answers AlreadyRun.
 *
 * ---- the newest request wins ----------------------------------------------------------------------------------------------------------
 * The whole application has at most ONE executing ticket (inside RoleLoopProbeRunner::run) and ONE pending ticket (the newest accepted one,
 * waiting for the runner). A new accept() retires both older tickets: the pending one loses its right to start, the executing one gets a stop
 * request (it ends as a cancelled run) but keeps the runner until its call returns - the next call to the runner starts only after that return,
 * and a busy runner never swallows the pending ticket. A retired ticket's state is released at once (its Running record is erased) and its
 * late result is dropped whole: it never reaches the store. cancel(ticket) does the same without a replacement. A retired ticket's run() returns
 * Superseded / Abandoned.
 *
 * ---- what run() does for a ticket that is still current ----------------------------------------------------------------------------
 *   1. waits until it is the pending ticket and the runner is free, OR until its deadline / its stop is reached. The deadline is read from the
 *      clock at every wake-up and at least every queuePoll, so a watchdog that never fires cannot keep it in the queue past its deadline. A ticket
 *      that is interrupted while it waits is published as TimedOut (Cancelled for an earlier stop) WITHOUT calling the runner - nothing is sent.
 *      The ticket stays in its slot until its result is published or dropped, all in ONE critical section, so a newer accept() always finds it;
 *   2. calls the runner with the ticket's deadline and the gate words taken at acceptance, outside every lock. The runner compares those words
 *      with its own first reading BEFORE it reads the catalog: an edit between the acceptance and that reading ends the run as ConfigChanged
 *      with nothing read or sent;
 *   3. under the coordinator's lock: if the ticket was retired meanwhile, drops the result; otherwise store.publish(), which compares the gates
 *      once more and stores the result Fresh or Stale. The deadline's own accepted end (TimedOut / Cancelled) is stored as the runner reported
 *      it; neither the coordinator nor the store reconsiders it.
 * Stop requests, the runner call, the watchdog's join and every destruction that can join are OUTSIDE the coordinator's lock. Lock order:
 * coordinator, then the store, then a ticket's deadline (the deadline never calls back while it holds its own lock).
 *
 * ---- lifetime ---------------------------------------------------------------------------------------------------------------------------
 * A ticket's watchdog and the forwarding of the caller's stop end when the ticket ends - finished, retired or abandoned - not when the last copy
 * of its handle disappears. Dropping the last copy of a handle whose ticket was neither run nor cancelled abandons it (its Running record is
 * released). A ticket belongs to the coordinator that accepted it: another coordinator's run() / cancel() answer NotAccepted / false.
 *
 * Preconditions: the catalog, the runner and the store outlive the coordinator; every thread that called run() has returned before the
 * coordinator is destroyed (the destructor retires the tickets and asks them to stop, it does not wait). Handles may outlive the coordinator;
 * they then touch nothing.
 */

namespace detail {
struct RoleLoopProbeTicketState;
struct RoleLoopProbeTicketLease;
struct RoleLoopProbeCoordinatorCore;
} // namespace detail

class RoleLoopProbeCoordinator;

// A handle to one accepted request. Cheap to copy and move. All copies share ONE lease: when the last copy goes away a ticket that was neither
// run nor cancelled is abandoned (its Running record is released and its watchdog ended), so a dropped ticket never leaves a record behind. A
// ticket that has finished or was retired has already released everything; copies of it hold nothing but a few bytes.
class RoleLoopProbeTicket {
public:
    RoleLoopProbeTicket() noexcept;
    ~RoleLoopProbeTicket();
    RoleLoopProbeTicket(const RoleLoopProbeTicket&) noexcept;
    RoleLoopProbeTicket& operator=(const RoleLoopProbeTicket&) noexcept;
    RoleLoopProbeTicket(RoleLoopProbeTicket&&) noexcept;
    RoleLoopProbeTicket& operator=(RoleLoopProbeTicket&&) noexcept;

    // False for a default handle.
    [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(lease_); }
    // 0 for a default handle. Generations are unique within one coordinator.
    [[nodiscard]] std::uint64_t generation() const noexcept;
    [[nodiscard]] RoleLoopProbeKey key() const;

private:
    friend class RoleLoopProbeCoordinator;
    explicit RoleLoopProbeTicket(std::shared_ptr<detail::RoleLoopProbeTicketLease> lease) noexcept;
    std::shared_ptr<detail::RoleLoopProbeTicketLease> lease_;
};

enum class RoleLoopProbeRunStatus : std::uint8_t {
    Completed,       // the result was published and is Fresh
    CompletedStale,  // the result was published, but a gate had moved (or was busy): the record is Stale
    Superseded,      // a newer request retired this ticket: no runner call, or the result was dropped
    Abandoned,       // cancel() or the loss of the last handle retired this ticket: same
    NotAccepted,     // a default handle, a ticket of another coordinator, or the store was full: nothing was started
    AlreadyRun       // run() was already called for this ticket
};

struct RoleLoopProbeRunReport {
    RoleLoopProbeRunStatus status {RoleLoopProbeRunStatus::NotAccepted};
    std::uint64_t generation {0};
    // Set for Completed and CompletedStale: the result as the runner (or the coordinator, for an interrupted ticket) reported it. The store's
    // view of the key is the authority for freshness; for CompletedStale the result must not be read as a verdict.
    std::optional<RoleLoopProbeResult> result;
};

struct RoleLoopProbeCoordinatorConfig {
    // Production keeps the default: 180 s from the acceptance of EACH ticket. A different value exists for tests only.
    std::chrono::milliseconds budget {kRoleLoopProbeDeadline};
    std::shared_ptr<const IRoleLoopProbeClock> clock;   // null: the steady clock
    // One timer per ticket (a timer serves one deadline). Null: the production timer (one interruptible thread per ticket).
    std::function<std::shared_ptr<IRoleLoopProbeTimer>()> timerFactory;
    // A ticket that waits for the runner re-reads the deadline at least this often, so its deadline is enforced even when its watchdog never
    // fires (the wait is also woken at once by the ticket's own stop, a supersede, a cancel and the end of the runner call).
    std::chrono::milliseconds queuePoll {50};
};

class RoleLoopProbeCoordinator {
public:
    RoleLoopProbeCoordinator(
        const ProviderCatalogService& catalog,
        RoleLoopProbeRunner& runner,
        RoleLoopProbeStore& store,
        RoleLoopProbeCoordinatorConfig config = {});
    ~RoleLoopProbeCoordinator();

    RoleLoopProbeCoordinator(const RoleLoopProbeCoordinator&) = delete;
    RoleLoopProbeCoordinator& operator=(const RoleLoopProbeCoordinator&) = delete;

    // Accepts the request now (deadline, gate words, generation, Running record) and retires every older ticket. `external` is a stop of the
    // caller; a stop that is recorded before the deadline ends the ticket as Cancelled.
    [[nodiscard]] RoleLoopProbeTicket accept(const RoleLoopProbeRequest& request, std::stop_token external = {});

    // Executes the ticket once (see the class comment). Blocks the calling thread while the ticket waits for the runner and while it runs.
    // A ticket that this coordinator did not hand out answers NotAccepted.
    [[nodiscard]] RoleLoopProbeRunReport run(RoleLoopProbeTicket& ticket);

    // Retires a ticket that is neither finished nor already retired (released at once, stop requested, watchdog ended). False otherwise, and
    // for a ticket of another coordinator.
    bool cancel(RoleLoopProbeTicket& ticket);

private:
    std::shared_ptr<detail::RoleLoopProbeCoordinatorCore> core_;
};

} // namespace ai::application
