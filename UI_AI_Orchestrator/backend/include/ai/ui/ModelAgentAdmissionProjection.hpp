#pragma once

#include <ai/application/catalog/ProviderCatalogTypes.hpp>

#include <QString>
#include <QVariantMap>

#include <vector>

// L4-h C1: the Qt-side, PURE projection of the user's per-model permission for application-validated agent tools (the A1 policy,
// ai::application::evaluateAgentToolAdmission). It reads a STORED provider and a STORED model and returns ready, safe values and fixed
// texts. It has no I/O, no QObject, no SQL and no mutation, and it never re-implements the token, the endpoint parser or the comparison:
// the decision is the A1 function, "can grant" is the existing token builder succeeding, and nothing here is derived from a price, a name,
// a limit, "enabled" or a credential.
//
// The raw stored value (the token), its hash and its preimage never leave this file: none of them is a field of the result, a text or a log.
//
// State tokens: the five A1 states ("not_required", "not_admitted", "admitted", "binding_changed", "unrecognized") and "unavailable" - there is
// no reliable snapshot of the stored provider/model to judge from. "unavailable" is never "not_admitted". "allowed" is the A1 decision for
// the stored tuple; it is NOT the readiness of the runtime composition and NOT a certificate of anything the model can do.
namespace ai::ui::model_agent_admission {

struct Projection {
    // true: the state was judged from a stored provider and model. false (state "unavailable"): nothing is known about the decision.
    bool available {false};
    QString state;
    bool allowed {false};
    // only the gated kinds of A1 ("local", "openai_compatible") need the permission
    bool requiresAdmission {false};
    // the existing A1 token builder accepts the stored tuple (a known gated kind and a usable address / identifier)
    bool canGrant {false};
    // a non-empty value is stored on the model (a stale, malformed or cloud leftover included): it can be cleared
    bool canRevoke {false};
    QString message;
};

// The fixed English texts (exposed so the tests can compare them literally).
[[nodiscard]] QString textNotAdmitted();
[[nodiscard]] QString textAdmitted();
[[nodiscard]] QString textBindingChanged();
[[nodiscard]] QString textUnrecognized();
[[nodiscard]] QString textUnavailable();
[[nodiscard]] QString textTupleUnusable();
[[nodiscard]] QString textKindNotAvailable();
[[nodiscard]] QString textFeatureDisabled();

// No reliable snapshot: state "unavailable", nothing allowed, nothing to grant or clear.
[[nodiscard]] Projection unavailable();
// The stored model with its stored provider. `provider == nullptr` is an explicit missing provider context: the decision cannot be judged
// (state "unavailable", no grant), while a permission stored on the found model can still be cleared (the A1 revoke needs no provider).
[[nodiscard]] Projection project(const ai::application::Provider* provider, const ai::application::Model& model);
// The same, finding the provider of the model in `providers` by id.
[[nodiscard]] Projection project(const std::vector<ai::application::Provider>& providers, const ai::application::Model& model);

// The map exposed to QML. Keys: available, state, allowed, requiresAdmission, canGrant, canRevoke, message.
[[nodiscard]] QVariantMap toMap(const Projection& projection);

} // namespace ai::ui::model_agent_admission
