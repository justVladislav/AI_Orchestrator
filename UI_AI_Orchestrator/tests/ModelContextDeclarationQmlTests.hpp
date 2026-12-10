#pragma once

// L5-1 (design section 153.3): the REAL RosterMemberRow and the REAL NewRunDialog over choices produced by the REAL RunController (a private catalog
// under the real ProviderCatalogService, a private BackendBridge on its own temporary database). The configured context settings of the chosen
// primary model are shown as plain information; nothing here presses Start or starts a Run.
// Scoped run: AIOrchestrator_QmlFrontend_tests --model-context-declaration-only (the same function as in the full run).

#include <QQmlApplicationEngine>
#include <QVariant>

void runModelContextDeclarationQmlTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors);
