#include <ai/ui/ModelListModel.hpp>

#include <QDateTime>
#include <QString>

#include <utility>

namespace {

QDateTime toDateTime(std::chrono::system_clock::time_point value)
{
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
        value.time_since_epoch());
    return QDateTime::fromMSecsSinceEpoch(milliseconds.count(), Qt::UTC);
}

} // namespace

ModelListModel::ModelListModel(QObject* parent)
    : QAbstractListModel(parent)
{
}

int ModelListModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(models_.size());
}

QVariant ModelListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= rowCount()) {
        return {};
    }

    const auto& model = models_[static_cast<std::size_t>(index.row())];
    switch (role) {
    case ModelIdRole: return QString::fromStdString(model.id);
    case ProviderIdRole: return QString::fromStdString(model.providerId);
    case ApiModelIdRole: return QString::fromStdString(model.apiModelId);
    case DisplayNameRole: return QString::fromStdString(model.displayName);
    case ContextWindowTokensRole: return QVariant::fromValue<qulonglong>(model.contextWindowTokens);
    case MaxOutputTokensRole: return QVariant::fromValue<qulonglong>(model.maxOutputTokens);
    case InputPriceMicrosRole:
        return QVariant::fromValue<qulonglong>(model.inputPriceMicrosPerMillionTokens);
    case OutputPriceMicrosRole:
        return QVariant::fromValue<qulonglong>(model.outputPriceMicrosPerMillionTokens);
    case CacheWritePriceMicrosRole:
        return QVariant::fromValue<qulonglong>(model.cacheWritePriceMicrosPerMillionTokens);
    case CacheReadPriceMicrosRole:
        return QVariant::fromValue<qulonglong>(model.cacheReadPriceMicrosPerMillionTokens);
    case EnabledRole: return model.enabled;
    case DefaultRole: return model.isDefault;
    case CreatedAtRole: return toDateTime(model.createdAt);
    case UpdatedAtRole: return toDateTime(model.updatedAt);
    case LongContextEnabledRole: return model.longContextPricing.enabled();
    case LongContextThresholdInputTokensRole:
        return QVariant::fromValue<qulonglong>(model.longContextPricing.thresholdInputTokens);
    case LongContextInputPriceMicrosRole:
        return QVariant::fromValue<qulonglong>(model.longContextPricing.inputPriceMicrosPerMillionTokens);
    case LongContextOutputPriceMicrosRole:
        return QVariant::fromValue<qulonglong>(model.longContextPricing.outputPriceMicrosPerMillionTokens);
    case LongContextCacheWritePriceMicrosRole:
        return QVariant::fromValue<qulonglong>(model.longContextPricing.cacheWritePriceMicrosPerMillionTokens);
    case LongContextCacheReadPriceMicrosRole:
        return QVariant::fromValue<qulonglong>(model.longContextPricing.cacheReadPriceMicrosPerMillionTokens);
    case CacheWriteOneHourPriceMicrosRole:
        return QVariant::fromValue<qulonglong>(model.cacheWriteOneHourPriceMicrosPerMillionTokens);
    case LongContextCacheWriteOneHourPriceMicrosRole:
        return QVariant::fromValue<qulonglong>(
            model.longContextPricing.cacheWriteOneHourPriceMicrosPerMillionTokens);
    case AgentToolAdmissionStateRole: return admission_[static_cast<std::size_t>(index.row())].state;
    case AgentToolAdmissionAllowedRole: return admission_[static_cast<std::size_t>(index.row())].allowed;
    case AgentToolAdmissionRequiredRole: return admission_[static_cast<std::size_t>(index.row())].requiresAdmission;
    case AgentToolAdmissionCanGrantRole: return admission_[static_cast<std::size_t>(index.row())].canGrant;
    case AgentToolAdmissionCanRevokeRole: return admission_[static_cast<std::size_t>(index.row())].canRevoke;
    case AgentToolAdmissionMessageRole: return admission_[static_cast<std::size_t>(index.row())].message;
    case AgentToolAdmissionStateAvailableRole: return admission_[static_cast<std::size_t>(index.row())].available;
    case PriceModeRole: return price_[static_cast<std::size_t>(index.row())].mode;
    case PriceModeLabelRole: return price_[static_cast<std::size_t>(index.row())].label;
    case PriceDeclaredFreeRole: return price_[static_cast<std::size_t>(index.row())].declaredFree;
    case PriceStateAvailableRole: return price_[static_cast<std::size_t>(index.row())].available;
    default: return {};
    }
}

