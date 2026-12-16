#pragma once

#include <ai/application/catalog/ProviderCatalogService.hpp>
#include <ai/ui/ModelListModel.hpp>
#include <ai/ui/ProviderListModel.hpp>

#include <QAbstractItemModel>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QtTypes>

#include <optional>

/** Qt command/read-model adapter for provider and model metadata. */
class ProviderCatalogController final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QAbstractItemModel* providers READ providers CONSTANT)
    Q_PROPERTY(QAbstractItemModel* models READ models CONSTANT)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
    // L4-h C1: the immutable readiness of the runtime COMPOSITION for local agent runs (BackendRuntime::agentAdmissionAvailable, copied at
    // construction). Production composition: false. Not a health check and not a statement about any model.
    Q_PROPERTY(bool agentAdmissionAvailable READ agentAdmissionAvailable CONSTANT)

public:
    explicit ProviderCatalogController(
        ai::application::ProviderCatalogService& service,
        QObject* parent = nullptr);
    // L4-h C1: with the composition readiness (false: the permission command refuses before the service is called).
    ProviderCatalogController(
        ai::application::ProviderCatalogService& service,
        bool agentAdmissionAvailable,
        QObject* parent = nullptr);

    [[nodiscard]] QAbstractItemModel* providers() noexcept;
    [[nodiscard]] QAbstractItemModel* models() noexcept;
    [[nodiscard]] QString lastError() const;
    [[nodiscard]] bool agentAdmissionAvailable() const noexcept { return agentAdmissionAvailable_; }

    Q_INVOKABLE QString createProvider(
        const QString& name,
        const QString& kind,
        const QString& baseUrl);
    Q_INVOKABLE bool updateProvider(
        const QString& providerId,
        const QString& name,
        const QString& kind,
        const QString& baseUrl);
    Q_INVOKABLE bool setProviderEnabled(const QString& providerId, bool enabled);

    // Curated models supported by the provider adapters compiled into this
    // application. QML consumes metadata only; later this implementation can
    // be replaced by a remote catalog without changing the page contract.
    Q_INVOKABLE [[nodiscard]] bool hasBuiltInModelCatalog(const QString& providerKind) const;
    Q_INVOKABLE [[nodiscard]] QVariantList catalogModelsForProvider(
        const QString& providerKind) const;

    // Creates the model of the built-in catalog with that api id for the provider, with EVERY catalog
    // value (flat and cache prices, long-context tier). Returns the new model id, or empty with lastError.
    Q_INVOKABLE QString createCatalogModel(const QString& providerId, const QString& apiModelId);

    Q_INVOKABLE QString createModel(
        const QString& providerId,
        const QString& apiModelId,
        const QString& displayName,
        qulonglong contextWindowTokens,
        qulonglong maxOutputTokens,
        qulonglong inputPriceMicros,
        qulonglong outputPriceMicros);
    // cacheWritePriceMicros/cacheReadPriceMicros are Anthropic prompt-cache
    // rates (MW-P2). Meaningless for a provider/model that never reports
    // cache usage; leave at 0 ("not entered", never "free" - see
    // ai::application::Model's cache price field doc comment).
    Q_INVOKABLE bool updateModelPricing(
        const QString& modelId,
        qulonglong inputPriceMicros,
        qulonglong outputPriceMicros,
        qulonglong cacheWritePriceMicros,
        qulonglong cacheReadPriceMicros);
    // The complete pricing form in ONE atomic Backend update: the flat prices, the cache prices
    // AND the long-context tier. A long-context threshold of 0 together with all long-context
    // prices of 0 is the EXPLICIT removal of the tier (flat pricing); any other combination is
    // validated by the Backend (ProviderCatalogService) and refused with its own typed code and
    // message - QML never re-implements those rules. Nothing is auto-filled: every value is
    // exactly what the caller passes, and a refused save changes nothing. (updateModelPricing()
    // and updateModel() never touch the tier: they leave it as stored.)
    Q_INVOKABLE bool saveModelPricing(
        const QString& modelId,
        qulonglong inputPriceMicros,
        qulonglong outputPriceMicros,
        qulonglong cacheWritePriceMicros,
        qulonglong cacheReadPriceMicros,
        qulonglong longContextThresholdInputTokens,
        qulonglong longContextInputPriceMicros,
        qulonglong longContextOutputPriceMicros,
        qulonglong longContextCacheWritePriceMicros,
        qulonglong longContextCacheReadPriceMicros);
    Q_INVOKABLE bool saveModelPricingWithCacheDuration(
        const QString& modelId,
        qulonglong inputPriceMicros,
        qulonglong outputPriceMicros,
        qulonglong cacheWritePriceMicros,
        qulonglong cacheReadPriceMicros,
        qulonglong cacheWriteOneHourPriceMicros,
        qulonglong longContextThresholdInputTokens,
        qulonglong longContextInputPriceMicros,
        qulonglong longContextOutputPriceMicros,
        qulonglong longContextCacheWritePriceMicros,
        qulonglong longContextCacheReadPriceMicros,
        qulonglong longContextCacheWriteOneHourPriceMicros);
    // Full model edit (apiModelId, display name, context/output token
    // limits, prices) - unlike updateModelPricing() this does not preserve
    // any existing field QML itself owns, so QML must pass the complete,
    // already-prefilled form state. Cache prices are the one exception:
    // ModelFormDialog has no cache-pricing fields of its own, so this always
    // preserves whatever ModelPricingDialog last set rather than silently
    // resetting it to zero on an unrelated metadata edit.
    Q_INVOKABLE bool updateModel(
        const QString& modelId,
        const QString& apiModelId,
        const QString& displayName,
        qulonglong contextWindowTokens,
        qulonglong maxOutputTokens,
        qulonglong inputPriceMicros,
        qulonglong outputPriceMicros);
    Q_INVOKABLE bool setModelEnabled(const QString& modelId, bool enabled);
    // L4-h C1: the ONE explicit command for the user's permission for application-validated agent tools on a model (A1 service). It is
    // refused before any service call while the composition is not ready (code agent_admission.unavailable). Otherwise exactly one service
    // call per command, no retry, no fallback and no other write path; the service re-reads the stored model and decides. After a success the
    // catalog is read again and ONE catalogChanged is emitted. If the permission was saved but the reload failed, the result is false with
    // agent_admission.reload_failed and every admission role is unavailable. No optimistic state is shown by this adapter.
    Q_INVOKABLE bool setModelAgentToolAdmission(const QString& modelId, bool granted);
    // L2-2: the ONE explicit command of the owner's price declaration of a model ("Free (declared by you)": all ten API rates are 0 and the owner
    // says so; hardware and electricity are not part of it). declaredFree=true is exactly ExplicitFree, false is exactly Unspecified: one service
    // call per command, no retry, no rollback, no other write path, nothing about the rates is written (the pricing commands never touch the
    // declaration and this one never touches a rate, the identity, the default or the agent permission). It does NOT depend on
    // agentAdmissionAvailable or on the provider kind. A refused write is false with a fixed English text (never the raw repository text). After
    // a success the catalog is read again and ONE catalogChanged is emitted; if the write happened but the reload failed the result is false with
    // the code catalog.reload_failed and every price/permission role is "unavailable" until the next successful read. An empty id is a missing
    // model: it is never replaced by any selection.
    Q_INVOKABLE bool setModelPriceDeclaration(const QString& modelId, bool declaredFree);
    Q_INVOKABLE bool deleteModel(const QString& modelId);
    Q_INVOKABLE bool setDefaultModel(const QString& providerId, const QString& modelId);
    Q_INVOKABLE void refresh();

signals:
    // Both read models have been refreshed: consumers must not reload once per modelReset.
    void catalogChanged();
    void operationFailed(const QString& code, const QString& message);
    void lastErrorChanged();

private:
    void reportError(const ai::common::Error& error);
    void clearError();
    // Reads providers and models and replaces both read models from that one snapshot. On a read failure nothing is replaced, the error is
    // returned and NOTHING is reported (the callers decide what to report, so one failure never produces two operationFailed).
    [[nodiscard]] std::optional<ai::common::Error> reloadSnapshot();
    // L2-2: the end of a SUCCESSFUL price write (a pricing command or the declaration command): clear the error, read the catalog again and
    // announce it once. If the read fails the write still happened, so this is NOT a success: every price/permission role becomes unavailable,
    // the fixed text says "saved, but not re-read" and the result is false. Nothing is rolled back or repeated.
    [[nodiscard]] bool finishPriceWrite();

    ai::application::ProviderCatalogService& service_;
    const bool agentAdmissionAvailable_ {false};
    ProviderListModel providerModel_;
    ModelListModel modelModel_;
    QString lastError_;
};
