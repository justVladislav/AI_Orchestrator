#pragma once

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/providers/RoleLoopProbeService.hpp>
#include <ai/providers/IProviderAgentSession.hpp>

#include <QFutureWatcher>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <memory>
#include <optional>

/**
 * R1-B/C step 4b: the Qt boundary of the explicit role-loop check (RoleLoopProbeService) of a SAVED provider/model pair.
 *
 * The controller adds nothing to the verdict. It (1) accepts a ticket for (providerId, modelId, role) - the 180 s deadline of the ticket
 * starts HERE, before any wait for the worker -, (2) runs the ticket on ONE worker (QtConcurrent) and (3) projects the in-memory store into
 * plain maps. It owns no timer of its own, writes no database row, no Run, no usage record and no setting, and a check never blocks
 * anything: its result is a warning shown next to the admission of the model, nothing else.
 *
 * ---- scheduling ----------------------------------------------------------------------------------------------------------------------
 * At most ONE worker call is in flight, and at most ONE newest ticket waits behind it (kept as a handle, not as a second QtConcurrent task).
 * A new startCheck() retires every older ticket inside the service (the executing one is asked to stop and keeps the worker until it
 * returns), replaces the waiting one, and the waiting ticket is handed to the worker only after the previous call returned. A waiting
 * ticket whose deadline passed meanwhile is published TimedOut by the service without any request. The controller starts no second
 * QtConcurrent::run before the first one finished.
 *
 * cancelAll() is NON-BLOCKING: it retires the executing and the waiting ticket (stop requests only) and returns; it is what a Run start
 * calls. The destructor does the same and then WAITS for the one running call to return (the service, the catalog and the session factory
 * outlive this controller), exactly like the other worker-owning controllers.
 *
 * ---- projection (status / statuses) --------------------------------------------------------------------------------------------------
 * Read from the store at the time of the call, by key: the generation of the record is part of the map, so a late result of a retired ticket
 * can never be shown (it never reaches the store). Every map has exactly these keys:
 *   providerId, modelId, role        the key ("planner" | "worker")
 *   state       not_checked | running | verified | failed | stale
 *                 verified = a Fresh record whose outcome is Verified; failed = a Fresh record of any other outcome;
 *                 stale = the record no longer describes the current configuration/settings (never "verified")
 *   outcome     "" for not_checked / running; else verified | not_started | config_changed | timed_out | cancelled | turn_failed |
 *               provider_error | output_limit | turn_limit | first_turn_rejected | final_rejected (a Stale view shows config_changed)
 *   code        the stable safe code of the result ("" when it has none)
 *   generation  decimal string ("0" for not_checked); unique within the application run
 *   staleReason "" | config_changed | settings_changed
 *   usageKnown  true only when at least one turn was attempted AND every attempted turn reported usage
 *   inputTokens, outputTokens        present ONLY when usageKnown (the sum of the reported turns); never a zero for an unknown figure
 */
class RoleLoopProbeController final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY statusChanged)

public:
    // All three outlive the controller. The factory is the runtime's own (admission-checking) agent session factory.
    RoleLoopProbeController(
        ai::application::ProviderCatalogService& catalog,
        ai::providers::IProviderAgentSessionFactory& factory,
        QObject* parent = nullptr);
    ~RoleLoopProbeController() override;

    // A check is accepted or waiting, or the worker is running one.
    [[nodiscard]] bool busy() const noexcept { return inFlight_ || waiting_.has_value(); }

    // Accepts a ticket for a saved model and role ("planner" | "worker") and schedules it. False (and errorOccurred) for an unknown role
    // or an empty id; nothing is accepted then. True means: accepted (the result comes through the store, statusChanged() follows).
    Q_INVOKABLE bool startCheck(const QString& providerId, const QString& modelId, const QString& role);

    // Retires the executing and the waiting ticket. Non-blocking; safe to call at any time (also from a Run start).
    Q_INVOKABLE void cancelAll();

    Q_INVOKABLE QVariantMap status(const QString& providerId, const QString& modelId, const QString& role) const;
    // Every record of the store, in key order.
    Q_INVOKABLE QVariantList statuses() const;

    // The pure projection, exposed for tests.
    [[nodiscard]] static QVariantMap project(const ai::application::RoleLoopProbeView& view);

signals:
    // Something a view of a status may differ in: a ticket was accepted, retired, or finished.
    void statusChanged();
    void errorOccurred(const QString& code, const QString& message);

private:
    void launch(ai::application::RoleLoopProbeTicket ticket);
    void finishWorker();

    std::unique_ptr<ai::application::RoleLoopProbeService> service_;
    // The handle of the ticket the worker is running (a copy; the worker has its own) and of the one newest ticket behind it.
    std::optional<ai::application::RoleLoopProbeTicket> running_;
    std::optional<ai::application::RoleLoopProbeTicket> waiting_;
    bool inFlight_ {false};
    bool closing_ {false};
    QFutureWatcher<ai::application::RoleLoopProbeRunReport> watcher_;
};
