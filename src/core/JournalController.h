#pragma once

// The journal of one systemd unit, read by journalctl in JSON. A selection is
// (bus, unit) and every reader carries a generation, so output of a replaced
// reader never lands in the new one. Follow keeps journalctl --follow
// running; Pause stops it and Resume loads the current tail, marking where
// records may be missing. At most 1000 records and 1 MiB per record.

#include "core/Services.h"

#include <QDateTime>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <QVector>

class QTimer;

namespace td::services {

class OperationController;
struct OperationEvent;

struct JournalRecord {
  QString message;
  QString cursor;
  qint64 timestampUsec = 0;
  int priority = 6;
  bool diagnostic = false;  // Regent's own note (a gap, a discarded record), not the unit's
};

class JournalController : public QObject {
  Q_OBJECT
public:
  enum class State { Idle, Loading, Following, Loaded, Empty, Paused, PermissionDenied, Missing, Failed };
  static constexpr int kMaxRecords = 1000;
  static constexpr int kMaxLine = 1024 * 1024;

  // operations: refresh the selected unit when one of its jobs finishes (none: never).
  explicit JournalController(QObject *parent = nullptr, OperationController *operations = nullptr);
  ~JournalController() override;
  void SetProgram(const QString &program) { program_ = program; }  // tests: a fake journalctl
  void Select(Bus bus, const QString &unit);
  void Refresh();
  void SetFollow(bool follow);
  void SetPaused(bool paused);
  void SetVisible(bool visible);
  void OperationFinished(Bus bus, const QString &unit);
  Bus SelectedBus() const { return bus_; }
  QString Unit() const { return unit_; }
  bool Reading() const { return process_ != nullptr; }
  const QVector<JournalRecord> &Records() const { return records_; }
  State CurrentState() const { return state_; }
  QString Status() const { return status_; }
  bool NewRecordsAvailable() const { return newAvailable_; }

signals:
  void Changed();

private:
  void Start();
  void Stop();
  void Read();
  void Ended(int code, QProcess::ExitStatus exit);
  void Settled();
  void SetState(State state, const QString &status);
  void AddDiagnostic(const QString &message);
  void Add(const JournalRecord &record);
  bool PermissionHint() const;
  Bus bus_ = Bus::System;
  QString unit_;
  QString program_ = QStringLiteral("journalctl");
  quint64 generation_ = 0;
  QProcess *process_ = nullptr;
  QTimer *settle_ = nullptr;  // the initial tail has had time to arrive
  QByteArray incoming_, errors_;
  QVector<JournalRecord> records_;
  QSet<QString> cursors_;
  State state_ = State::Idle;
  QString status_;
  QDateTime pausedAt_;
  bool follow_ = true;
  bool paused_ = false;
  bool visible_ = false;
  bool newAvailable_ = false;
  bool discarding_ = false;  // the rest of an oversized line is still coming
};

}  // namespace td::services
