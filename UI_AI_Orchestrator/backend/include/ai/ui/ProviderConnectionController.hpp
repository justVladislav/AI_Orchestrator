#pragma once

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/providers/ConnectionCheckCoordinator.hpp>
#include <ai/application/providers/IModelDiscovery.hpp>

#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantMap>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>

/**
 * L1-5c: the thin Qt adapter over the Application's ConnectionCheckCoordinator (design section 60, decisions D1/D2 of section 62).
 *
 * The coordinator owns all logic (rules C/A/P, one physical worker, the latest request wins, outcomes and refusals). This class
 * only (1) translates data (ProviderConnectionView), (2) delivers the coordinator's Notification as Qt signals in a strict order,
 * (3) drives the owner's periodic pump with a QTimer, and (4) lets the bridge wire the configuration signals. It never reads a
 * secret, never opens a connection and never writes the catalog. It must be created, used and destroyed on ONE thread (the UI
 * thread); the worker never touches this object (it only posts a poke through the context of this QObject).
 *
 * Ownership. The discovery port and the catalog are NOT owned: BackendRuntime owns them and must outlive this controller
 * (BackendBridge declares the runtime first and this controller after it). This controller is created on the heap (unique_ptr in the
 * bridge).
 *
 * Progress (D1). A parented owner-thread QTimer of 50 ms runs for the whole life of the controller, is started in the constructor
 * (before any command is possible) and does not depend on the success of Post or of any signal: an idle tick does nothing, a busy
 * tick calls the coordinator's pump(). The default Post is QMetaObject::invokeMethod(..., Qt::QueuedConnection); it only
 * accelerates, never carries the result. The period is a delivery setting, not a timeout of the check and not a promise about the
 * latency of a busy event loop.
 *
 * Delivery (D2). Every Notification is owned by a queue of this adapter; its single ordered `events` stream is emitted strictly in
 * order (a TerminalEvent as checkFinished, a RefusalEvent as checkRefused), then viewChanged for each touched provider (an EMPTY
 * providerId means "every provider's view may differ"), then stateChanged, then providerChanged. A slot that calls back (request,
 * cancel, select) only appends its own Notification behind the current one. After EVERY emit the adapter checks a QPointer to itself
 * and stops without touching a member if it was destroyed from inside the slot. Getters always read the live coordinator; the
 * signals only notify and are never a way to rebuild state.
 *
 * Shutdown. The destructor stops the timer, then destroys the coordinator (it stops and joins its worker) while this QObject is
 * still fully alive; it never processes events, never waits for the UI and never detaches. The time of the join is NOT bounded by
 * the transport timeouts alone (a credential load or a database mutex can lengthen it); it is measured separately (L1-5d).
 */
class ProviderConnectionController final : public QObject
{
    Q_OBJECT
    // The provider whose view is shown. Selecting another provider NEVER cancels a running check of another one.
    Q_PROPERTY(QString providerId READ providerId NOTIFY providerChanged)
    // The state token of the SELECTED provider (see ProviderConnectionView.hpp).
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    // A request is being checked, or a cancelled/superseded worker is still draining (any provider).
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(QString checkingProviderId READ checkingProviderId NOTIFY stateChanged)
    // The full safe view map of the SELECTED provider.
    Q_PROPERTY(QVariantMap report READ report NOTIFY stateChanged)

public:
    /// TEST ONLY. Seams for the headless tests; the product constructor always uses the queued Qt Post, the 50 ms timer and a std::jthread.
    /// There is no Q_PROPERTY, no QML option and no global hook behind them.
    struct TestOptions {
        /// Replaces the queued-Qt Post (reject / throw / run inline). Empty: the queued Qt Post.
        ai::application::ConnectionCheckCoordinator::Post post;
        /// firstRequestId / spawn of the coordinator.
        ai::application::ConnectionCheckCoordinator::Options coordinator;
        /// Period of the pump timer.
        int pumpIntervalMs = 50;
        /// false: the timer is never started (a control that shows what the timer is for).
        bool enableTimer = true;
        /// Called on every timer tick, on the owner thread, with the busy value read at that tick (evidence that the timer path ran).
        std::function<void(bool)> onPumpTick;
    };

    ProviderConnectionController(
        ai::application::IModelDiscovery& discovery,
        const ai::application::ProviderCatalogService& catalog,
        QObject* parent = nullptr);
    /// TEST ONLY.
    ProviderConnectionController(
        ai::application::IModelDiscovery& discovery,
        const ai::application::ProviderCatalogService& catalog,
        TestOptions options,
        QObject* parent);
    ~ProviderConnectionController() override;

    [[nodiscard]] QString providerId() const { return providerId_; }
    [[nodiscard]] QString state() const;
    [[nodiscard]] bool busy() const;
    [[nodiscard]] QString checkingProviderId() const;
    [[nodiscard]] QVariantMap report() const;

    /// Asks for ONE connection check of `providerId`. Returns the accepted request id, or 0 when the request was REFUSED (the reason is
    /// the checkRefused signal and viewFor(providerId).refusal). Sends nothing by itself: everything goes through the coordinator.
    Q_INVOKABLE quint64 checkConnection(const QString& providerId);
    /// Cancels the latest request; true when a request was cancelled.
    Q_INVOKABLE bool cancel();
    /// Chooses the provider whose view is shown; never cancels a check.
    Q_INVOKABLE void selectProvider(const QString& providerId);
    /// The full safe view map of any provider, read live from the coordinator.
    Q_INVOKABLE QVariantMap viewFor(const QString& providerId) const;
    /// C++ ONLY (neither Q_INVOKABLE nor a property): the coordinator's safe outcome view of any provider, read live, INCLUDING the
    /// exact id bytes (rawModelIds) that never reach Qt. viewFor() is outcomeMap() of this value.
    [[nodiscard]] ai::application::ConnectionOutcomeView outcomeFor(const QString& providerId) const;

public slots:
    /// The bridge connects the catalog/credential signals here: a trigger for the coordinator's gate comparison ONLY. It carries no
    /// provider id, code or message and copies nothing of another controller's error.
    void onConfigurationSignal();

signals:
    /// One per accepted request, at the moment it ended. `terminal`: report | error | stale | busy | cancelled | superseded.
    void checkFinished(quint64 requestId, const QString& providerId, const QString& terminal);
    /// An admission refusal (no request id exists). `code` is from the closed set.
    void checkRefused(const QString& providerId, const QString& code);
    /// The view of `providerId` may have changed (empty: every provider's view may differ).
    void viewChanged(const QString& providerId);
    void stateChanged();
    void providerChanged();

private slots:
    void onPumpTick();

private:
    using Coordinator = ai::application::ConnectionCheckCoordinator;

    void deliver(Coordinator::Notification note);
    /// false when this object was destroyed from inside a slot (the caller must return at once).
    bool emitNotification(const Coordinator::Notification& note);

    std::unique_ptr<Coordinator> coordinator_;
    QTimer* timer_ = nullptr;
    QString providerId_;
    std::deque<Coordinator::Notification> queue_;
    bool dispatching_ = false;
    bool lastBusy_ = false;
    std::optional<std::string> lastChecking_;
    std::function<void(bool)> onTick_;
};
