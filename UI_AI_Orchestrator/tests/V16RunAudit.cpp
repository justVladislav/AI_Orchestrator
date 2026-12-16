#include "V16RunAudit.hpp"

#include "V16QtMessageClassifier.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QMetaObject>
#include <QVariantMap>

#include <algorithm>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <utility>

namespace v16 {

// ---- FileEvidenceSink -------------------------------------------------------------------------------------------------------

std::unique_ptr<FileEvidenceSink> FileEvidenceSink::create(const QString& path, QString* errorCode)
{
    std::unique_ptr<FileEvidenceSink> sink(new FileEvidenceSink());
    sink->file_.setFileName(path);
    if (!sink->file_.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        if (errorCode != nullptr) *errorCode = QStringLiteral("evidence.open_failed");
        return nullptr;
    }
    if (errorCode != nullptr) errorCode->clear();
    return sink;
}

bool FileEvidenceSink::append(const QByteArray& line)
{
    if (!file_.isOpen()) return false;
    if (file_.write(line) != line.size()) return false;
    return file_.flush();
}

// ---- FaultMailbox -----------------------------------------------------------------------------------------------------------

void FaultMailbox::bind(std::shared_ptr<Link> link)
{
    std::lock_guard<std::mutex> lock(mutex_);
    link_ = std::move(link);
}

void FaultMailbox::unbind()
{
    std::lock_guard<std::mutex> lock(mutex_);
    link_.reset();
}

void FaultMailbox::raise() noexcept
{
    ++count_;
    notifyOwner(false);
}

void FaultMailbox::raiseDiagnostic() noexcept
{
    ++diagnostics_;
    notifyOwner(true);
}

void FaultMailbox::notifyOwner(bool diagnostic) noexcept
{
    try {
        std::shared_ptr<Link> link;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            link = link_;
        }
        if (!link) return;
        QCoreApplication* application = QCoreApplication::instance();
        if (application == nullptr) return;
        // The functor runs on the application (owner) thread; `link->audit` is cleared by the audit's destructor on that same thread.
        QMetaObject::invokeMethod(application, [link, diagnostic] {
            if (link->audit == nullptr) return;
            if (diagnostic) link->audit->handleExternalDiagnostic();
            else link->audit->handleExternalFault();
        }, Qt::QueuedConnection);
    } catch (...) {
        // a mailbox must never throw out of a logging thread
    }
}

// ---- QtMessageFaultGuard ----------------------------------------------------------------------------------------------------

namespace {

std::mutex g_guardMutex;
std::shared_ptr<FaultMailbox> g_guardMailbox;
QtMessageHandler g_guardPrevious = nullptr;
bool g_guardActive = false;

void faultHandler(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    std::shared_ptr<FaultMailbox> mailbox;
    QtMessageHandler previous = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_guardMutex);
        mailbox = g_guardMailbox;
        previous = g_guardPrevious;
    }
    // Classify BEFORE counting (L1-7k): the one exact clipboard retry is a diagnostic, every other warning/critical/fatal message stays a stop-class fault.
    if (mailbox) {
        const QtMessageClass messageClass = classifyQtMessage(type, context.category, message);
        if (messageClass == QtMessageClass::StopClass) mailbox->raise();
        else if (messageClass == QtMessageClass::ClipboardRetryDiagnostic) mailbox->raiseDiagnostic();
    }
    // Diagnostics are never swallowed. (1) An EXPLICIT stderr echo: the previous handler is the Qt default one when nobody installed another, and
    // on Windows that one writes to the debugger unless it decides to log to stderr, so stderr is not left to it. A previous handler that also
    // writes to stderr makes the line appear twice; that is accepted, exactly-once is not promised. Formatting only, no global Qt setting touched.
    try {
        const QByteArray line = qFormatLogMessage(type, context, message).toLocal8Bit();
        std::fprintf(stderr, "%s\n", line.constData());
        std::fflush(stderr);
    } catch (...) {
        // a logging handler must never throw
    }
    // (2) the previous handler sees EVERY message, OUTSIDE the lock
    if (previous != nullptr) previous(type, context, message);
}

} // namespace

