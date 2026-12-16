#include <ai/ui/ProviderConnectionController.hpp>

#include <ai/ui/ProviderConnectionView.hpp>

#include <QByteArray>
#include <QMetaObject>
#include <QPointer>

#include <algorithm>
#include <utility>
#include <variant>

namespace {

namespace view = ai::ui::provider_connection;

std::string utf8(const QString& value)
{
    const QByteArray bytes = value.toUtf8();
    return std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

} // namespace

ProviderConnectionController::ProviderConnectionController(
    ai::application::IModelDiscovery& discovery, const ai::application::ProviderCatalogService& catalog, QObject* parent)
    : ProviderConnectionController(discovery, catalog, TestOptions {}, parent)
{
}

ProviderConnectionController::ProviderConnectionController(
    ai::application::IModelDiscovery& discovery,
    const ai::application::ProviderCatalogService& catalog,
    TestOptions options,
    QObject* parent)
    : QObject(parent)
    , timer_(new QTimer(this))
    , onTick_(std::move(options.onPumpTick))
{
    // The default Post: queue the poke on the event loop of THIS object's thread. Its bool is the contract's bool (an exception is a
    // rejection); it never runs the task here and never waits for the owner. If this object is destroyed, queued events are dropped.
    Coordinator::Post post = std::move(options.post);
    if (!post) {
        QObject* context = this;
        post = [context](std::function<void()> task) -> bool {
            try {
                return QMetaObject::invokeMethod(context, std::move(task), Qt::QueuedConnection);
            } catch (...) {
                return false;
            }
        };
    }

    coordinator_ = std::make_unique<Coordinator>(
        discovery, catalog, std::move(post), [this](Coordinator::Notification note) { deliver(std::move(note)); },
        std::move(options.coordinator));

    // D1: the periodic owner pump runs for the whole life of the controller and starts BEFORE any command can be given.
    timer_->setInterval(options.pumpIntervalMs);
    connect(timer_, &QTimer::timeout, this, &ProviderConnectionController::onPumpTick);
    if (options.enableTimer) timer_->start();
}

ProviderConnectionController::~ProviderConnectionController()
{
    // The timer is stopped first; then the coordinator (stop + join of its worker, alive=false for every late poke) is destroyed
    // while this QObject is still completely alive. No event is processed and nothing is awaited from the UI here.
    timer_->stop();
    coordinator_.reset();
}

// ---- reads (always the live coordinator) ---------------------------------------------------------------------------------

QString ProviderConnectionController::state() const
{
    return QString::fromLatin1(ai::application::connectionStateToken(coordinator_->view(utf8(providerId_)).state));
}

bool ProviderConnectionController::busy() const
{
    return coordinator_->busy();
}

QString ProviderConnectionController::checkingProviderId() const
{
    const std::optional<std::string> checking = coordinator_->checkingProvider();
    return checking.has_value() ? view::text(*checking) : QString();
}

QVariantMap ProviderConnectionController::report() const
{
    return view::outcomeMap(coordinator_->view(utf8(providerId_)));
}

ai::application::ConnectionOutcomeView ProviderConnectionController::outcomeFor(const QString& providerId) const
{
    return coordinator_->view(utf8(providerId));
}

QVariantMap ProviderConnectionController::viewFor(const QString& providerId) const
{
    return view::outcomeMap(outcomeFor(providerId));
}

// ---- commands -------------------------------------------------------------------------------------------------------------
// Each command returns a LOCAL value computed from the coordinator's return: the coordinator may call the Observer, a slot may
// destroy this object, and nothing of *this may be touched after that call.

quint64 ProviderConnectionController::checkConnection(const QString& providerId)
{
    return coordinator_->request(utf8(providerId)).requestId;
}

bool ProviderConnectionController::cancel()
{
    return coordinator_->cancel();
}

void ProviderConnectionController::selectProvider(const QString& providerId)
{
    providerId_ = providerId;
    coordinator_->select(utf8(providerId));
}

void ProviderConnectionController::onConfigurationSignal()
{
    coordinator_->revalidate();
}

void ProviderConnectionController::onPumpTick()
{
    const bool working = coordinator_->busy();
    if (onTick_) onTick_(working);
    // Idle tick: nothing is called. Busy tick: the pump (the only completion path); it is the last action of the slot.
    if (working) coordinator_->pump();
}

// ---- notification delivery ------------------------------------------------------------------------------------------------

void ProviderConnectionController::deliver(Coordinator::Notification note)
{
    queue_.push_back(std::move(note));
    if (dispatching_) return;   // a re-entrant call: the loop below emits it after the current one

    dispatching_ = true;
    QPointer<ProviderConnectionController> guard(this);
    while (guard && !queue_.empty()) {
        Coordinator::Notification current = std::move(queue_.front());
        queue_.pop_front();
        if (!emitNotification(current)) return;   // destroyed from inside a slot: no member is touched any more
    }
    if (guard) dispatching_ = false;
}

bool ProviderConnectionController::emitNotification(const Coordinator::Notification& note)
{
    QPointer<ProviderConnectionController> guard(this);

    // 1. The ordered event stream, strictly in order.
    for (const Coordinator::ConnectionEvent& event : note.events) {
        if (const auto* terminal = std::get_if<Coordinator::TerminalEvent>(&event)) {
            emit checkFinished(static_cast<quint64>(terminal->requestId), view::text(terminal->providerId), view::terminalToken(terminal->kind));
        } else {
            const auto& refusal = std::get<Coordinator::RefusalEvent>(event);
            emit checkRefused(view::text(refusal.providerId), view::text(refusal.code));
        }
        if (!guard) return false;
    }

    // 2. The views that may have changed (an empty id: every provider's view).
    for (const std::string& provider : note.viewsChanged) {
        emit viewChanged(view::text(provider));
        if (!guard) return false;
    }
    if (note.allViewsMayDiffer) {
        emit viewChanged(QString());
        if (!guard) return false;
    }

    // 3. The observable state. NOT only the core's phaseChanged: Checking(A) -> Checking(B) keeps the phase and busy but changes the
    //    checking provider and the selected view. The decision uses the live values and the whole payload; extra notifications are
    //    allowed, missed ones are not.
    const bool busyNow = coordinator_->busy();
    const std::optional<std::string> checkingNow = coordinator_->checkingProvider();
    const std::string selected = utf8(providerId_);
    const bool selectedTouched = std::find(note.viewsChanged.begin(), note.viewsChanged.end(), selected) != note.viewsChanged.end();
    const bool dirty = note.phaseChanged || note.selectionChanged || note.allViewsMayDiffer || !note.events.empty() ||
                       busyNow != lastBusy_ || checkingNow != lastChecking_ || selectedTouched;
    lastBusy_ = busyNow;
    lastChecking_ = checkingNow;
    if (dirty) {
        emit stateChanged();
        if (!guard) return false;
    }

    // 4. The selection.
    if (note.selectionChanged) {
        emit providerChanged();
        if (!guard) return false;
    }
    return true;
}
