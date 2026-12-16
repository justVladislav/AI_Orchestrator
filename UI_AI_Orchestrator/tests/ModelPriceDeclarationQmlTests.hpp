#pragma once

// L2-2 (design section 131.3): the REAL ProvidersPage, ModelPricingDialog and ProviderDetailsPanel over a REAL ProviderCatalogController
// (a private BackendBridge on its own temporary database for the normal path, a private counting repository for the failure traces).
// Scoped run: AIOrchestrator_QmlFrontend_tests --model-price-declaration-only (the same function as in the full run).

#include <QQmlApplicationEngine>
#include <QVariant>

void runModelPriceDeclarationQmlTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors);
