#include "core/OperationController.h"

#include <QCoreApplication>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QTimer>

namespace td::services {

namespace {
const QString kSystemd = QStringLiteral("org.freedesktop.systemd1");
const QString kPath = QStringLiteral("/org/freedesktop/systemd1");
const QString kManager = QStringLiteral("org.freedesktop.systemd1.Manager");

QDBusMessage Manager(const QString &method) {
  return QDBusMessage::createMethodCall(kSystemd, kPath, kManager, method);
}
int Index(Bus bus) { return bus == Bus::System ? 0 : 1; }

// A D-Bus error, sorted into what it means for the job: never sent, said no, or no idea.
QString ResultOf(const QDBusError &error) {
  switch (error.type()) {
    case QDBusError::AccessDenied:
      return "refused";
    case QDBusError::NoReply:
    case QDBusError::Timeout:
    case QDBusError::TimedOut:
    case QDBusError::Disconnected:
      return "unknown";
    default:
      return error.name() == "org.freedesktop.DBus.Error.InteractiveAuthorizationRequired" ||
                     error.name().startsWith("org.freedesktop.PolicyKit1.")
                 ? "refused" : "error";
  }
}
}  // namespace

struct OperationController::Pending {
  OperationEvent event;
  OperationCallback callback;
  QTimer *timer = nullptr;
};

struct OperationController::BusState {
  enum class Subscription { None, Asking, Ready } subscription = Subscription::None;
  QVector<quint64> waiting;           // operations waiting for Subscribe to answer
  QHash<QString, QString> early;      // job path -> result, removed before StartUnit answered
  QQueue<QString> earlyOrder;         // oldest first, to bound `early`
  int sending = 0;                    // operations whose method has not answered yet
  quint64 asked = 0;                  // which Subscribe call is the current one
  QDBusConnection connection{QString()};
};

JobSink::JobSink(OperationController *owner, Bus bus) : QObject(owner), owner_(owner), bus_(bus) {}
void JobSink::JobRemoved(uint, const QDBusObjectPath &path, const QString &unit, const QString &result) {
  owner_->Removed(bus_, path.path(), unit, result);
}

OperationController::OperationController(QObject *parent) : OperationController(Options{}, parent) {}

OperationController::OperationController(Options options, QObject *parent)
    : QObject(parent), options_(std::move(options)) {
  qRegisterMetaType<OperationEvent>();
  if (!options_.connection)
    options_.connection = [](Bus bus) {
      return bus == Bus::System ? QDBusConnection::systemBus() : QDBusConnection::sessionBus();
    };
  for (Bus bus : {Bus::System, Bus::User}) {
    auto &state = buses_[Index(bus)] = std::make_unique<BusState>();
    state->connection = options_.connection(bus);
    if (!state->connection.isConnected()) continue;
    auto *sink = new JobSink(this, bus);
    state->connection.connect(kSystemd, kPath, kManager, "JobRemoved", sink,
                              SLOT(JobRemoved(uint,QDBusObjectPath,QString,QString)));
    // A new owner (systemd re-executed, or the user manager restarted) has
    // forgotten our subscription and every job we were waiting for.
    auto *watcher = new QDBusServiceWatcher(kSystemd, state->connection,
                                            QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this, bus](const QString &, const QString &oldOwner, const QString &) {
              if (!oldOwner.isEmpty()) OwnerGone(bus, tr("systemd went away while the operation was active; its outcome is unknown."));
            });
  }
}

OperationController::~OperationController() = default;

OperationController *OperationController::Instance() {
  static OperationController *instance = new OperationController(qApp);
  return instance;
}

OperationController::BusState &OperationController::State(Bus bus) { return *buses_[Index(bus)]; }
QString OperationController::UnitKey(Bus bus, const QString &unit) const {
  return QString::number(Index(bus)) + '\n' + unit;
}
QString OperationController::JobKey(Bus bus, const QString &path) const {
  return QString::number(Index(bus)) + '\n' + path;
}
bool OperationController::Active(Bus bus, const QString &unit) const {
  return byUnit_.contains(UnitKey(bus, unit));
}

quint64 OperationController::Start(Bus bus, const QString &unit, const QString &action, OperationCallback callback) {
  OperationEvent event;
  event.bus = bus;
  event.unit = unit;
  event.action = action;
  auto refuse = [&](const QString &error) {
    event.stage = OperationEvent::Stage::Finished;
    event.result = "error";
    event.error = error;
    if (callback) callback(event);
    emit Finished(event);
    return quint64(0);
  };
  if (action != "StartUnit" && action != "StopUnit" && action != "RestartUnit")
    return refuse(tr("Unsupported systemd action."));
  if (unit.isEmpty()) return refuse(tr("No unit was given."));
  if (Active(bus, unit)) return refuse(tr("An operation on %1 is already running.").arg(unit));
  BusState &state = State(bus);
  if (!state.connection.isConnected())
    return refuse(tr("Cannot reach the %1 bus: %2")
                      .arg(bus == Bus::System ? tr("system") : tr("user"), state.connection.lastError().message()));

  const quint64 id = event.id = ++nextId_;
  auto pending = std::make_shared<Pending>();
  pending->event = event;
  pending->callback = std::move(callback);
  pending->timer = new QTimer(this);
  pending->timer->setSingleShot(true);
  connect(pending->timer, &QTimer::timeout, this, [this, id] {
    Finish(id, "unknown", tr("Timed out waiting for systemd; the job's outcome is unknown."));
  });
  pending_.insert(id, pending);
  byUnit_.insert(UnitKey(bus, unit), id);
  ++state.sending;
  if (pending->callback) pending->callback(pending->event);
  if (!pending_.contains(id)) return id;  // the callback cancelled us somehow

  // JobRemoved is only broadcast to subscribers; subscribe once per bus.
  switch (state.subscription) {
    case BusState::Subscription::Ready:
      Send(id);
      break;
    case BusState::Subscription::Asking:
      state.waiting << id;
      break;
    case BusState::Subscription::None: {
      state.subscription = BusState::Subscription::Asking;
      state.waiting << id;
      const quint64 asked = ++state.asked;
      auto *watch = new QDBusPendingCallWatcher(
          state.connection.asyncCall(Manager("Subscribe"), options_.methodTimeoutMs), this);
      connect(watch, &QDBusPendingCallWatcher::finished, this, [this, bus, watch, asked] {
        watch->deleteLater();
        // The owner changed meanwhile: a later Subscribe went to the new one.
        if (State(bus).subscription != BusState::Subscription::Asking || State(bus).asked != asked) return;
        const QDBusError error = watch->error();
        // Another part of this process may share the connection and have subscribed already.
        Subscribed(bus, !watch->isError() || error.name() == "org.freedesktop.systemd1.AlreadySubscribed"
                            ? QString() : error.message());
      });
      break;
    }
  }
  return id;
}

