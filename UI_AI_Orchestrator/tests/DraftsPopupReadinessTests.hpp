#pragma once

#include <QVariant>

class QQmlApplicationEngine;
class QObject;

void runDraftsPopupReadinessTests(QQmlApplicationEngine& engine, QObject* hostWindow, const QVariant& colors);
