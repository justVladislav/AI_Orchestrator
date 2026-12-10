#pragma once

// L1-7k (design sections 136 and 137.2): the PURE classification of one Qt log message for the manual V16 host.
//
// Exactly ONE message is a host-local DIAGNOSTIC: QtWarningMsg + a non-null category that is exactly "qt.qpa.mime" + the WHOLE text
// "Retrying to obtain clipboard." (the intermediate retry of Qt's Windows clipboard code; the final failure has a different text and stays a stop).
// A diagnostic is counted and recorded; it does not lock the input, does not add a stop and does not change the exit code. It is NOT a statement that
// the clipboard is healthy and NOT a product-level handling of Qt errors. Every other Warning/Critical/Fatal message keeps the earlier stop class;
// Debug/Info are ordinary log lines whatever their text. No file, window, clipboard, state or logging is touched here.

#include <QString>
#include <QtGlobal>

namespace v16 {

enum class QtMessageClass {
    OrdinaryLog,               // Debug / Info: never counted, never a stop
    StopClass,                 // Warning / Critical / Fatal that is not the one diagnostic: the earlier fail-closed path
    ClipboardRetryDiagnostic   // the one exact message above
};

/// `category` is the C string of QMessageLogContext::category (may be null or empty); `message` is the raw text handed to the handler.
[[nodiscard]] QtMessageClass classifyQtMessage(QtMsgType type, const char* category, const QString& message) noexcept;

} // namespace v16
