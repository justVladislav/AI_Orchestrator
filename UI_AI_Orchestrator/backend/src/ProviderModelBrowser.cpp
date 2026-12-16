#include <ai/ui/ProviderModelBrowser.hpp>

#include <ai/application/providers/ModelMembership.hpp>
#include <ai/ui/ProviderConnectionView.hpp>

#include <QByteArray>
#include <QVariantList>

#include <new>
#include <utility>

namespace {

namespace view = ai::ui::provider_connection;
using ai::application::CatalogReadOutcome;
using ai::application::CatalogReadStatus;
using ai::application::ConnectionOutcomeView;
using ai::application::ConnectionState;

std::string utf8(const QString& value)
{
    const QByteArray bytes = value.toUtf8();
    return std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

/// The reason token of a state that is not Report. (Report itself never asks: it is either available or no_list/inconsistent/replaced.)
QString reasonOf(ConnectionState state)
{
    return QString::fromLatin1(ai::application::connectionStateToken(state));
}

/// The unavailable map: EVERY key is present with a defined value; no row of any earlier call survives (the map is built whole).
QVariantMap unavailable(const ConnectionOutcomeView& source, const QString& reason)
{
    QVariantMap map;
    map.insert(QStringLiteral("available"), false);
    map.insert(QStringLiteral("state"), QString::fromLatin1(ai::application::connectionStateToken(source.state)));
    map.insert(QStringLiteral("requestId"), view::requestIdText(source.requestId));
    map.insert(QStringLiteral("unavailableReason"), reason);
    map.insert(QStringLiteral("listPublished"), false);
    map.insert(QStringLiteral("completenessKind"), QString());
    map.insert(QStringLiteral("completenessReason"), QString());
    map.insert(QStringLiteral("modelCount"), static_cast<qulonglong>(0));
    map.insert(QStringLiteral("catalogRead"), false);
    map.insert(QStringLiteral("catalogErrorCode"), QString());
    map.insert(QStringLiteral("rows"), QVariantList());
    return map;
}

/// The single read of the catalog. A failed Result and an exception are different fixed outcomes; neither text is kept. Running out of
/// memory is the existing process-wide limit and is NOT disguised as an unknown membership.
CatalogReadOutcome readCatalog(const ai::application::ProviderCatalogService& catalog, const std::string& providerId)
{
    try {
        auto result = catalog.listModels(ai::application::ProviderId {providerId});
        if (!result.success()) return CatalogReadOutcome {CatalogReadStatus::ResultFailure, {}};
        return CatalogReadOutcome {CatalogReadStatus::Ok, std::move(result.value())};
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {
        return CatalogReadOutcome {CatalogReadStatus::Exception, {}};   // what() is never read
    } catch (...) {
        return CatalogReadOutcome {CatalogReadStatus::Exception, {}};
    }
}

} // namespace

ProviderModelBrowser::ProviderModelBrowser(
    const ProviderConnectionController& connection, const ai::application::ProviderCatalogService& catalog, QObject* parent)
    : QObject(parent)
    , reader_([&connection](const QString& providerId) { return connection.outcomeFor(providerId); })
    , catalog_(catalog)
{
}

ProviderModelBrowser::ProviderModelBrowser(OutcomeReader reader, const ai::application::ProviderCatalogService& catalog, QObject* parent)
    : QObject(parent)
    , reader_(std::move(reader))
    , catalog_(catalog)
{
}

ProviderModelBrowser::~ProviderModelBrowser() = default;

QVariantMap ProviderModelBrowser::browse(const QString& providerId) const
{
    // B1: ONE copy of the report (header, display rows and raw ids of one requestId); rule P is applied inside the coordinator's view().
    const ConnectionOutcomeView first = reader_(providerId);

    // B2: only a Report with a published list can be browsed; the catalog is NOT read for anything else.
    if (first.state != ConnectionState::Report) return unavailable(first, reasonOf(first.state));
    if (!first.listPublished) return unavailable(first, QStringLiteral("no_list"));

    // B3: the rows and the raw ids must be aligned before anything is indexed by position.
    if (first.models.size() != first.rawModelIds.size()) return unavailable(first, QStringLiteral("inconsistent"));

    // B4: the ONLY I/O. B5: the pure membership of the exact bytes.
    const std::string provider = utf8(providerId);
    const CatalogReadOutcome catalog = readCatalog(catalog_, provider);
    const ai::application::ModelMembershipResult membership = ai::application::computeModelMembership(provider, first.rawModelIds, catalog);

    // B6: the freshness AFTER the I/O (a second, independent read). Report N is never mixed with the data of N+1.
    const ConnectionOutcomeView second = reader_(providerId);
    if (second.state != ConnectionState::Report || second.requestId != first.requestId) {
        return unavailable(second, second.state == ConnectionState::Report ? QStringLiteral("replaced") : reasonOf(second.state));
    }

    // B7: header and rows only from `first`; membership only from B5. B8: no retry.
    QVariantList rows;
    for (std::size_t i = 0; i < first.models.size(); ++i) {
        const ai::application::ModelRowView& row = first.models[i];
        const ai::application::ModelMembershipRow& member = membership.rows[i];
        QVariantMap entry;
        entry.insert(QStringLiteral("display"), view::text(row.display));
        entry.insert(QStringLiteral("ownedBy"), row.ownedByDisplay.has_value() ? view::text(*row.ownedByDisplay) : QString());
        entry.insert(QStringLiteral("hasOwnedBy"), row.ownedByDisplay.has_value());
        entry.insert(QStringLiteral("membership"), QString::fromLatin1(ai::application::modelMembershipToken(member.membership)));
        entry.insert(QStringLiteral("catalogEnabled"), member.catalogEnabled);
        rows.push_back(entry);
    }

    QVariantMap map;
    map.insert(QStringLiteral("available"), true);
    map.insert(QStringLiteral("state"), QStringLiteral("report"));
    map.insert(QStringLiteral("requestId"), view::requestIdText(first.requestId));
    map.insert(QStringLiteral("unavailableReason"), QString());
    map.insert(QStringLiteral("listPublished"), true);
    map.insert(QStringLiteral("completenessKind"), view::text(first.completenessKind));
    map.insert(QStringLiteral("completenessReason"), view::text(first.completenessReason));
    map.insert(QStringLiteral("modelCount"), static_cast<qulonglong>(first.modelCount));
    map.insert(QStringLiteral("catalogRead"), membership.catalogRead);
    map.insert(QStringLiteral("catalogErrorCode"), view::text(membership.catalogErrorCode));
    map.insert(QStringLiteral("rows"), rows);
    return map;
}

void ProviderModelBrowser::onViewChanged(const QString& providerId)
{
    emit browseChanged(providerId);
}

void ProviderModelBrowser::onCatalogChanged()
{
    emit browseChanged(QString());
}
