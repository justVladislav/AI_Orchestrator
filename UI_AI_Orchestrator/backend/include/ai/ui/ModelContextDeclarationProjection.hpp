#pragma once

#include <ai/application/catalog/ProviderCatalogTypes.hpp>

#include <QString>
#include <QVariantMap>

// L5-1: the Qt-side, PURE projection of the context settings a model has in the CATALOG (Model::contextWindowTokens and
// Model::maxOutputTokens), shown in New Run next to the chosen model. It has no I/O, no QObject, no SQL and no mutation.
//
// What it states: the numbers the catalog holds ("configured"). They are NOT a measurement of the server, NOT the size of the request that
// will be sent and NOT a guarantee that the server accepts the window; the form of a model fills 128K / 4096 by default, so a stored value is
// not proof of a deliberate entry. Nothing here blocks a Run, changes a budget or reads anything but those two numbers and the provider kind.
//
// Only the gated kinds of A1 ("local", "openai_compatible", the existing isAgentAdmissionGatedKind) get a statement; any other kind (cloud or
// unknown) is "not_applicable" with no text. The unsigned 64-bit values are compared BEFORE they are formatted and are formatted from the
// 64-bit integer (never through a double); a zero is never replaced by a default.
//
// State tokens and their priority (the first that holds wins): "window_not_declared" (window == 0, also when both are 0),
// "output_not_declared" (max output == 0), "output_exceeds_window" (max output > window), "declared" (equality is allowed: it is not a
// promise of room for the input). "unavailable": there is no reliable snapshot of the stored model/provider; "not_applicable": not a gated kind.
// The text never contains an address, a key, an admission value or an identifier.
namespace ai::ui::model_context_declaration {

struct Projection {
    // true: the kind is gated (local / openai_compatible) or the snapshot is missing, so a statement or a warning belongs to this model.
    bool applicable {false};
    // true: the state was judged from a stored provider and model. false: nothing is known (state "unavailable").
    bool available {false};
    QString state;
    QString message;
};

// The fixed English texts (exposed so the tests can compare them literally). The numbers are decimal and exact.
[[nodiscard]] QString textDeclared(quint64 contextWindowTokens, quint64 maxOutputTokens);
[[nodiscard]] QString textWindowNotDeclared();
[[nodiscard]] QString textOutputNotDeclared();
[[nodiscard]] QString textOutputExceedsWindow(quint64 contextWindowTokens, quint64 maxOutputTokens);
[[nodiscard]] QString textUnavailable();

// No reliable snapshot: applicable, not available, state "unavailable".
[[nodiscard]] Projection unavailable();
// The stored model with its stored provider. A null provider is a missing provider context: state "unavailable" (never "declared").
[[nodiscard]] Projection project(const ai::application::Provider* provider, const ai::application::Model& model);

// The four choice fields exposed to QML (prefix modelContextDeclaration): State, Message, Available, Applicable.
void appendTo(QVariantMap& choice, const Projection& projection);
// An already built choice whose read failed: an applicable choice becomes "unavailable" (an old "declared" must not look fresh); a choice that
// never carried the fields, or is not applicable, is left as it is.
void markUnavailable(QVariantMap& choice);

} // namespace ai::ui::model_context_declaration
