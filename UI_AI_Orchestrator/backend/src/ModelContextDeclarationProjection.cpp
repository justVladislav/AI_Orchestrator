#include <ai/ui/ModelContextDeclarationProjection.hpp>

#include <ai/application/catalog/AgentToolAdmission.hpp>

namespace ai::ui::model_context_declaration {

namespace app = ai::application;

namespace {

// The 64-bit integer is formatted as a 64-bit integer: no double, no narrowing.
QString number(quint64 value) { return QString::number(static_cast<qulonglong>(value)); }

} // namespace

QString textDeclared(quint64 contextWindowTokens, quint64 maxOutputTokens)
{
    return QStringLiteral("Context: %1 tokens; max output: %2 tokens (configured, not measured).").arg(number(contextWindowTokens), number(maxOutputTokens));
}
QString textWindowNotDeclared()
{
    return QStringLiteral("Context window is not set. Configure it in Providers; the server limit has not been measured.");
}
QString textOutputNotDeclared()
{
    return QStringLiteral("Max output is not set. Configure it in Providers; the server limit has not been measured.");
}
QString textOutputExceedsWindow(quint64 contextWindowTokens, quint64 maxOutputTokens)
{
    return QStringLiteral("Configured max output (%1) exceeds context window (%2). Check these values in Providers.")
        .arg(number(maxOutputTokens), number(contextWindowTokens));
}
QString textUnavailable() { return QStringLiteral("Context settings are unavailable; reload before continuing."); }

Projection unavailable()
{
    Projection projection;
    projection.applicable = true;
    projection.available = false;
    projection.state = QStringLiteral("unavailable");
    projection.message = textUnavailable();
    return projection;
}

Projection project(const app::Provider* provider, const app::Model& model)
{
    if (provider == nullptr) return unavailable();

    Projection projection;
    if (!app::isAgentAdmissionGatedKind(provider->kind)) {
        // cloud or unknown: nothing is stated, and an unknown kind is never read as a declaration
        projection.applicable = false;
        projection.available = true;
        projection.state = QStringLiteral("not_applicable");
        return projection;
    }

    projection.applicable = true;
    projection.available = true;
    const quint64 window = model.contextWindowTokens;
    const quint64 output = model.maxOutputTokens;
    if (window == 0) {
        projection.state = QStringLiteral("window_not_declared");
        projection.message = textWindowNotDeclared();
    } else if (output == 0) {
        projection.state = QStringLiteral("output_not_declared");
        projection.message = textOutputNotDeclared();
    } else if (output > window) {
        projection.state = QStringLiteral("output_exceeds_window");
        projection.message = textOutputExceedsWindow(window, output);
    } else {
        projection.state = QStringLiteral("declared");
        projection.message = textDeclared(window, output);
    }
    return projection;
}

void appendTo(QVariantMap& choice, const Projection& projection)
{
    choice.insert(QStringLiteral("modelContextDeclarationState"), projection.state);
    choice.insert(QStringLiteral("modelContextDeclarationMessage"), projection.message);
    choice.insert(QStringLiteral("modelContextDeclarationAvailable"), projection.available);
    choice.insert(QStringLiteral("modelContextDeclarationApplicable"), projection.applicable);
}

void markUnavailable(QVariantMap& choice)
{
    const QVariant applicable = choice.value(QStringLiteral("modelContextDeclarationApplicable"));
    if (!applicable.isValid() || !applicable.toBool()) return;
    appendTo(choice, unavailable());
}

} // namespace ai::ui::model_context_declaration