QHash<int, QByteArray> ModelListModel::roleNames() const
{
    return {
        {ModelIdRole, "modelId"},
        {ProviderIdRole, "providerId"},
        {ApiModelIdRole, "apiModelId"},
        {DisplayNameRole, "displayName"},
        {ContextWindowTokensRole, "contextWindowTokens"},
        {MaxOutputTokensRole, "maxOutputTokens"},
        {InputPriceMicrosRole, "inputPriceMicros"},
        {OutputPriceMicrosRole, "outputPriceMicros"},
        {CacheWritePriceMicrosRole, "cacheWritePriceMicros"},
        {CacheReadPriceMicrosRole, "cacheReadPriceMicros"},
        {EnabledRole, "enabled"},
        {DefaultRole, "isDefault"},
        {CreatedAtRole, "createdAt"},
        {UpdatedAtRole, "updatedAt"},
        {LongContextEnabledRole, "longContextEnabled"},
        {LongContextThresholdInputTokensRole, "longContextThresholdInputTokens"},
        {LongContextInputPriceMicrosRole, "longContextInputPriceMicros"},
        {LongContextOutputPriceMicrosRole, "longContextOutputPriceMicros"},
        {LongContextCacheWritePriceMicrosRole, "longContextCacheWritePriceMicros"},
        {LongContextCacheReadPriceMicrosRole, "longContextCacheReadPriceMicros"},
        {CacheWriteOneHourPriceMicrosRole, "cacheWriteOneHourPriceMicros"},
        {LongContextCacheWriteOneHourPriceMicrosRole,
            "longContextCacheWriteOneHourPriceMicros"},
        {AgentToolAdmissionStateRole, "agentToolAdmissionState"},
        {AgentToolAdmissionAllowedRole, "agentToolAdmissionAllowed"},
        {AgentToolAdmissionRequiredRole, "agentToolAdmissionRequired"},
        {AgentToolAdmissionCanGrantRole, "agentToolAdmissionCanGrant"},
        {AgentToolAdmissionCanRevokeRole, "agentToolAdmissionCanRevoke"},
        {AgentToolAdmissionMessageRole, "agentToolAdmissionMessage"},
        {AgentToolAdmissionStateAvailableRole, "agentToolAdmissionStateAvailable"},
        {PriceModeRole, "priceMode"},
        {PriceModeLabelRole, "priceModeLabel"},
        {PriceDeclaredFreeRole, "priceDeclaredFree"},
        {PriceStateAvailableRole, "priceStateAvailable"}
    };
}

// The fixed texts of the four modes. They are the only strings the price projection can hold: nothing of a stored value is ever in them.
ModelListModel::PriceProjection ModelListModel::projectPrice(const ai::application::Model& model)
{
    namespace app = ai::application;
    if (!app::isKnownModelPriceDeclaration(model.priceDeclaration)) {
        return unavailablePrice();
    }
    const bool hasRate = app::modelHasNonZeroRate(model);
    if (model.priceDeclaration == app::ModelPriceDeclaration::ExplicitFree) {
        // Free together with a non-zero rate is a contradiction (the Backend never writes one): it is neither "free" nor "priced".
        if (hasRate || app::checkModelPriceDeclaration(model) != app::ModelPriceDeclarationProblem::None) {
            return unavailablePrice();
        }
        return {QStringLiteral("free"), QStringLiteral("Free (declared by you)"), true, true};
    }
    return hasRate ? PriceProjection {QStringLiteral("rates_entered"), QStringLiteral("Rates entered"), false, true}
                   : PriceProjection {QStringLiteral("unknown"), QStringLiteral("Price not set"), false, true};
}

ModelListModel::PriceProjection ModelListModel::unavailablePrice()
{
    return {QStringLiteral("unavailable"), QStringLiteral("Price state unavailable"), false, false};
}

void ModelListModel::projectPrices()
{
    price_.clear();
    price_.reserve(models_.size());
    for (const auto& model : models_) {
        price_.push_back(projectPrice(model));
    }
}

void ModelListModel::replace(std::vector<ai::application::Model> models)
{
    beginResetModel();
    models_ = std::move(models);
    admission_.clear();
    admission_.reserve(models_.size());
    for (const auto& model : models_) {
        admission_.push_back(ai::ui::model_agent_admission::project(nullptr, model));
    }
    projectPrices();
    endResetModel();
}

void ModelListModel::replace(
    std::vector<ai::application::Model> models, const std::vector<ai::application::Provider>& providers)
{
    beginResetModel();
    models_ = std::move(models);
    admission_.clear();
    admission_.reserve(models_.size());
    for (const auto& model : models_) {
        admission_.push_back(ai::ui::model_agent_admission::project(providers, model));
    }
    projectPrices();
    endResetModel();
}

void ModelListModel::markPriceStateUnavailable()
{
    if (models_.empty()) {
        return;
    }
    for (auto& projection : price_) {
        projection = unavailablePrice();
    }
    emit dataChanged(index(0), index(rowCount() - 1), {PriceModeRole, PriceModeLabelRole, PriceDeclaredFreeRole, PriceStateAvailableRole});
}

void ModelListModel::markAdmissionUnavailable()
{
    if (models_.empty()) {
        return;
    }
    for (auto& projection : admission_) {
        projection = ai::ui::model_agent_admission::unavailable();
    }
    emit dataChanged(index(0), index(rowCount() - 1),
        {AgentToolAdmissionStateRole, AgentToolAdmissionAllowedRole, AgentToolAdmissionRequiredRole, AgentToolAdmissionCanGrantRole,
            AgentToolAdmissionCanRevokeRole, AgentToolAdmissionMessageRole, AgentToolAdmissionStateAvailableRole});
}
