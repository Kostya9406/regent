#pragma once

#include "core/Snapshot.h"

namespace td::pressure {
bool ParseSomeAvg10(const QString &text, double *value, QString *error);
void Update(const QString &path, const QDateTime &now, PressureReading *reading);
QString Display(const PressureReading &reading, const QDateTime &now, double intervalSec, bool paused);
}
