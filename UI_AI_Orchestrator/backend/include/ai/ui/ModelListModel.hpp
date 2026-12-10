#pragma once

#include <ai/application/catalog/ProviderCatalogTypes.hpp>
#include <ai/ui/ModelAgentAdmissionProjection.hpp>

#include <QAbstractListModel>
#include <QString>

#include <vector>

/** Read-only Qt projection of Backend model metadata. */
class ModelListModel final : public QAbstractListModel
{
    Q_OBJECT

public:
    enum Role {
        ModelIdRole = Qt::UserRole + 1,
        ProviderIdRole,
        ApiModelIdRole,
        DisplayNameRole,
        ContextWindowTokensRole,
        MaxOutputTokensRole,
        InputPriceMicrosRole,
        OutputPriceMicrosRole,
        CacheWritePriceMicrosRole,
        CacheReadPriceMicrosRole,
        EnabledRole,
        DefaultRole,
        CreatedAtRole,
        UpdatedAtRole,
        // Long-context tier (appended last so no existing role value shifts). Every value is the
        // Backend's own: QML never derives "enabled" from the threshold itself.
        LongContextEnabledRole,
        LongContextThresholdInputTokensRole,
        LongContextInputPriceMicrosRole,
        LongContextOutputPriceMicrosRole,
        LongContextCacheWritePriceMicrosRole,
        LongContextCacheReadPriceMicrosRole,
        CacheWriteOneHourPriceMicrosRole,
        LongContextCacheWriteOneHourPriceMicrosRole,
        // L4-h C1 (appended: no existing role value shifts): the user's per-model agent-tool permission, projected ONCE per replace from the
        // same stored models/providers snapshot (never re-read from data()). QML never evaluates the token, the address or the kind.
        AgentToolAdmissionStateRole,
        AgentToolAdmissionAllowedRole,
        AgentToolAdmissionRequiredRole,
        AgentToolAdmissionCanGrantRole,
        AgentToolAdmissionCanRevokeRole,
        AgentToolAdmissionMessageRole,
        AgentToolAdmissionStateAvailableRole,
        // L2-2 (appended: no existing role value shifts): the owner's price declaration, projected ONCE per replace in C++ from the stored model
        // (declaration + the ten rates). QML never derives a mode from a number, from the provider kind, from a permission or from a threshold.
        // PriceModeRole is "unknown" (no price entered), "rates_entered", "free" (declared by the owner, all ten rates zero) or "unavailable"
        // (the snapshot is not fresh, the declaration is not one of the two known values, or it contradicts the rates). "rates_entered" does NOT
        // promise that any usage can be priced completely.
        PriceModeRole,
        PriceModeLabelRole,
        PriceDeclaredFreeRole,
        PriceStateAvailableRole
    };
    Q_ENUM(Role)

    explicit ModelListModel(QObject* parent = nullptr);

    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role) const override;
    [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

    // Without a provider context the permission cannot be judged: every new admission role is "unavailable" (the metadata roles work).
    void replace(std::vector<ai::application::Model> models);
    // Models and the providers they were read together with: the admission roles are projected from this one snapshot.
    void replace(std::vector<ai::application::Model> models, const std::vector<ai::application::Provider>& providers);
    // The catalog could not be read (or reloaded): an older "admitted" must not look fresh. Every admission role becomes unavailable
    // (nothing to grant or clear) and QML is told; the metadata roles are left as they were.
    void markAdmissionUnavailable();
    // L2-2: the catalog could not be read (or reloaded) after the price may have changed: an older "free" must not look fresh. Every price
    // role becomes "unavailable" and QML is told; the numeric metadata roles are left as they were. A successful replace restores them.
    void markPriceStateUnavailable();

private:
    // The projection of one model's price declaration (the fixed texts are the only strings it can hold).
    struct PriceProjection {
        QString mode;
        QString label;
        bool declaredFree {false};
        bool available {false};
    };
    [[nodiscard]] static PriceProjection projectPrice(const ai::application::Model& model);
    [[nodiscard]] static PriceProjection unavailablePrice();
    void projectPrices();

    std::vector<ai::application::Model> models_;
    // One entry per model, in the same order.
    std::vector<ai::ui::model_agent_admission::Projection> admission_;
    std::vector<PriceProjection> price_;
};
