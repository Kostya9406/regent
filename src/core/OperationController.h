#pragma once

// Start/Stop/Restart of a systemd unit, followed to the job's real result.
// One controller is shared by every page: an operation on the same bus and
// unit cannot start twice, and Finished reaches every view once.
//
// Results: done (the only success), failed, dependency, timeout, canceled,
// skipped (systemd's own job results); refused (polkit or D-Bus said no),
// error (the call failed); unknown (no answer in time, or systemd went away:
// the job may still have run).

#include "core/Services.h"

#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QHash>
#include <QObject>
#include <QQueue>
#include <functional>
#include <memory>

namespace td::services {

struct OperationEvent {
  enum class Stage { Sending, Running, Finished } stage = Stage::Sending;
  quint64 id = 0;
  Bus bus = Bus::System;
  QString unit;
  QString action;
  QString result;  // set when Finished; see above
  QString error;
  QString jobPath;
  bool success = false;
};
using OperationCallback = std::function<void(const OperationEvent &)>;

class OperationController;
class JobSink : public QObject {
  Q_OBJECT
public:
  JobSink(OperationController *owner, Bus bus);
public slots:
  void JobRemoved(uint id, const QDBusObjectPath &path, const QString &unit, const QString &result);
private:
  OperationController *owner_;
  Bus bus_;
};

class OperationController : public QObject {
  Q_OBJECT
public:
  struct Options {
    std::function<QDBusConnection(Bus)> connection;  // default: the system and session buses
    int methodTimeoutMs = 120000;  // for systemd to accept the job (polkit may be asking)
    int jobTimeoutMs = 120000;     // for the accepted job to finish
  };
  explicit OperationController(QObject *parent = nullptr);
  OperationController(Options options, QObject *parent = nullptr);
  ~OperationController() override;
  static OperationController *Instance();
  // Returns the operation's id, or 0 when refused at once (the callback then
  // gets a Finished event without an id).
  quint64 Start(Bus bus, const QString &unit, const QString &action, OperationCallback callback);
  bool Active(Bus bus, const QString &unit) const;
  void Removed(Bus bus, const QString &path, const QString &unit, const QString &result);

signals:
  // Once per Start, also when it was refused at once (then id is 0).
  void Finished(const td::services::OperationEvent &event);

private:
  struct Pending;
  struct BusState;
  void Send(quint64 id);
  void Subscribed(Bus bus, const QString &error);
  void Finish(quint64 id, const QString &result, const QString &error = {});
  void OwnerGone(Bus bus, const QString &why);
  QString UnitKey(Bus bus, const QString &unit) const;
  QString JobKey(Bus bus, const QString &path) const;
  BusState &State(Bus bus);
  Options options_;
  quint64 nextId_ = 0;
  QHash<quint64, std::shared_ptr<Pending>> pending_;
  QHash<QString, quint64> byUnit_;  // bus + unit name as asked: one operation at a time
  QHash<QString, quint64> byJob_;   // bus + job path: how JobRemoved finds its operation
  std::unique_ptr<BusState> buses_[2];
};

}  // namespace td::services

Q_DECLARE_METATYPE(td::services::OperationEvent)