void OperationController::Subscribed(Bus bus, const QString &error) {
  BusState &state = State(bus);
  const QVector<quint64> waiting = std::exchange(state.waiting, {});
  state.subscription = error.isEmpty() ? BusState::Subscription::Ready : BusState::Subscription::None;
  for (quint64 id : waiting) {
    if (!pending_.contains(id)) continue;
    if (error.isEmpty()) Send(id);
    else Finish(id, "error", tr("Cannot subscribe to systemd jobs: %1").arg(error));
  }
}

void OperationController::Send(quint64 id) {
  auto pending = pending_.value(id);
  if (!pending) return;
  const Bus bus = pending->event.bus;
  QDBusMessage method = Manager(pending->event.action);
  method << pending->event.unit << QStringLiteral("replace");
  method.setInteractiveAuthorizationAllowed(true);  // polkit may ask for a password
  pending->timer->start(options_.methodTimeoutMs + 1000);  // the call's own timeout answers first
  auto *watch = new QDBusPendingCallWatcher(State(bus).connection.asyncCall(method, options_.methodTimeoutMs), this);
  connect(watch, &QDBusPendingCallWatcher::finished, this, [this, id, bus, watch] {
    watch->deleteLater();
    auto pending = pending_.value(id);
    if (!pending || pending->event.stage != OperationEvent::Stage::Sending) return;  // finished or replaced
    QDBusPendingReply<QDBusObjectPath> reply = *watch;
    if (reply.isError()) {
      Finish(id, ResultOf(reply.error()), reply.error().message());
      return;
    }
    BusState &state = State(bus);
    --state.sending;
    const QString path = reply.value().path();
    pending->event.jobPath = path;
    pending->event.stage = OperationEvent::Stage::Running;
    // The job may already be gone: JobRemoved can arrive before this reply.
    if (state.early.contains(path)) {
      const QString result = state.early.take(path);
      state.earlyOrder.removeOne(path);
      Finish(id, result);
      return;
    }
    byJob_.insert(JobKey(bus, path), id);
    pending->timer->start(options_.jobTimeoutMs);
    if (pending->callback) pending->callback(pending->event);
  });
}

void OperationController::Removed(Bus bus, const QString &path, const QString &, const QString &result) {
  // Matched by job path, not unit: JobRemoved names the primary unit, which
  // differs from what the user asked for when that was an alias.
  if (const quint64 id = byJob_.value(JobKey(bus, path))) {
    Finish(id, result);
    return;
  }
  BusState &state = State(bus);
  if (state.sending <= 0) return;  // nobody is waiting for a job path: not ours
  if (state.early.contains(path)) return;
  while (state.earlyOrder.size() >= 256) state.early.remove(state.earlyOrder.dequeue());
  state.early.insert(path, result);
  state.earlyOrder.enqueue(path);
}

void OperationController::Finish(quint64 id, const QString &result, const QString &error) {
  auto pending = pending_.take(id);
  if (!pending) return;
  OperationEvent &event = pending->event;
  if (event.stage == OperationEvent::Stage::Sending) --State(event.bus).sending;
  byUnit_.remove(UnitKey(event.bus, event.unit));
  if (!event.jobPath.isEmpty()) byJob_.remove(JobKey(event.bus, event.jobPath));
  pending->timer->stop();
  pending->timer->deleteLater();
  event.stage = OperationEvent::Stage::Finished;
  event.result = result;
  event.success = result == "done" && error.isEmpty();
  event.error = !error.isEmpty() || event.success ? error : tr("The systemd job finished with result “%1”.").arg(result);
  if (pending->callback) pending->callback(event);
  emit Finished(event);
}

void OperationController::OwnerGone(Bus bus, const QString &why) {
  BusState &state = State(bus);
  state.subscription = BusState::Subscription::None;
  ++state.asked;
  state.waiting.clear();
  state.early.clear();
  state.earlyOrder.clear();
  QVector<quint64> ids;
  for (auto it = pending_.cbegin(); it != pending_.cend(); ++it)
    if (it.value()->event.bus == bus) ids << it.key();
  std::sort(ids.begin(), ids.end());
  for (quint64 id : ids) Finish(id, "unknown", why);
}

}  // namespace td::services