QtMessageFaultGuard::QtMessageFaultGuard(std::shared_ptr<FaultMailbox> mailbox)
{
    std::lock_guard<std::mutex> lock(g_guardMutex);
    if (g_guardActive) throw std::logic_error("a QtMessageFaultGuard is already active");
    g_guardMailbox = std::move(mailbox);
    g_guardPrevious = qInstallMessageHandler(faultHandler);
    g_guardActive = true;
}

QtMessageFaultGuard::~QtMessageFaultGuard()
{
    std::lock_guard<std::mutex> lock(g_guardMutex);
    qInstallMessageHandler(g_guardPrevious);   // the earlier handler is back, also during exception unwinding
    g_guardPrevious = nullptr;
    g_guardMailbox.reset();
    g_guardActive = false;
}

// ---- RunAudit ---------------------------------------------------------------------------------------------------------------

namespace {

constexpr int kExitIncomplete = 10;
constexpr int kExitStop = 11;
constexpr int kExitWriter = 12;
constexpr int kExitQtWarning = 13;

/// Strict decimal id: digits only, no sign, no leading zero, fits quint64, not 0.
bool parseDecimalId(const QString& text, quint64* out)
{
    if (text.isEmpty() || text.size() > 20) return false;
    if (text[0] == QLatin1Char('0')) return false;
    for (const QChar c : text) {
        if (c < QLatin1Char('0') || c > QLatin1Char('9')) return false;
    }
    bool ok = false;
    const quint64 value = text.toULongLong(&ok, 10);
    if (!ok || value == 0 || QString::number(value) != text) return false;
    *out = value;
    return true;
}

/// The WHITELIST of a report snapshot (no rows, no raw ids, no owner names, no provider display names, no error text).
QJsonObject snapshotOf(const QVariantMap& view)
{
    QJsonObject snapshot;
    snapshot.insert(QStringLiteral("state"), view.value(QStringLiteral("state")).toString());
    snapshot.insert(QStringLiteral("reachability"), view.value(QStringLiteral("reachability")).toString());
    snapshot.insert(QStringLiteral("verdict"), view.value(QStringLiteral("verdict")).toString());
    snapshot.insert(QStringLiteral("httpStatus"), view.value(QStringLiteral("httpStatus")).toInt());
    snapshot.insert(QStringLiteral("listPublished"), view.value(QStringLiteral("listPublished")).toBool());
    snapshot.insert(QStringLiteral("completenessKind"), view.value(QStringLiteral("completenessKind")).toString());
    snapshot.insert(QStringLiteral("completenessReason"), view.value(QStringLiteral("completenessReason")).toString());
    snapshot.insert(QStringLiteral("modelCount"), static_cast<double>(view.value(QStringLiteral("modelCount")).toULongLong()));
    snapshot.insert(QStringLiteral("requestsSubmitted"), view.value(QStringLiteral("requestsSubmitted")).toInt());
    snapshot.insert(QStringLiteral("elapsedMs"), static_cast<double>(view.value(QStringLiteral("elapsedMs")).toLongLong()));
    snapshot.insert(QStringLiteral("checkedUrl"), view.value(QStringLiteral("checkedUrl")).toString());
    snapshot.insert(QStringLiteral("errorCode"), view.value(QStringLiteral("errorCode")).toString());
    snapshot.insert(QStringLiteral("refusalCode"), view.value(QStringLiteral("refusal")).toMap().value(QStringLiteral("code")).toString());
    return snapshot;
}

} // namespace

