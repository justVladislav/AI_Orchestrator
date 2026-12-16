#pragma once

// P2-2 (design section 169.5): the REAL LocalRequestLimitPanel inside the REAL ProviderDetailsPanel and ProvidersPage.
// Scoped run: AIOrchestrator_QmlFrontend_tests --local-request-limits-only (the same function as in the full run).

#include <QQmlApplicationEngine>
#include <QVariant>

void runLocalRequestLimitQmlTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors);
