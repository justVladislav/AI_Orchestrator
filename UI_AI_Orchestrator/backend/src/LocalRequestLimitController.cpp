#include <ai/ui/LocalRequestLimitController.hpp>

#include <ai/application/providers/LocalRequestLimit.hpp>
#include <ai/application/providers/ProviderEndpoint.hpp>

#include <cstdint>
#include <optional>
#include <utility>

namespace app = ai::application;

namespace {

// ---- the closed table of fixed sentences: no address, no key, no credential, no repository or transport text ------------------------------
QString textNotApplicable() { return QString(); }
QString textNoLimit() { return QStringLiteral("No additional limit."); }
QString textLimited(int value)
{
    return value == 1 ? QStringLiteral("Limit: 1 simultaneous request.") : QStringLiteral("Limit: %1 simultaneous requests.").arg(value);
}
QString textProviderMissing() { return QStringLiteral("This provider is not available. Reload the provider list."); }
QString textProviderReadFailed() { return QStringLiteral("The provider could not be read. Reload before continuing."); }
QString textAddressInvalid() { return QStringLiteral("The saved server address is not valid, so no limit can be shown or set. Fix the address with Edit."); }
QString textLimitsReadFailed() { return QStringLiteral("The saved limits could not be read. Reload saved limits."); }
QString textStoredInvalid() { return QStringLiteral("A saved limit is not valid. Reload saved limits."); }
QString textPolicyUnavailable() { return QStringLiteral("The saved limits are not applied. New local requests are held. Reload saved limits."); }
QString textQueueMismatch() { return QStringLiteral("The running queue does not match the saved limit. Reload saved limits."); }

QString errInvalidValue() { return QStringLiteral("Enter a whole number from 1 to 32."); }
QString errStaleKey() { return QStringLiteral("The server address changed. Reload these settings before saving."); }
QString errNotAvailable() { return QStringLiteral("A limit can be set only for a saved local server with a valid address."); }
QString errSaveFailed() { return QStringLiteral("The limit could not be saved. The previous limit stays in force."); }
QString errClearFailed() { return QStringLiteral("The limit could not be removed. The previous limit stays in force."); }
QString errPolicyUnavailable() { return QStringLiteral("The saved limits are not loaded. Reload saved limits first."); }
QString errSyncFailed()
{
    return QStringLiteral("Saved, but not applied. New local requests are held; reload saved limits before continuing.");
}
QString errReadback() { return QStringLiteral("Saved, but the state could not be read; reload before continuing."); }
QString errReloadFailed()
{
    return QStringLiteral("The saved limits could not be read. New local requests are held; reload saved limits to try again.");
}
QString errReloadStoredInvalid()
{
    return QStringLiteral("A saved limit is not valid. New local requests are held until the saved limits can be read.");
}
QString errGeneric() { return QStringLiteral("The limit could not be changed."); }

constexpr const char* kCodeInvalidValue = "local_limit.invalid_value";
constexpr const char* kCodeStaleKey = "local_limit.stale_key";
constexpr const char* kCodeNotAvailable = "local_limit.not_available";
constexpr const char* kCodeReadback = "local_limit.readback_failed";

// The text exactly as typed: one or two ASCII digits, the first not 0, so "1".."32" only (no sign, space, fraction, exponent, leading zero).
bool parseLimitText(const QString& text, std::int64_t& value)
{
    if (text.size() < 1 || text.size() > 2) return false;
    for (const QChar character : text) {
        if (character.unicode() < u'0' || character.unicode() > u'9') return false;
    }
    if (text.at(0).unicode() == u'0') return false;
    value = text.toInt();
    return app::isValidLocalRequestLimit(value);
}

// P2-2-R1: the sentence and the code of a command that is refused because the FRESH view says the state is not editable. The sentence of the view
// itself is used (fixed, with the advice to reload); only the generic policy state keeps the older command sentence. Never a store-write failure.
struct Refusal {
    const char* code;
    QString text;
};

Refusal refusalFor(const QVariantMap& view)
{
    const QString reason = view.value(QStringLiteral("reason")).toString();
    if (reason == QStringLiteral("stored_invalid")) return {app::kLocalLimitStoredInvalidCode, view.value(QStringLiteral("message")).toString()};
    if (reason == QStringLiteral("limits_read_failed") || reason == QStringLiteral("queue_mismatch")) {
        return {app::kLocalLimitPolicyUnavailableCode, view.value(QStringLiteral("message")).toString()};
    }
    return {app::kLocalLimitPolicyUnavailableCode, errPolicyUnavailable()};
}

bool editable(const QVariantMap& view)
{
    return view.value(QStringLiteral("applicable")).toBool() && view.value(QStringLiteral("available")).toBool() && view.value(QStringLiteral("policyReady")).toBool()
        && view.value(QStringLiteral("canEdit")).toBool();
}

} // namespace