RunAudit::RunAudit(::ProviderConnectionController& controller, EvidenceSink& sink, AuditOptions options, QObject* parent)
    : QObject(parent)
    , controller_(&controller)
    , sink_(sink)
    , options_(std::move(options))
{
    if (!options_.clock) options_.clock = [] { return QDateTime::currentDateTimeUtc(); };
    connect(&controller, &::ProviderConnectionController::checkFinished, this, &RunAudit::onFinished);
    connect(&controller, &::ProviderConnectionController::checkRefused, this, &RunAudit::onRefused);
    connect(&controller, &::ProviderConnectionController::stateChanged, this, &RunAudit::onStateChanged);

    QJsonObject start;
    start.insert(QStringLiteral("kind"), QStringLiteral("run-start"));
    start.insert(QStringLiteral("profileRoot"), options_.profileRoot);
    start.insert(QStringLiteral("limit"), options_.limit);
    start.insert(QStringLiteral("hostIdentity"), QStringLiteral("AIOrchestratorV16Host"));
    emitRecord(std::move(start));

    if (options_.faults) {
        link_ = std::make_shared<FaultMailbox::Link>();
        link_->audit = this;
        options_.faults->bind(link_);
        if (options_.faults->count() > 0) handleExternalFault();   // a warning that came before the audit existed
        if (options_.faults->diagnosticCount() > 0) absorbDiagnostics();   // a diagnostic that came before the audit existed (no lock)
    }
}

RunAudit::~RunAudit()
{
    // The mailbox must never reach a destroyed audit: the link is cleared on THIS (owner) thread, where its queued functor also runs.
    if (link_) link_->audit = nullptr;
    if (options_.faults) options_.faults->unbind();
    if (!finalized_) {
        try {
            finalize(QStringLiteral("destroyed"));   // best effort; the sink must outlive the audit
        } catch (...) {
        }
    }
}

int RunAudit::terminalCount(const QString& kind) const
{
    const auto found = terminals_.find(kind);
    return found == terminals_.end() ? 0 : found->second;
}

QJsonObject RunAudit::counters() const
{
    QJsonObject counts;
    counts.insert(QStringLiteral("acceptedIds"), static_cast<int>(accepted_.size()));
    counts.insert(QStringLiteral("refusals"), refusals_);
    counts.insert(QStringLiteral("reportsMatched"), reportsMatched_);
    counts.insert(QStringLiteral("qtWarnings"), faultCount());   // stop-class messages only; never reduced
    QJsonObject diagnostics;
    diagnostics.insert(QStringLiteral("clipboardRetry"), diagnosticCount());
    counts.insert(QStringLiteral("qtDiagnostics"), diagnostics);
    QJsonObject byKind;
    for (const auto& entry : terminals_) byKind.insert(entry.first, entry.second);
    counts.insert(QStringLiteral("terminals"), byKind);
    counts.insert(QStringLiteral("locked"), locked_);
    counts.insert(QStringLiteral("lockReason"), lockReason_);
    return counts;
}

void RunAudit::emitRecord(QJsonObject record)
{
    if (writerFailed_) return;   // a failed writer is never used to log its own failure
    if (closed_) return;         // run-end is the LAST record of this audit; later events only change the in-memory result
    record.insert(QStringLiteral("v"), 1);
    record.insert(QStringLiteral("seq"), static_cast<double>(++seq_));
    record.insert(QStringLiteral("utc"), options_.clock().toString(Qt::ISODateWithMs));
    record.insert(QStringLiteral("runId"), options_.runId);
    const QByteArray line = QJsonDocument(record).toJson(QJsonDocument::Compact) + '\n';
    bool ok = false;
    try {
        ok = sink_.append(line);
    } catch (...) {
        ok = false;
    }
    if (!ok) {
        writerFailed_ = true;
        lockOnly(QStringLiteral("writer.failure"));
        if (std::find(stopCodes_.begin(), stopCodes_.end(), QStringLiteral("writer.failure")) == stopCodes_.end())
            stopCodes_.push_back(QStringLiteral("writer.failure"));
    }
}

void RunAudit::lockOnly(const QString& reason)
{
    if (locked_) return;
    locked_ = true;
    lockReason_ = reason;
    if (options_.lockHook) {
        try {
            options_.lockHook();
        } catch (...) {
        }
    }
}

