#include "core/Pressure.h"

#include <QFile>
#include <QRegularExpression>
#include <QObject>
#include <cmath>

namespace td::pressure {

bool ParseSomeAvg10(const QString &text, double *value, QString *error) {
  static const QRegularExpression avg(R"((?:^|\s)avg10=([^\s]+))");
  for (const QString &line : text.split('\n')) {
    if (!line.startsWith("some ")) continue;
    const auto match = avg.match(line);
    if (!match.hasMatch()) break;
    bool ok = false;
    const double parsed = match.captured(1).toDouble(&ok);
    if (ok && std::isfinite(parsed) && parsed >= 0 && parsed <= 100) {
      *value = parsed;
      return true;
    }
    break;
  }
  if (error) *error = QObject::tr("Missing or malformed 'some avg10' PSI value");
  return false;
}

void Update(const QString &path, const QDateTime &now, PressureReading *reading) {
  QFile file(path);
  double value = 0;
  QString error;
  if (!file.open(QIODevice::ReadOnly)) error = file.errorString();
  else if (!ParseSomeAvg10(QString::fromUtf8(file.read(4096)), &value, &error)) {}
  else {
    reading->value = value;
    reading->state = PressureReading::State::Ok;
    reading->lastSuccess = now;
    reading->error.clear();
    return;
  }
  reading->error = error;
  reading->state = reading->lastSuccess.isValid() ? PressureReading::State::Stale
                                                  : PressureReading::State::Unavailable;
}

QString Display(const PressureReading &reading, const QDateTime &now, double intervalSec, bool paused) {
  if (paused) return QObject::tr("paused");
  if (!reading.lastSuccess.isValid()) return QObject::tr("unavailable");
  if (reading.state != PressureReading::State::Ok || !reading.Fresh(now, intervalSec))
    return QObject::tr("%1% stale since %2").arg(reading.value, 0, 'f', 1)
                                            .arg(reading.lastSuccess.toString("HH:mm:ss"));
  return QString::number(reading.value, 'f', 1) + "%";
}
}
