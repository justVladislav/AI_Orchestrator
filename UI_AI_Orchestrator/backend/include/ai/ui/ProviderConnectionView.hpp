#pragma once

#include <ai/application/providers/ConnectionCheckCoordinator.hpp>
#include <ai/application/providers/ModelDiscoveryView.hpp>

#include <QString>
#include <QVariantMap>

#include <cstdint>
#include <string>

// L1-5c: the Application's safe outcome view (ConnectionOutcomeView) as a QML map, and the tokens of the terminal signals. Pure: no
// QObject, no I/O, no state, no second sanitiser or error classification - every string already comes from ModelDiscoveryView
// (display strings are sanitised there, error codes are from the closed set there).
//
// Every key is ALWAYS present; an absent value is an explicit empty string / false / 0:
//   state                 "not_checked" | "checking" | "cancelling" | "report" | "error" | "stale" | "busy" | "cancelled"
//   requestId             exact DECIMAL STRING of the accepted request this record belongs to ("0": none) - never a JS number
//   refusal               {present, code, retryable}: the last admission refusal of this provider (independent of `state`)
//   errorCode, errorText  closed code + its fixed sentence; both "" unless state == "error"
//   reachability, verdict, transportCause, hasTransportCause, httpStatus, safeMessage, listPublished,
//   completenessKind, completenessReason, modelCount
//   models                [{display, ownedBy, hasOwnedBy}] - SANITISED display text only; the exact id bytes (rawModelIds) are NEVER here
//   checkedUrl, hasCheckedUrl, redirectOrigin, hasRedirectOrigin   sanitised display text
//   requestsSubmitted, elapsedMs
// In every state other than "report" and "error" the report fields are empty: no old list, no old error text is shown as current.
namespace ai::ui::provider_connection {

[[nodiscard]] QVariantMap outcomeMap(const ai::application::ConnectionOutcomeView& view);

/// "report" | "error" | "stale" | "busy" | "cancelled" | "superseded"
[[nodiscard]] QString terminalToken(ai::application::ConnectionCheckCoordinator::TerminalKind kind);

/// Exact decimal text of a request id.
[[nodiscard]] QString requestIdText(std::uint64_t id);

/// UTF-8 bytes of a backend string as a QString (never through the ANSI code page).
[[nodiscard]] QString text(const std::string& utf8);

} // namespace ai::ui::provider_connection