// What the SAVED provider says about its resource key. No store of limits is read here.
struct LocalRequestLimitController::Resolved {
    bool applicable {false};
    // "" | provider_missing | provider_read_failed | address_invalid
    const char* reason {""};
    std::string key;
    int port {0};
};

LocalRequestLimitController::LocalRequestLimitController(
    app::LocalRequestLimitService& limits, app::ProviderCatalogService& catalog, SnapshotReader snapshot, QObject* parent)
    : QObject(parent)
    , limits_(limits)
    , catalog_(catalog)
    , snapshot_(std::move(snapshot))
{
}

LocalRequestLimitController::Resolved LocalRequestLimitController::resolve(const QString& providerId) const
{
    Resolved resolved;
    const auto found = catalog_.findProvider(providerId.toStdString());
    if (!found.success()) {
        resolved.reason = "provider_read_failed";
        return resolved;
    }
    if (!found.value().has_value()) {
        resolved.reason = "provider_missing";
        return resolved;
    }
    const app::Provider& provider = *found.value();
    // cloud and unknown kinds are never limited and never borrow another provider's limit
    const auto configurable = app::usesConfigurableEndpoint(provider.kind);
    if (!configurable.success() || !configurable.value()) return resolved;
    resolved.applicable = true;
    const auto parsed = app::parseProviderEndpoint(provider.kind, provider.baseUrl);
    if (!parsed.success()) {
        resolved.reason = "address_invalid";
        return resolved;
    }
    const auto key = app::localResourceKeyFor(parsed.value().endpoint);
    if (!key.success()) {
        resolved.reason = "address_invalid";
        return resolved;
    }
    resolved.key = key.value();
    resolved.port = static_cast<int>(parsed.value().endpoint.port);
    return resolved;
}