void RunAudit::addStop(const QString& code, bool anomaly)
{
    if (std::find(stopCodes_.begin(), stopCodes_.end(), code) != stopCodes_.end()) return;
    stopCodes_.push_back(code);
    if (anomaly) ++anomalies_;
    lockOnly(code);
    QJsonObject record = counters();
    record.insert(QStringLiteral("kind"), QStringLiteral("stop"));
    record.insert(QStringLiteral("code"), code);
    emitRecord(std::move(record));
}

void RunAudit::stop(const QString& fixedCode)
{
    addStop(fixedCode, true);
}

int RunAudit::faultCount() const noexcept
{
    return options_.faults ? std::max(options_.faults->count(), externalFaults_) : externalFaults_;
}

/// Brings the audit up to date with the mailbox SYNCHRONOUSLY (owner thread, no event loop): idempotent per fault count.
void RunAudit::absorbFaults()
{
    if (!options_.faults) return;
    const int seen = options_.faults->count();
    if (seen <= externalFaults_) return;
    externalFaults_ = seen;
    if (std::find(stopCodes_.begin(), stopCodes_.end(), QStringLiteral("qt.warning")) == stopCodes_.end()) addStop(QStringLiteral("qt.warning"), false);
}

void RunAudit::handleExternalFault()
{
    absorbFaults();   // after finalize() addStop still updates the in-memory result, but emitRecord writes nothing
}

int RunAudit::diagnosticCount() const noexcept
{
    return options_.faults ? std::max(options_.faults->diagnosticCount(), collectedDiagnostics_) : collectedDiagnostics_;
}

/// Brings the diagnostics up to date SYNCHRONOUSLY (owner thread, no event loop). The ONE record is written at the first collection and only while
/// run-end does not exist; a writer failure there is the ordinary writer.failure (lock, exit 12). A diagnostic never locks and never adds a stop.
void RunAudit::absorbDiagnostics()
{
    if (!options_.faults) return;
    const int seen = options_.faults->diagnosticCount();
    if (seen <= collectedDiagnostics_) return;
    collectedDiagnostics_ = seen;
    if (diagnosticRecorded_ || closed_) return;   // after run-end only the in-memory counters move
    diagnosticRecorded_ = true;
    QJsonObject record = counters();
    record.insert(QStringLiteral("kind"), QStringLiteral("diagnostic"));
    record.insert(QStringLiteral("code"), QStringLiteral("qt.clipboard_retry"));
    emitRecord(std::move(record));
}

void RunAudit::handleExternalDiagnostic()
{
    absorbDiagnostics();
}

bool RunAudit::inputMustBeLocked() const noexcept
{
    return locked_ || writerFailed_ || faultCount() > 0;
}

void RunAudit::noteAccepted(quint64 id, bool fromIntent, const QString& providerId)
{
    const bool inserted = accepted_.insert(id).second;
    if (!inserted) return;
    if (fromIntent) {
        QJsonObject record = counters();
        record.insert(QStringLiteral("kind"), QStringLiteral("intent"));
        record.insert(QStringLiteral("requestId"), QString::number(id));
        record.insert(QStringLiteral("providerId"), providerId);
        emitRecord(std::move(record));
    }
    if (static_cast<int>(accepted_.size()) >= options_.limit) lockOnly(QStringLiteral("limit"));
    if (static_cast<int>(accepted_.size()) > options_.limit) addStop(QStringLiteral("accepted.over_limit"), true);
}

void RunAudit::onStateChanged()
{
    try {
        if (!controller_) return;
        const QString checking = controller_->checkingProviderId();
        if (checking.isEmpty()) return;
        const QVariantMap view = controller_->viewFor(checking);
        quint64 id = 0;
        if (view.value(QStringLiteral("state")).toString() != QLatin1String("checking") || !parseDecimalId(view.value(QStringLiteral("requestId")).toString(), &id)) {
            addStop(QStringLiteral("id.invalid"), true);
            return;
        }
        noteAccepted(id, true, checking);
    } catch (...) {
        // never out of a Qt slot: an unexpected exception is a stop, not a crash
        try {
            addStop(QStringLiteral("audit.exception"), true);
        } catch (...) {
        }
    }
}

