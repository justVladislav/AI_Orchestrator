#pragma once

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/providers/LocalRequestLimitService.hpp>
#include <ai/http/RequestSlotRegistry.hpp>

#include <QObject>
#include <QString>
#include <QVariantMap>

#include <functional>
#include <string>

/**
 * P2-2: the owner's control of the limit of simultaneous local generation requests, at the Qt boundary.
 *
 * A THIN, synchronous adapter over the accepted P2-1 pieces and nothing else: the runtime's ONE LocalRequestLimitService (the only writer),
 * the runtime's ProviderCatalogService (the SAVED provider) and a read-only snapshot reader of the runtime's request queue. It owns no thread,
 * no timer, no cache and no network; it never writes through any other path (no SQL, no second service, no URL parser of its own: the key of a
 * provider is parseProviderEndpoint + localResourceKeyFor of the SAVED record, nothing else).
 *
 * The resource is a local PORT, shared by every provider entry (and every model of it) that uses that port in this app. It is not a GPU, not a
 * process and not a certified server limit; other ports and other applications are separate. No stored row means "No additional limit" - the
 * behaviour before this feature - and this class never writes a default.
 *
 * viewForProvider(providerId) is a READ. The map ALWAYS has exactly these 12 keys (QString / bool / int):
 *   providerId   the id asked for (the hidden identity of the command)
 *   applicable   true for a saved local / openai_compatible provider; false for cloud, unknown kinds and a missing provider
 *   available    true when state is known (no_limit / limited / not_applicable); false for "unavailable"
 *   state        not_applicable | no_limit | limited | unavailable   (unknown is NEVER no_limit)
 *   resourceKey  "loopback:<port>" of the SAVED address, "" when there is none (the identity a later command must repeat)
 *   port         the effective port of the saved address, 0 when there is none
 *   hasLimit     state == limited
 *   limit        1..32 when limited, otherwise 0
 *   policyReady  durable store == live queue (service in sync, queue ready, same limit)
 *   canEdit      Save/Remove are meaningful (applicable and the state is known and the policy is ready)
 *   reason       "" | provider_missing | provider_read_failed | address_invalid | limits_read_failed | stored_invalid | policy_unavailable | queue_mismatch
 *   message      one FIXED sentence per state/reason (no address, no credential, no transport or repository text)
 * Reading never reloads, never writes, never changes the service state and never clears lastError.
 *
 * Commands (each ends in exactly ONE service mutation or none; every refusal is a fixed English sentence in lastError, with lastErrorCode and
 * the provider it belongs to):
 *   setLimit(providerId, expectedResourceKey, limitText)   limitText is a whole decimal number 1..32, as typed (no sign, space, fraction,
 *                                                         exponent, leading zero or overflow, never clamped)
 *   clearLimit(providerId, expectedResourceKey)            a command of its own; it is not "0"
 *   reloadSavedLimits()                                    ONE service.reload(), the only explicit repair
 * Before a mutation the provider is READ AGAIN and its key recomputed; a different expected key (the saved address moved to another port
 * since the form was drawn) is refused with ZERO mutations. A success that cannot be read back answers false with "Saved, but ..." and is
 * neither rolled back nor repeated.
 *
 * limitsChanged() is emitted ONCE per command that changed (or may have changed) the durable store or the live readiness; viewsChanged() asks
 * the read-only viewers to read again (the catalog changed); lastErrorChanged() follows the three error properties. Thread: the UI thread.
 */
class LocalRequestLimitController final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
    Q_PROPERTY(QString lastErrorCode READ lastErrorCode NOTIFY lastErrorChanged)
    // The provider the last error belongs to ("" for a command that is not about one provider: the reload).
    Q_PROPERTY(QString lastErrorProviderId READ lastErrorProviderId NOTIFY lastErrorChanged)

public:
    using SnapshotReader = std::function<ai::http::RequestSlotSnapshot(const std::string& resourceKey)>;

    LocalRequestLimitController(
        ai::application::LocalRequestLimitService& limits,
        ai::application::ProviderCatalogService& catalog,
        SnapshotReader snapshot,
        QObject* parent = nullptr);

    [[nodiscard]] QString lastError() const { return lastError_; }
    [[nodiscard]] QString lastErrorCode() const { return lastErrorCode_; }
    [[nodiscard]] QString lastErrorProviderId() const { return lastErrorProviderId_; }

    Q_INVOKABLE [[nodiscard]] QVariantMap viewForProvider(const QString& providerId) const;
    Q_INVOKABLE bool setLimit(const QString& providerId, const QString& expectedResourceKey, const QString& limitText);
    Q_INVOKABLE bool clearLimit(const QString& providerId, const QString& expectedResourceKey);
    Q_INVOKABLE bool reloadSavedLimits();
    // Only tells the read-only viewers to read again. It never reloads the service and never writes.
    Q_INVOKABLE void refreshViews();

public slots:
    void notifyCatalogChanged();

signals:
    void limitsChanged();
    void viewsChanged();
    void lastErrorChanged();

private:
    enum class Operation { Save, Clear, Reload };
    struct Resolved;

    [[nodiscard]] Resolved resolve(const QString& providerId) const;
    [[nodiscard]] QVariantMap viewOf(const Resolved& resolved, const QString& providerId) const;
    void setError(const char* code, const QString& text, const QString& providerId);
    void clearError();
    void failWith(const ai::common::Error& error, Operation operation, const QString& providerId);

    ai::application::LocalRequestLimitService& limits_;
    ai::application::ProviderCatalogService& catalog_;
    SnapshotReader snapshot_;
    QString lastError_;
    QString lastErrorCode_;
    QString lastErrorProviderId_;
};
