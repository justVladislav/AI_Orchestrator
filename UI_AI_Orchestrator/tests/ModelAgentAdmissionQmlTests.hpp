#pragma once

#include <QQmlApplicationEngine>
#include <QObject>
#include <QVariant>

// L4-h C1 (design section 100.5, groups C6-C8): real-QML scenarios of the user's permission for application-validated agent tools.
//   C6  the REAL ProvidersPage with the REAL ModelFormDialog and ModelAgentAdmissionPanel over a REAL ProviderCatalogController (a private
//       composition that is ready) and the REAL A1 service: opening, Cancel, a price edit and Save write no permission; an explicit click is
//       one grant / one revoke; an unsaved model identifier cannot be allowed; the form follows the LIVE catalog (a change underneath, an
//       unreadable catalog, another model, a vanished model); a created model has no permission panel; a composition that is not ready
//       shows its text, offers no action and refuses even the page's own method
//   C7  the REAL RosterMemberRow of New Run over choices produced by the REAL RunController (readiness true and false): the primary and the
//       fallback model show their OWN state; a changed selection or changed choices update the text; a cloud model adds nothing; a Manifest
//       roster has no fallback; choices without the fields show nothing. No Run is started and nothing reads the network
//   C8  the form at 900x760 and 800x600 with a long markup name: Save / Cancel stay reachable, the permission control can be scrolled to and
//       used, every text is plain text and fits, and no QML warning appears (the host aborts on any)
// The same function runs in the scoped mode and in the full run; nothing is weakened between them. The host window and the colours are the
// real ones of the smoke test.
void runModelAgentAdmissionQmlTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors);
