#include "core/JournalController.h"

#include "core/OperationController.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>

namespace td::services {

namespace {
// journalctl's own note when the user may read only part of the journal.
bool LooksLikePermission(const QByteArray &errors) {
  return errors.contains("insufficient permissions") || errors.contains("not seeing messages from other users") ||
         errors.contains("Permission denied") || errors.contains("No journal files were opened");
}
QString FirstLine(const QByteArray &bytes) {
  const QString text = QString::fromUtf8(bytes).trimmed();
  const QString line = text.section('\n', 0, 0).trimmed();
  return line.size() > 300 ? line.left(299) + QStringLiteral("…") : line;
}
}  // namespace

JournalController::JournalController(QObject *parent, OperationController *operations) : QObject(parent) {
  settle_ = new QTimer(this);
  settle_->setSingleShot(true);
  settle_->setInterval(1500);
  connect(settle_, &QTimer::timeout, this, [this] { Settled(); });
  // Once per finished job, whichever page started it.
  if (operations)
    connect(operations, &OperationController::Finished, this, [this](const OperationEvent &event) {
      if (event.id) OperationFinished(event.bus, event.unit);
    });
}

// Readers are killed and never waited for: a journalctl stuck in disk I/O
// may take a while to die, so each one is let go and deletes itself when it
// exits (not as our child, whose destructor would wait for it).
JournalController::~JournalController() {
  Stop();
  for (QProcess *p : findChildren<QProcess *>(Qt::FindDirectChildrenOnly)) {
    p->disconnect(this);
    if (p->state() == QProcess::NotRunning) continue;  // deleted with us
    p->kill();
    p->setParent(nullptr);
    connect(p, &QProcess::finished, p, &QObject::deleteLater);
  }
}

void JournalController::SetState(State state, const QString &status) {
  state_ = state;
  status_ = status;
}

void JournalController::Select(Bus bus, const QString &unit) {
  if (bus == bus_ && unit == unit_) return;
  Stop();
  bus_ = bus;
  unit_ = unit;
  records_.clear();
  cursors_.clear();
  newAvailable_ = false;
  if (unit_.isEmpty()) SetState(State::Idle, {});
  else if (paused_) {
    newAvailable_ = true;
    SetState(State::Paused, tr("Paused. Resume to load the journal of %1.").arg(unit_));
  } else if (visible_) Start();
  else SetState(State::Idle, {});
  emit Changed();
}

void JournalController::SetFollow(bool follow) {
  if (follow_ == follow) return;
  follow_ = follow;
  if (visible_ && !paused_ && !unit_.isEmpty()) Start();
}

void JournalController::SetPaused(bool paused) {
  if (paused_ == paused) return;
  paused_ = paused;
  if (paused_) {
    Stop();
    pausedAt_ = QDateTime::currentDateTime();
    SetState(State::Paused, tr("Paused at %1. New records are not read meanwhile.").arg(pausedAt_.toString("HH:mm:ss")));
  } else {
    // The tail read on resume holds the last 80 records; anything older that
    // arrived while paused is not shown. Say so where it happened.
    if (!records_.isEmpty() && pausedAt_.isValid())
      AddDiagnostic(tr("Paused from %1 to %2: records written meanwhile may be missing above.")
                        .arg(pausedAt_.toString("HH:mm:ss"), QDateTime::currentDateTime().toString("HH:mm:ss")));
    newAvailable_ = false;
    if (visible_ && !unit_.isEmpty()) {
      Start();
      return;  // Start announces the change
    }
    SetState(State::Idle, {});
  }
  emit Changed();
}

void JournalController::SetVisible(bool visible) {
  if (visible_ == visible) return;
  visible_ = visible;
  if (!visible_) {
    if (process_) {
      Stop();
      SetState(State::Idle, {});
    }
  } else if (!paused_ && !unit_.isEmpty() && (follow_ || newAvailable_ || state_ == State::Idle)) {
    newAvailable_ = false;
    Start();
  }
}

void JournalController::OperationFinished(Bus bus, const QString &unit) {
  if (bus != bus_ || unit != unit_) return;
  if (paused_) {
    newAvailable_ = true;
    SetState(State::Paused, tr("Paused. %1 changed: resume to load its new records.").arg(unit_));
    emit Changed();
  } else if (!visible_) {
    newAvailable_ = true;  // read when the pane shows again
  } else if (!follow_ || !process_) {
    Start();  // a follower already streams the job's records
  }
}

void JournalController::Refresh() {
  if (unit_.isEmpty()) return;
  if (paused_) {
    newAvailable_ = true;
    SetState(State::Paused, tr("Paused. Resume to refresh the journal."));
    emit Changed();
  } else if (visible_) Start();
}

void JournalController::Stop() {
  ++generation_;
  incoming_.clear();
  errors_.clear();
  discarding_ = false;
  settle_->stop();
  if (!process_) return;
  QProcess *old = process_;
  process_ = nullptr;
  old->disconnect(this);
  old->kill();
  // Reaped by QProcess once it exits; delete only then, never blocking here.
  connect(old, &QProcess::finished, old, &QObject::deleteLater);
  if (old->state() == QProcess::NotRunning) old->deleteLater();
}

void JournalController::Start() {
  Stop();
  if (unit_.isEmpty()) return;
  const quint64 generation = generation_;
  QProcess *process = process_ = new QProcess(this);
  QStringList args;
  if (bus_ == Bus::User) args << "--user";
  // --all: without it journalctl replaces any field over 4 KiB with null.
  args << "--unit" << unit_ << "--lines" << "80" << "--no-pager" << "--all"
       << "--output" << "json"
       << "--output-fields" << "MESSAGE,PRIORITY,__REALTIME_TIMESTAMP,__CURSOR";
  if (follow_) args << "--follow";
  SetState(State::Loading, tr("Loading the journal of %1…").arg(unit_));
  emit Changed();
  connect(process, &QProcess::readyReadStandardOutput, this, [this, generation] {
    if (generation == generation_) Read();
  });
  connect(process, &QProcess::readyReadStandardError, this, [this, process, generation] {
    if (generation != generation_) return;
    const QByteArray more = process->readAllStandardError();
    if (errors_.size() < 8192) errors_ += more.left(8192 - errors_.size());
  });
  connect(process, &QProcess::errorOccurred, this, [this, process, generation](QProcess::ProcessError error) {
    if (generation != generation_ || error != QProcess::FailedToStart) return;
    process_ = nullptr;
    settle_->stop();
    process->deleteLater();
    SetState(State::Missing, tr("Cannot run journalctl: %1. Install systemd's journalctl to read service logs.")
                                 .arg(process->errorString()));
    emit Changed();
  });
  connect(process, &QProcess::finished, this, [this, generation](int code, QProcess::ExitStatus exit) {
    if (generation == generation_) Ended(code, exit);
  });
  process->start(program_, args);
  settle_->start();
}

void JournalController::Ended(int code, QProcess::ExitStatus exit) {
  QProcess *process = process_;
  if (!process) return;
  Read();
  errors_ += process->readAllStandardError().left(qMax<qsizetype>(0, 8192 - errors_.size()));
  process_ = nullptr;
  settle_->stop();
  process->deleteLater();
  if (!incoming_.isEmpty() && !discarding_) AddDiagnostic(tr("The journal ended in the middle of a record."));
  incoming_.clear();
  if (exit != QProcess::NormalExit)
    SetState(State::Failed, tr("journalctl stopped unexpectedly."));
  else if (code != 0 && LooksLikePermission(errors_))
    SetState(State::PermissionDenied, tr("Not allowed to read this journal. Members of the systemd-journal, adm or "
                                         "wheel group can read every unit's records."));
  else if (code != 0)
    SetState(State::Failed, errors_.trimmed().isEmpty() ? tr("journalctl exited with code %1.").arg(code)
                                                        : tr("journalctl failed: %1").arg(FirstLine(errors_)));
  else if (records_.isEmpty() && LooksLikePermission(errors_))
    SetState(State::PermissionDenied, tr("No records you may read. Members of the systemd-journal, adm or wheel "
                                         "group can read every unit's records."));
  else if (records_.isEmpty())
    SetState(State::Empty, tr("No journal entries for %1.").arg(unit_));
  else if (follow_)
    SetState(State::Loaded, tr("journalctl stopped following · %1 records").arg(records_.size()));
  else
    SetState(State::Loaded, tr("%1 records · not following").arg(records_.size()));
  emit Changed();
}

// The initial tail has had its chance: a follower with nothing to show says so.
void JournalController::Settled() {
  if (!process_ || state_ != State::Loading) return;
  const bool partial = LooksLikePermission(errors_);
  if (records_.isEmpty())
    SetState(partial ? State::PermissionDenied : State::Following,
             partial ? tr("No records you may read yet. Members of the systemd-journal, adm or wheel group can read "
                          "every unit's records.")
                     : tr("No entries yet · following %1").arg(unit_));
  else
    SetState(State::Following, tr("Following %1 · %2 records").arg(unit_).arg(records_.size()));
  emit Changed();
}

void JournalController::Add(const JournalRecord &record) {
  if (!record.cursor.isEmpty()) {
    if (cursors_.contains(record.cursor)) return;
    cursors_.insert(record.cursor);
  }
  records_.push_back(record);
}

void JournalController::AddDiagnostic(const QString &message) {
  Add(JournalRecord{message, {}, QDateTime::currentMSecsSinceEpoch() * 1000, 3, true});
}

void JournalController::Read() {
  if (!process_) return;
  incoming_ += process_->readAllStandardOutput();
  bool changed = false;
  for (;;) {
    const qsizetype newline = incoming_.indexOf('\n');
    if (newline < 0) {
      // A record longer than the limit: drop what came so far and the rest up to its newline.
      if (incoming_.size() > kMaxLine) {
        incoming_.clear();
        if (!discarding_) AddDiagnostic(tr("A journal record over 1 MiB was left out."));
        discarding_ = true;
        changed = true;
      }
      break;
    }
    const QByteArray line = incoming_.left(newline);
    incoming_.remove(0, newline + 1);
    if (discarding_) {
      discarding_ = false;
      continue;
    }
    if (line.trimmed().isEmpty() || line.startsWith("-- ")) continue;  // "-- No entries --" and the like
    changed = true;
    if (line.size() > kMaxLine) {
      AddDiagnostic(tr("A journal record over 1 MiB was left out."));
      continue;
    }
    QJsonParseError error;
    const QJsonDocument json = QJsonDocument::fromJson(line, &error);
    if (error.error != QJsonParseError::NoError || !json.isObject()) {
      AddDiagnostic(tr("A malformed journal record was left out."));
      continue;
    }
    const QJsonObject object = json.object();
    JournalRecord record;
    const QJsonValue message = object.value("MESSAGE");
    if (message.isString()) record.message = message.toString();
    else if (message.isArray()) {  // not valid UTF-8: journalctl sends the bytes
      QByteArray bytes;
      for (const QJsonValue &b : message.toArray()) bytes += char(b.toInt());
      record.message = QString::fromUtf8(bytes);
    } else record.message = tr("(no message)");
    record.cursor = object.value("__CURSOR").toString();
    record.timestampUsec = object.value("__REALTIME_TIMESTAMP").toString().toLongLong();
    bool ok = false;
    const int priority = object.value("PRIORITY").toString().toInt(&ok);
    record.priority = ok ? qBound(0, priority, 7) : 6;
    Add(record);
  }
  if (records_.size() > kMaxRecords) {
    const qsizetype excess = records_.size() - kMaxRecords;
    for (qsizetype i = 0; i < excess; ++i)
      if (!records_[i].cursor.isEmpty()) cursors_.remove(records_[i].cursor);
    records_.remove(0, excess);
  }
  if (!changed) return;
  if (follow_) SetState(State::Following, tr("Following %1 · %2 records").arg(unit_).arg(records_.size()));
  emit Changed();
}

}  // namespace td::services
