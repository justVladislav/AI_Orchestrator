#pragma once

// L1-7b (design sections 95 rev2 and 98): the AUDIT / COUNT / EVIDENCE component of the manual V16 host.
//
// It OBSERVES a ProviderConnectionController (owner thread only) and writes one JSON line per event to an EvidenceSink; it never sends,
// cancels, selects or checks anything and it is NOT a network limiter: it sees accepted request ids, terminal kinds and refusals, never clicks,
// transport attempts, connect attempts or what the server accepted.
//
// Accepted ids (design 95.2 R1): a std::set<quint64> fed by two sources and deduplicated - (1) the C++ quint64 of every `checkFinished`
// event (every accepted request ends with exactly one terminal, an immediate spawn failure included, and that terminal arrives when
// checkingProviderId() is already empty) and (2) the id of the LIVE intent read through viewFor(checkingProviderId()) at `stateChanged`
// (strict decimal parsing in C++, never a JS number). An admission refusal has no id: it is its own record and ends the run.
//
// Lock: at accepted >= limit (4) and at every stop the host input is locked ONCE and IRREVERSIBLY through a hook; a request that already runs
// is neither cancelled nor hidden, and its report still arrives and is recorded. This is a protection against an owner's mistake observed
// AFTER the fact, not a command gate.
//
// Exit code (fixed): 0 only when exactly `limit` accepted ids ended in matching `report` terminals with no refusal, no stop, no writer
// failure and no Qt warning; otherwise 12 writer failure, 11 stop/anomaly, 13 Qt warning, 10 incomplete (closed early), in this priority.
// 0 is the completeness of THIS audit, never the Pass of the manual V16.
//
// Admission (follow-up R1): the lock hook only reaches a window that EXISTS when the lock happens. A lock (writer failure of run-start, a Qt
// warning before the audit or during the synchronous QML load) can therefore precede the window. The host asks inputMustBeLocked() BEFORE it
// creates the engine and again BEFORE it enters the event loop; it reads the live state, including a mailbox mark whose queued callback has not run
// yet. A clean start (empty audit, exit code 10) is NOT locked: the exit code is never used as an admission test.
//
// Finalization boundary (follow-up R2): finalize() synchronously accounts the mailbox on the owner thread (no event loop), writes the fixed
// stop `qt.warning` once if a fault is not yet recorded and then the ONE `run-end`, which is the LAST record of this audit; later events, stops and
// queued fault kicks write nothing (they may still change the process exit code). The host therefore finalizes AFTER the engine is destroyed.
// Teardown of the bridge happens after the audit and is only a process-level fallback (13), not part of a completed JSONL.
//
// Qt messages (L1-7k, design sections 136/137): `qtWarnings` counts STOP-CLASS messages only (every Warning/Critical/Fatal except the one below) and is
// never reduced. The ONE exact message of V16QtMessageClassifier (qt.qpa.mime, "Retrying to obtain clipboard.") is a DIAGNOSTIC: it has its own counter
// `qtDiagnostics.clipboardRetry` (0 is written explicitly), ONE `diagnostic` record (code qt.clipboard_retry) is written at the first owner-thread
// collection (its time is the collection time, not the moment Qt logged), and it never locks the input, adds a stop or changes the exit code. A complete
// audit with diagnostics > 0 is still exit 0 - the root report must say so. It is not a statement that the clipboard is healthy. After run-end a late
// diagnostic only changes the in-memory counters; nothing is written and no exit code is raised from it.

#include <ai/ui/ProviderConnectionController.hpp>

#include <QByteArray>
#include <QDateTime>
#include <QFile>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>

namespace v16 {

class RunAudit;

/// Where the lines go. append() writes AND flushes one complete line; false (or an exception) is a writer failure.
class EvidenceSink {
public:
    virtual ~EvidenceSink() = default;
    virtual bool append(const QByteArray& line) = 0;
};

/// A file that is created EXCLUSIVELY (never overwritten) and flushed after every line.
class FileEvidenceSink final : public EvidenceSink {
public:
    /// false + a fixed code when the file cannot be created (it exists, no permission, ...).
    [[nodiscard]] static std::unique_ptr<FileEvidenceSink> create(const QString& path, QString* errorCode);
    bool append(const QByteArray& line) override;

private:
    FileEvidenceSink() = default;
    QFile file_;
};

/// A thread-safe mark for "a Qt/QML warning happened" (any thread may raise it). It carries NO text. When an audit is bound, the owner
/// thread is told through the application's event queue; a late raise after the audit is gone only counts. The audit also reads count()
/// directly (finalize, inputMustBeLocked), so it never depends on the queued callback having run.
class FaultMailbox {
public:
    /// A STOP-CLASS message (count()). Any thread.
    void raise() noexcept;
    /// A host-local DIAGNOSTIC (diagnosticCount()): independent counter, never a stop. Any thread.
    void raiseDiagnostic() noexcept;
    [[nodiscard]] int count() const noexcept { return count_.load(); }
    [[nodiscard]] int diagnosticCount() const noexcept { return diagnostics_.load(); }

private:
    friend class RunAudit;
    struct Link {
        RunAudit* audit = nullptr;   // touched ONLY on the owner thread
    };
    void bind(std::shared_ptr<Link> link);
    void unbind();
    void notifyOwner(bool diagnostic) noexcept;

