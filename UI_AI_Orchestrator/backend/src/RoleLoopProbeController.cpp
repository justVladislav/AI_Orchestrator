#include <ai/ui/RoleLoopProbeController.hpp>

#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <cstdint>
#include <utility>

namespace app = ai::application;

namespace {

std::optional<app::RoleLoopProbeRole> parseRole(const QString& role)
{
    if (role == QLatin1String("planner")) return app::RoleLoopProbeRole::Planner;
    if (role == QLatin1String("worker")) return app::RoleLoopProbeRole::Worker;
    return std::nullopt;
}

const char* outcomeToken(app::RoleLoopProbeOutcome outcome) noexcept
{
    switch (outcome) {
    case app::RoleLoopProbeOutcome::Verified: return "verified";
    case app::RoleLoopProbeOutcome::NotStarted: return "not_started";
    case app::RoleLoopProbeOutcome::ConfigChanged: return "config_changed";
    case app::RoleLoopProbeOutcome::TimedOut: return "timed_out";
    case app::RoleLoopProbeOutcome::Cancelled: return "cancelled";
    case app::RoleLoopProbeOutcome::TurnFailed: return "turn_failed";
    case app::RoleLoopProbeOutcome::ProviderError: return "provider_error";
    case app::RoleLoopProbeOutcome::OutputLimit: return "output_limit";
    case app::RoleLoopProbeOutcome::TurnLimit: return "turn_limit";
    case app::RoleLoopProbeOutcome::FirstTurnRejected: return "first_turn_rejected";
    case app::RoleLoopProbeOutcome::FinalRejected: return "final_rejected";
    }
    return "";
}

const char* staleReasonToken(app::RoleLoopProbeStaleReason reason) noexcept
{
    switch (reason) {
    case app::RoleLoopProbeStaleReason::None: return "";
    case app::RoleLoopProbeStaleReason::ConfigChanged: return "config_changed";
    case app::RoleLoopProbeStaleReason::SettingsChanged: return "settings_changed";
    }
    return "";
}

} // namespace

RoleLoopProbeController::RoleLoopProbeController(
    app::ProviderCatalogService& catalog, ai::providers::IProviderAgentSessionFactory& factory, QObject* parent)
    : QObject(parent)
    , service_(std::make_unique<app::RoleLoopProbeService>(catalog, factory))
{
    connect(&watcher_, &QFutureWatcher<app::RoleLoopProbeRunReport>::finished, this, &RoleLoopProbeController::finishWorker);
}

RoleLoopProbeController::~RoleLoopProbeController()
{
    closing_ = true;
    // Stop requests first, then wait: the one running call returns when its runner returns (the transport and the turn loop stop on the
    // ticket's token). Nothing is delivered to this object after the wait.
    watcher_.disconnect(this);
    if (running_.has_value()) static_cast<void>(service_->cancel(*running_));
    if (waiting_.has_value()) static_cast<void>(service_->cancel(*waiting_));
    waiting_.reset();
    watcher_.waitForFinished();
}

bool RoleLoopProbeController::startCheck(const QString& providerId, const QString& modelId, const QString& role)
{
    const auto parsed = parseRole(role);
    if (!parsed.has_value()) {
        emit errorOccurred(QStringLiteral("role_probe.role_invalid"), QStringLiteral("Select the Planner or Worker role."));
        return false;
    }
    app::RoleLoopProbeKey key;
    key.providerId = providerId.toStdString();
    key.modelId = modelId.toStdString();
    key.role = *parsed;

    auto accepted = service_->start(key);
    if (!accepted.success()) {
        emit errorOccurred(
            QString::fromStdString(accepted.error()->code), QString::fromStdString(accepted.error()->message));
        return false;
    }
    // The service retired every older ticket inside accept(); the waiting handle of such a ticket is simply replaced.
    if (inFlight_) {
        waiting_ = std::move(accepted.value());
    } else {
        launch(std::move(accepted.value()));
    }
    emit statusChanged();
    return true;
}

void RoleLoopProbeController::launch(app::RoleLoopProbeTicket ticket)
{
    inFlight_ = true;
    running_ = ticket;
    auto* service = service_.get();
    watcher_.setFuture(QtConcurrent::run([service, ticket = std::move(ticket)]() mutable { return service->run(ticket); }));
}