QVariantMap LocalRequestLimitController::viewOf(const Resolved& resolved, const QString& providerId) const
{
    QVariantMap view;
    const auto fill = [&](bool applicable, bool available, const char* state, const QString& key, int port, int limit, bool policyReady, bool canEdit,
                          const char* reason, const QString& message) {
        view.insert(QStringLiteral("providerId"), providerId);
        view.insert(QStringLiteral("applicable"), applicable);
        view.insert(QStringLiteral("available"), available);
        view.insert(QStringLiteral("state"), QString::fromLatin1(state));
        view.insert(QStringLiteral("resourceKey"), key);
        view.insert(QStringLiteral("port"), port);
        view.insert(QStringLiteral("hasLimit"), limit > 0);
        view.insert(QStringLiteral("limit"), limit);
        view.insert(QStringLiteral("policyReady"), policyReady);
        view.insert(QStringLiteral("canEdit"), canEdit);
        view.insert(QStringLiteral("reason"), QString::fromLatin1(reason));
        view.insert(QStringLiteral("message"), message);
    };
    const QString key = QString::fromStdString(resolved.key);

    if (!resolved.applicable) {
        const std::string reason = resolved.reason;
        if (reason == "provider_missing") {
            fill(false, false, "unavailable", QString(), 0, 0, false, false, "provider_missing", textProviderMissing());
        } else if (reason == "provider_read_failed") {
            fill(false, false, "unavailable", QString(), 0, 0, false, false, "provider_read_failed", textProviderReadFailed());
        } else {
            fill(false, true, "not_applicable", QString(), 0, 0, false, false, "", textNotApplicable());
        }
        return view;
    }
    if (resolved.key.empty()) {
        fill(true, false, "unavailable", QString(), 0, 0, false, false, "address_invalid", textAddressInvalid());
        return view;
    }

    // the durable side first: a read error is "unavailable", never "no limit"
    std::optional<std::uint32_t> durable;
    try {
        const auto stored = limits_.list();
        if (!stored.success()) {
            const bool invalid = stored.error().has_value() && stored.error()->code == app::kLocalLimitStoredInvalidCode;
            fill(true, false, "unavailable", key, resolved.port, 0, false, false, invalid ? "stored_invalid" : "limits_read_failed",
                invalid ? textStoredInvalid() : textLimitsReadFailed());
            return view;
        }
        for (const app::LocalRequestLimitRecord& record : stored.value()) {
            if (record.resourceKey == resolved.key) durable = record.maxConcurrent;
        }
    } catch (...) {
        fill(true, false, "unavailable", key, resolved.port, 0, false, false, "limits_read_failed", textLimitsReadFailed());
        return view;
    }

    // the live side: the service must be in step with the store and the queue must hold the same limit
    ai::http::RequestSlotSnapshot live;
    bool liveRead = false;
    try {
        live = snapshot_ ? snapshot_(resolved.key) : ai::http::RequestSlotSnapshot {};
        liveRead = static_cast<bool>(snapshot_);
    } catch (...) {
        liveRead = false;
    }
    if (!liveRead || !limits_.policyInSync() || !live.policyReady) {
        fill(true, false, "unavailable", key, resolved.port, 0, false, false, "policy_unavailable", textPolicyUnavailable());
        return view;
    }
    if (live.limit != durable) {
        fill(true, false, "unavailable", key, resolved.port, 0, false, false, "queue_mismatch", textQueueMismatch());
        return view;
    }
    if (durable.has_value()) {
        fill(true, true, "limited", key, resolved.port, static_cast<int>(*durable), true, true, "", textLimited(static_cast<int>(*durable)));
    } else {
        fill(true, true, "no_limit", key, resolved.port, 0, true, true, "", textNoLimit());
    }
    return view;
}

QVariantMap LocalRequestLimitController::viewForProvider(const QString& providerId) const
{
    return viewOf(resolve(providerId), providerId);
}

void LocalRequestLimitController::setError(const char* code, const QString& text, const QString& providerId)
{
    const QString newCode = QString::fromLatin1(code);
    const bool changed = lastError_ != text || lastErrorCode_ != newCode || lastErrorProviderId_ != providerId;
    lastError_ = text;
    lastErrorCode_ = newCode;
    lastErrorProviderId_ = providerId;
    if (changed) emit lastErrorChanged();
}

void LocalRequestLimitController::clearError()
{
    if (lastError_.isEmpty() && lastErrorCode_.isEmpty() && lastErrorProviderId_.isEmpty()) return;
    lastError_.clear();
    lastErrorCode_.clear();
    lastErrorProviderId_.clear();
    emit lastErrorChanged();
}

// Maps a service error to its fixed sentence. Emits limitsChanged only where the durable store or the live readiness may have changed.
void LocalRequestLimitController::failWith(const ai::common::Error& error, Operation operation, const QString& providerId)
{
    const std::string code = error.code;
    const QString scope = operation == Operation::Reload ? QString() : providerId;
    if (code == app::kLocalLimitRuntimeSyncFailedCode) {
        setError(app::kLocalLimitRuntimeSyncFailedCode, errSyncFailed(), scope);
        emit limitsChanged();
        return;
    }
    if (operation == Operation::Reload) {
        if (code == app::kLocalLimitStoredInvalidCode) setError(app::kLocalLimitStoredInvalidCode, errReloadStoredInvalid(), scope);
        else setError(app::kLocalLimitStoreFailedCode, errReloadFailed(), scope);
        // a failed reload invalidates the live policy: the viewers must read again
        emit limitsChanged();
        return;
    }
    if (code == app::kLocalLimitPolicyUnavailableCode) {
        setError(app::kLocalLimitPolicyUnavailableCode, errPolicyUnavailable(), scope);
    } else if (code == app::kLocalLimitStoreFailedCode) {
        setError(app::kLocalLimitStoreFailedCode, operation == Operation::Save ? errSaveFailed() : errClearFailed(), scope);
    } else if (code == app::kLocalLimitInvalidValueCode) {
        setError(app::kLocalLimitInvalidValueCode, errInvalidValue(), scope);
    } else if (code == app::kLocalLimitInvalidKeyCode) {
        setError(kCodeNotAvailable, errNotAvailable(), scope);
    } else {
        setError(app::kLocalLimitStoreFailedCode, errGeneric(), scope);
    }
}