    std::atomic<int> count_ {0};
    std::atomic<int> diagnostics_ {0};
    std::mutex mutex_;
    std::shared_ptr<Link> link_;
};

/// Installs a Qt message handler that (1) classifies each message BEFORE counting (V16QtMessageClassifier): the one exact clipboard retry raises the
/// diagnostic counter, every other warning/critical/fatal message raises the stop-class mailbox (from any thread, without copying text),
/// (2) ECHOES every message to stderr explicitly (formatted with qFormatLogMessage, flushed) - the previous/default Qt handler is NOT relied on
/// for stderr: on Windows it may write to the debugger instead - and (3) forwards EVERY message to the previous handler, outside any lock.
/// A previous handler that also writes to stderr makes a line appear twice; exactly-once is not promised. Restores the previous handler on
/// destruction, also when an exception unwinds. At most one guard is active at a time.
class QtMessageFaultGuard {
public:
    explicit QtMessageFaultGuard(std::shared_ptr<FaultMailbox> mailbox);
    ~QtMessageFaultGuard();
    QtMessageFaultGuard(const QtMessageFaultGuard&) = delete;
    QtMessageFaultGuard& operator=(const QtMessageFaultGuard&) = delete;
};

struct AuditOptions {
    QString runId;
    QString profileRoot;
    int limit = 4;                                  // accepted ids at which the input is locked
    std::function<QDateTime()> clock;               // empty: QDateTime::currentDateTimeUtc
    std::function<void()> lockHook;                 // called ONCE on the first lock, on the owner thread; may be empty
    std::shared_ptr<FaultMailbox> faults;           // may be empty
};

class RunAudit final : public QObject {
    Q_OBJECT

public:
    /// `controller` and `sink` must outlive their use; the audit tolerates the CONTROLLER being destroyed first (its connections end and the
    /// pointer is a QPointer). The sink must outlive the audit.
    RunAudit(::ProviderConnectionController& controller, EvidenceSink& sink, AuditOptions options, QObject* parent = nullptr);
    ~RunAudit() override;

    [[nodiscard]] bool locked() const noexcept { return locked_; }
    [[nodiscard]] QString lockReason() const { return lockReason_; }
    [[nodiscard]] int acceptedCount() const noexcept { return static_cast<int>(accepted_.size()); }
    [[nodiscard]] int reportsMatched() const noexcept { return reportsMatched_; }
    [[nodiscard]] int refusalCount() const noexcept { return refusals_; }
    [[nodiscard]] QStringList stopCodes() const { return stopCodes_; }
    [[nodiscard]] bool writerFailed() const noexcept { return writerFailed_; }
    [[nodiscard]] bool finalized() const noexcept { return finalized_; }
    [[nodiscard]] int terminalCount(const QString& kind) const;

    /// A fixed stop from the host (engine failure, no window, storage unavailable, ...). Locks, records once per code.
    void stop(const QString& fixedCode);

    /// Writes `run-end` (idempotent: later calls return the first result) and returns the exit code computed NOW.
    int finalize(const QString& reason);

    /// The exit code as of this moment: includes a writer failure of run-end itself and Qt warnings raised after finalize().
    [[nodiscard]] int exitCode() const;

    /// Called on the OWNER thread (through the mailbox). Idempotent per fault count; after finalize() it writes nothing.
    void handleExternalFault();

    /// Called on the OWNER thread (through the mailbox). Idempotent per diagnostic count; writes the first `diagnostic` record unless run-end exists.
    void handleExternalDiagnostic();

    /// The diagnostics as of now (the mailbox counter or what this audit has collected, whichever is larger). Never part of a lock or an exit code.
    [[nodiscard]] int diagnosticCount() const noexcept;

    /// true when the host input must not be admitted (or must be locked now): a logical lock exists (stop, writer failure, limit) OR the mailbox
    /// holds a fault whose queued callback has not run yet. Reads live state, processes no events. Never derived from exitCode().
    [[nodiscard]] bool inputMustBeLocked() const noexcept;

private slots:
    void onFinished(quint64 requestId, const QString& providerId, const QString& terminal);
    void onRefused(const QString& providerId, const QString& code);
    void onStateChanged();

private:
    void absorbFaults();
    void absorbDiagnostics();
    void noteAccepted(quint64 id, bool fromIntent, const QString& providerId);
    void addStop(const QString& code, bool anomaly);
    void lockOnly(const QString& reason);
    void emitRecord(QJsonObject record);
    [[nodiscard]] QJsonObject counters() const;
    [[nodiscard]] int faultCount() const noexcept;
    [[nodiscard]] int computeExit() const;

    QPointer<::ProviderConnectionController> controller_;
    EvidenceSink& sink_;
    AuditOptions options_;
    std::shared_ptr<FaultMailbox::Link> link_;

    std::set<quint64> accepted_;
    std::map<QString, int> terminals_;
    int reportsMatched_ = 0;
    int refusals_ = 0;
    int anomalies_ = 0;
    int externalFaults_ = 0;
    int collectedDiagnostics_ = 0;
    bool diagnosticRecorded_ = false;   // the ONE diagnostic record was attempted
    bool locked_ = false;
    QString lockReason_;
    QStringList stopCodes_;
    bool writerFailed_ = false;
    bool finalized_ = false;
    bool closed_ = false;   // run-end has been attempted: nothing is written after it
    quint64 seq_ = 0;
};

} // namespace v16