void RoleLoopProbeController::finishWorker()
{
    inFlight_ = false;
    running_.reset();
    if (closing_) return;
    if (waiting_.has_value()) {
        app::RoleLoopProbeTicket next = std::move(*waiting_);
        waiting_.reset();
        launch(std::move(next));
    }
    emit statusChanged();
}

void RoleLoopProbeController::cancelAll()
{
    bool any = false;
    if (running_.has_value()) any = service_->cancel(*running_) || any;
    if (waiting_.has_value()) {
        any = service_->cancel(*waiting_) || any;
        waiting_.reset();
        any = true;
    }
    if (any) emit statusChanged();
}

QVariantMap RoleLoopProbeController::status(const QString& providerId, const QString& modelId, const QString& role) const
{
    const auto parsed = parseRole(role);
    app::RoleLoopProbeKey key;
    key.providerId = providerId.toStdString();
    key.modelId = modelId.toStdString();
    key.role = parsed.value_or(app::RoleLoopProbeRole::Planner);
    if (!parsed.has_value() || key.providerId.empty() || key.modelId.empty()) {
        // Nothing is known about an unusable key; the unknown state is "not_checked", never a verdict.
        app::RoleLoopProbeView none;
        none.key = key;
        return project(none);
    }
    return project(service_->snapshot(key));
}

QVariantList RoleLoopProbeController::statuses() const
{
    QVariantList list;
    for (const auto& view : service_->list()) list.append(project(view));
    return list;
}

QVariantMap RoleLoopProbeController::project(const app::RoleLoopProbeView& view)
{
    QVariantMap map;
    map.insert(QStringLiteral("providerId"), QString::fromStdString(view.key.providerId));
    map.insert(QStringLiteral("modelId"), QString::fromStdString(view.key.modelId));
    map.insert(QStringLiteral("role"), QString::fromLatin1(app::roleLoopProbeRoleToken(view.key.role)));

    QString state = QStringLiteral("not_checked");
    switch (view.freshness) {
    case app::RoleLoopProbeFreshness::NotChecked: break;
    case app::RoleLoopProbeFreshness::Running: state = QStringLiteral("running"); break;
    case app::RoleLoopProbeFreshness::Stale: state = QStringLiteral("stale"); break;
    case app::RoleLoopProbeFreshness::Fresh:
        state = view.verified() ? QStringLiteral("verified") : QStringLiteral("failed");
        break;
    }
    map.insert(QStringLiteral("state"), state);
    map.insert(QStringLiteral("generation"), QString::number(view.generation));
    map.insert(QStringLiteral("staleReason"), QString::fromLatin1(staleReasonToken(view.staleReason)));

    QString outcome;
    QString code;
    bool usageKnown = false;
    std::uint64_t inputTokens = 0;
    std::uint64_t outputTokens = 0;
    if (view.result.has_value()) {
        outcome = QString::fromLatin1(outcomeToken(view.result->outcome));
        code = QString::fromStdString(view.result->code);
        // Only a complete report counts: one attempted turn without usage makes the whole figure unknown (never a partial sum, never zero).
        int attempted = 0;
        bool complete = true;
        bool overflow = false;
        for (const auto& turn : view.result->turns) {
            if (!turn.attempted) continue;
            ++attempted;
            if (!turn.usage.has_value()) {
                complete = false;
                continue;
            }
            // A sum that does not fit is not a figure: the whole usage is then unknown (never a wrapped, small or zero number).
            if (turn.usage->inputTokens > UINT64_MAX - inputTokens || turn.usage->outputTokens > UINT64_MAX - outputTokens) overflow = true;
            inputTokens += turn.usage->inputTokens;
            outputTokens += turn.usage->outputTokens;
        }
        usageKnown = attempted > 0 && complete && !overflow;
    }
    map.insert(QStringLiteral("outcome"), outcome);
    map.insert(QStringLiteral("code"), code);
    map.insert(QStringLiteral("usageKnown"), usageKnown);
    if (usageKnown) {
        map.insert(QStringLiteral("inputTokens"), static_cast<qulonglong>(inputTokens));
        map.insert(QStringLiteral("outputTokens"), static_cast<qulonglong>(outputTokens));
    }
    return map;
}