bool LocalRequestLimitController::setLimit(const QString& providerId, const QString& expectedResourceKey, const QString& limitText)
{
    clearError();
    std::int64_t value = 0;
    if (!parseLimitText(limitText, value)) {
        setError(kCodeInvalidValue, errInvalidValue(), providerId);
        return false;
    }
    // the SAVED provider is read again; the key the owner saw must still be the key of its saved address
    const Resolved resolved = resolve(providerId);
    if (!resolved.applicable || !std::string(resolved.reason).empty() || resolved.key.empty()) {
        setError(kCodeNotAvailable, errNotAvailable(), providerId);
        return false;
    }
    if (resolved.key != expectedResourceKey.toStdString()) {
        setError(kCodeStaleKey, errStaleKey(), providerId);
        return false;
    }
    // a FRESH read of the same provider: a command never repairs an unavailable state by writing (only the explicit reload does)
    const QVariantMap fresh = viewOf(resolved, providerId);
    if (!editable(fresh)) {
        const Refusal refusal = refusalFor(fresh);
        setError(refusal.code, refusal.text, providerId);
        return false;
    }
    const auto result = limits_.setLimit(resolved.key, value);
    if (!result.success()) {
        failWith(*result.error(), Operation::Save, providerId);
        return false;
    }
    // read back: a success that cannot be read is not rolled back and not repeated
    const QVariantMap after = viewOf(resolve(providerId), providerId);
    const bool confirmed = after.value(QStringLiteral("available")).toBool() && after.value(QStringLiteral("hasLimit")).toBool()
        && after.value(QStringLiteral("limit")).toInt() == static_cast<int>(value) && after.value(QStringLiteral("policyReady")).toBool();
    if (!confirmed) setError(kCodeReadback, errReadback(), providerId);
    emit limitsChanged();
    return confirmed;
}

bool LocalRequestLimitController::clearLimit(const QString& providerId, const QString& expectedResourceKey)
{
    clearError();
    const Resolved resolved = resolve(providerId);
    if (!resolved.applicable || !std::string(resolved.reason).empty() || resolved.key.empty()) {
        setError(kCodeNotAvailable, errNotAvailable(), providerId);
        return false;
    }
    if (resolved.key != expectedResourceKey.toStdString()) {
        setError(kCodeStaleKey, errStaleKey(), providerId);
        return false;
    }
    // a FRESH read of the same provider: a command never repairs an unavailable state by writing (only the explicit reload does)
    const QVariantMap fresh = viewOf(resolved, providerId);
    if (!editable(fresh)) {
        const Refusal refusal = refusalFor(fresh);
        setError(refusal.code, refusal.text, providerId);
        return false;
    }
    const auto result = limits_.clearLimit(resolved.key);
    if (!result.success()) {
        failWith(*result.error(), Operation::Clear, providerId);
        return false;
    }
    const QVariantMap after = viewOf(resolve(providerId), providerId);
    const bool confirmed = after.value(QStringLiteral("available")).toBool() && !after.value(QStringLiteral("hasLimit")).toBool()
        && after.value(QStringLiteral("state")).toString() == QStringLiteral("no_limit") && after.value(QStringLiteral("policyReady")).toBool();
    if (!confirmed) setError(kCodeReadback, errReadback(), providerId);
    emit limitsChanged();
    return confirmed;
}

bool LocalRequestLimitController::reloadSavedLimits()
{
    clearError();
    const auto result = limits_.reload();
    if (!result.success()) {
        failWith(*result.error(), Operation::Reload, QString());
        return false;
    }
    emit limitsChanged();
    return true;
}

void LocalRequestLimitController::refreshViews()
{
    emit viewsChanged();
}

void LocalRequestLimitController::notifyCatalogChanged()
{
    refreshViews();
}
