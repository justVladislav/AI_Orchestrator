#include <ai/ui/ModelAgentAdmissionProjection.hpp>

#include <ai/application/catalog/AgentToolAdmission.hpp>

#include <algorithm>

namespace ai::ui::model_agent_admission {

namespace app = ai::application;

QString textNotAdmitted() { return QStringLiteral("Agent tools are off for this model."); }
QString textAdmitted() { return QStringLiteral("Agent tools allowed for this model. Tool arguments are checked by the app."); }
QString textBindingChanged()
{
    return QStringLiteral("The model identifier or server address changed after you allowed agent tools. Review and allow again.");
}
QString textUnrecognized()
{
    return QStringLiteral("The saved agent setting is not recognized. Review and allow again, or clear it.");
}
QString textUnavailable() { return QStringLiteral("Agent tool permission is unavailable. Refresh the catalog."); }
QString textTupleUnusable()
{
    return QStringLiteral("The server address or model identifier cannot be used for agent runs. Check the provider settings.");
}
QString textKindNotAvailable() { return QStringLiteral("Agent tools are not available for this provider kind."); }
QString textFeatureDisabled() { return QStringLiteral("Local agent runs are not enabled in this build."); }

Projection unavailable()
{
    Projection projection;
    projection.available = false;
    projection.state = QStringLiteral("unavailable");
    projection.message = textUnavailable();
    return projection;
}

namespace {

QString stateToken(app::AgentToolAdmissionState state)
{
    switch (state) {
    case app::AgentToolAdmissionState::NotRequired: return QStringLiteral("not_required");
    case app::AgentToolAdmissionState::NotAdmitted: return QStringLiteral("not_admitted");
    case app::AgentToolAdmissionState::Admitted: return QStringLiteral("admitted");
    case app::AgentToolAdmissionState::BindingChanged: return QStringLiteral("binding_changed");
    case app::AgentToolAdmissionState::Unrecognized: return QStringLiteral("unrecognized");
    }
    // Not reachable for a valid enum value; an unknown value is never read as a permission.
    return QStringLiteral("unavailable");
}

QString stateText(app::AgentToolAdmissionState state)
{
    switch (state) {
    case app::AgentToolAdmissionState::NotRequired: return {};
    case app::AgentToolAdmissionState::NotAdmitted: return textNotAdmitted();
    case app::AgentToolAdmissionState::Admitted: return textAdmitted();
    case app::AgentToolAdmissionState::BindingChanged: return textBindingChanged();
    case app::AgentToolAdmissionState::Unrecognized: return textUnrecognized();
    }
    return textUnavailable();
}

} // namespace

Projection project(const app::Provider* provider, const app::Model& model)
{
    if (provider == nullptr) {
        // The provider context is missing: no judgement. A value stored on the found model is a fact that needs no provider to be cleared.
        Projection projection = unavailable();
        projection.canRevoke = !model.agentToolAdmission.empty();
        return projection;
    }

    const app::AgentToolAdmissionDecision decision = app::evaluateAgentToolAdmission(*provider, model);
    const bool gated = app::isAgentAdmissionGatedKind(provider->kind);
    const bool cloud = app::isAgentAdmissionCloudKind(provider->kind);

    Projection projection;
    projection.available = true;
    projection.state = stateToken(decision.state);
    projection.allowed = decision.allowed;
    projection.requiresAdmission = gated;
    projection.canRevoke = !model.agentToolAdmission.empty();
    // The existing builder decides whether the stored tuple is usable; its error (which carries no value of the model) is not read further.
    projection.canGrant = app::buildAgentToolAdmissionToken(*provider, model).success();
    projection.message = stateText(decision.state);

    if (!gated && !cloud) {
        // An unknown kind is neither permitted nor "not required".
        projection.message = textKindNotAvailable();
    } else if (gated && !projection.canGrant && decision.state != app::AgentToolAdmissionState::Admitted) {
        projection.message = textTupleUnusable();
    }
    return projection;
}

Projection project(const std::vector<app::Provider>& providers, const app::Model& model)
{
    const auto found = std::find_if(providers.begin(), providers.end(),
        [&model](const app::Provider& candidate) { return candidate.id == model.providerId; });
    return project(found == providers.end() ? nullptr : &*found, model);
}

QVariantMap toMap(const Projection& projection)
{
    QVariantMap map;
    map.insert(QStringLiteral("available"), projection.available);
    map.insert(QStringLiteral("state"), projection.state);
    map.insert(QStringLiteral("allowed"), projection.allowed);
    map.insert(QStringLiteral("requiresAdmission"), projection.requiresAdmission);
    map.insert(QStringLiteral("canGrant"), projection.canGrant);
    map.insert(QStringLiteral("canRevoke"), projection.canRevoke);
    map.insert(QStringLiteral("message"), projection.message);
    return map;
}

} // namespace ai::ui::model_agent_admission
