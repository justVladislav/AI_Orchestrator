#include <ai/ui/ProviderConnectionView.hpp>

#include <QVariantList>

namespace ai::ui::provider_connection {

using ai::application::ConnectionCheckCoordinator;
using ai::application::ConnectionOutcomeView;

QString text(const std::string& utf8)
{
    return QString::fromUtf8(utf8.data(), static_cast<qsizetype>(utf8.size()));
}

QString requestIdText(std::uint64_t id)
{
    return QString::number(static_cast<qulonglong>(id));
}

QString terminalToken(ConnectionCheckCoordinator::TerminalKind kind)
{
    using Kind = ConnectionCheckCoordinator::TerminalKind;
    switch (kind) {
    case Kind::Report: return QStringLiteral("report");
    case Kind::Error: return QStringLiteral("error");
    case Kind::Stale: return QStringLiteral("stale");
    case Kind::Busy: return QStringLiteral("busy");
    case Kind::Cancelled: return QStringLiteral("cancelled");
    case Kind::Superseded: return QStringLiteral("superseded");
    }
    return QStringLiteral("error");
}

QVariantMap outcomeMap(const ConnectionOutcomeView& view)
{
    QVariantMap refusal;
    refusal.insert(QStringLiteral("present"), view.refusal.has_value());
    refusal.insert(QStringLiteral("code"), view.refusal.has_value() ? text(view.refusal->code) : QString());
    refusal.insert(QStringLiteral("retryable"), view.refusal.has_value() && view.refusal->retryable);

    QVariantList models;
    for (const ai::application::ModelRowView& row : view.models) {
        QVariantMap entry;
        entry.insert(QStringLiteral("display"), text(row.display));
        entry.insert(QStringLiteral("ownedBy"), row.ownedByDisplay.has_value() ? text(*row.ownedByDisplay) : QString());
        entry.insert(QStringLiteral("hasOwnedBy"), row.ownedByDisplay.has_value());
        models.push_back(entry);
    }

    QVariantMap map;
    map.insert(QStringLiteral("state"), QString::fromLatin1(ai::application::connectionStateToken(view.state)));
    map.insert(QStringLiteral("requestId"), requestIdText(view.requestId));
    map.insert(QStringLiteral("refusal"), refusal);
    map.insert(QStringLiteral("errorCode"), text(view.errorCode));
    map.insert(QStringLiteral("errorText"), text(view.errorText));
    map.insert(QStringLiteral("reachability"), text(view.reachability));
    map.insert(QStringLiteral("verdict"), text(view.verdict));
    map.insert(QStringLiteral("transportCause"), view.transportCause.has_value() ? text(*view.transportCause) : QString());
    map.insert(QStringLiteral("hasTransportCause"), view.transportCause.has_value());
    map.insert(QStringLiteral("httpStatus"), view.httpStatus);
    map.insert(QStringLiteral("safeMessage"), text(view.safeMessage));
    map.insert(QStringLiteral("listPublished"), view.listPublished);
    map.insert(QStringLiteral("completenessKind"), text(view.completenessKind));
    map.insert(QStringLiteral("completenessReason"), text(view.completenessReason));
    map.insert(QStringLiteral("modelCount"), static_cast<qulonglong>(view.modelCount));
    map.insert(QStringLiteral("models"), models);
    map.insert(QStringLiteral("checkedUrl"), view.checkedUrlDisplay.has_value() ? text(*view.checkedUrlDisplay) : QString());
    map.insert(QStringLiteral("hasCheckedUrl"), view.checkedUrlDisplay.has_value());
    map.insert(QStringLiteral("redirectOrigin"), view.redirectOriginDisplay.has_value() ? text(*view.redirectOriginDisplay) : QString());
    map.insert(QStringLiteral("hasRedirectOrigin"), view.redirectOriginDisplay.has_value());
    map.insert(QStringLiteral("requestsSubmitted"), view.requestsSubmitted);
    map.insert(QStringLiteral("elapsedMs"), static_cast<qlonglong>(view.elapsedMs));
    return map;
}

} // namespace ai::ui::provider_connection