void RunAudit::onFinished(quint64 requestId, const QString& providerId, const QString& terminal)
{
    try {
        if (requestId == 0) {
            addStop(QStringLiteral("id.invalid"), true);
            return;
        }
        noteAccepted(requestId, false, providerId);
        ++terminals_[terminal];

        bool matches = false;
        QJsonValue snapshot = QJsonValue::Null;
        if (terminal == QLatin1String("report") || terminal == QLatin1String("error")) {
            // fields of the map are taken ONLY when the map is the record of THIS event
            if (controller_) {
                const QVariantMap view = controller_->viewFor(providerId);
                if (view.value(QStringLiteral("requestId")).toString() == QString::number(requestId) && view.value(QStringLiteral("state")).toString() == terminal) {
                    matches = true;
                    snapshot = snapshotOf(view);
                }
            }
            if (!matches) addStop(QStringLiteral("snapshot.mismatch"), true);
        }
        if (terminal == QLatin1String("report")) {
            if (matches) ++reportsMatched_;
        } else {
            addStop(QStringLiteral("terminal.unexpected"), true);   // cancelled / superseded / stale / busy / error: not part of the V16 protocol
        }

        QJsonObject record = counters();
        record.insert(QStringLiteral("kind"), QStringLiteral("terminal"));
        record.insert(QStringLiteral("requestId"), QString::number(requestId));
        record.insert(QStringLiteral("providerId"), providerId);
        record.insert(QStringLiteral("terminal"), terminal);
        record.insert(QStringLiteral("snapshotMatches"), matches);
        record.insert(QStringLiteral("snapshot"), snapshot);
        emitRecord(std::move(record));
    } catch (...) {
        try {
            addStop(QStringLiteral("audit.exception"), true);
        } catch (...) {
        }
    }
}

void RunAudit::onRefused(const QString& providerId, const QString& code)
{
    try {
        ++refusals_;
        addStop(QStringLiteral("refusal"), true);   // ends the manual run: no "retry until accepted"
        QJsonObject record = counters();
        record.insert(QStringLiteral("kind"), QStringLiteral("refusal"));
        record.insert(QStringLiteral("providerId"), providerId);
        record.insert(QStringLiteral("code"), code);
        emitRecord(std::move(record));
    } catch (...) {
        try {
            addStop(QStringLiteral("audit.exception"), true);
        } catch (...) {
        }
    }
}

int RunAudit::computeExit() const
{
    if (writerFailed_) return kExitWriter;
    if (anomalies_ > 0) return kExitStop;
    if (faultCount() > 0) return kExitQtWarning;
    const bool complete = static_cast<int>(accepted_.size()) == options_.limit && reportsMatched_ == options_.limit && refusals_ == 0
        && terminalCount(QStringLiteral("report")) == options_.limit;
    return complete ? 0 : kExitIncomplete;
}

int RunAudit::exitCode() const
{
    return computeExit();   // dynamic on purpose: a failed run-end write and a Qt warning after finalize() still count
}

int RunAudit::finalize(const QString& reason)
{
    if (finalized_) return exitCode();
    finalized_ = true;   // idempotent from here on, also if a write below fails
    absorbDiagnostics(); // diagnostics so far are collected (the first one is recorded) BEFORE the stop and the one run-end
    absorbFaults();      // a fault raised on any thread so far becomes the fixed stop 'qt.warning' BEFORE the one run-end
    const int expected = computeExit();
    QJsonObject record = counters();
    record.insert(QStringLiteral("kind"), QStringLiteral("run-end"));
    record.insert(QStringLiteral("reason"), reason);
    record.insert(QStringLiteral("complete"), expected == 0);
    record.insert(QStringLiteral("exitCode"), expected);
    QJsonArray codes;
    for (const QString& code : stopCodes_) codes.push_back(code);
    record.insert(QStringLiteral("stopCodes"), codes);
    emitRecord(std::move(record));
    closed_ = true;         // nothing is written after run-end
    return computeExit();   // includes a failure of the run-end write itself
}

} // namespace v16
