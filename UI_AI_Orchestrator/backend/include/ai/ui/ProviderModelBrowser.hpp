#pragma once

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/application/providers/ModelDiscoveryView.hpp>
#include <ai/ui/ProviderConnectionController.hpp>

#include <QObject>
#include <QString>
#include <QVariantMap>

#include <functional>

/**
 * L1-6b (design sections 76.7 and 78): the READ-ONLY model browser of a connection-check report.
 *
 * `browse(providerId)` returns ONE consistent map: the header and the rows of one accepted request (one requestId) of the connection
 * controller plus, for every discovered id, its EXACT membership in the provider catalog (ai::application::computeModelMembership over
 * the exact id bytes). It owns no thread, no timer, no cache and no state: every call reads the live state again, so a stale value
 * can live only until the next browseChanged. It never requests, cancels or selects anything, emits no signal from browse(), never
 * calls processEvents and never keeps the gate or a database mutex across the read of the catalog. The exact id bytes (rawModelIds)
 * stay in C++; the map holds only the sanitised display strings of ModelDiscoveryView.
 *
 * Algorithm of browse() (B1-B8): ONE outcome read (first); a state other than Report, an unpublished list or a misaligned list ends
 * there WITHOUT reading the catalog; otherwise ONE catalog read, the pure membership, then a SECOND outcome read after the I/O. The
 * answer is "available" only when the second read is still the same Report (same requestId); otherwise the current unavailable
 * state of the second read is returned with no rows. At most two outcome reads and one catalog read per call, no retry.
 *
 * Honest limit: the guarantee is a consistent map and the freshness check P at the END; it is not a transaction over the
 * coordinator, the catalog, the network and SQLite. A model-only change between the catalog read and the second outcome read is
 * not noticed by that check; it raises catalogChanged -> browseChanged("") and the next browse() shows it.
 *
 * Thread: created, used and destroyed on ONE thread (the UI thread). Lifetime: the connection controller and the catalog are NOT
 * owned and must outlive this object (BackendBridge declares it after both).
 */
class ProviderModelBrowser final : public QObject
{
    Q_OBJECT

public:
    /// TEST ONLY (C++ seam of the artificial `replaced` / `inconsistent` branches): replaces the outcome read. It is not a Q_INVOKABLE,
    /// not a property and not a global hook; the product constructor and the bridge always read ProviderConnectionController::outcomeFor.
    using OutcomeReader = std::function<ai::application::ConnectionOutcomeView(const QString& providerId)>;

    ProviderModelBrowser(
        const ProviderConnectionController& connection, const ai::application::ProviderCatalogService& catalog, QObject* parent = nullptr);
    /// TEST ONLY.
    ProviderModelBrowser(OutcomeReader reader, const ai::application::ProviderCatalogService& catalog, QObject* parent);
    ~ProviderModelBrowser() override;

    /// The closed map of section 76.7 (all keys always present, see the .cpp). Owner thread only; no signal, no timer, no cache.
    Q_INVOKABLE QVariantMap browse(const QString& providerId) const;

public slots:
    /// The connection controller's viewChanged(id): forwards the id (empty: every provider) as browseChanged.
    void onViewChanged(const QString& providerId);
    /// The catalog's catalogChanged(): forwards browseChanged("") (model-only changes do not change any report).
    void onCatalogChanged();

signals:
    /// The map of `providerId` may have changed (empty: of every provider). Carries no data: the receiver calls browse().
    void browseChanged(const QString& providerId);

private:
    OutcomeReader reader_;
    const ai::application::ProviderCatalogService& catalog_;
};
