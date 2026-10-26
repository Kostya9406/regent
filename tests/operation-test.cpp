// OperationController against a fake org.freedesktop.systemd1 on two private
// dbus-daemons (one standing in for the system bus, one for the user bus).
// Nothing here talks to the real systemd.

#include "core/OperationController.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusMessage>
#include <QProcess>
#include <QSet>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include "private-bus.h"

using namespace td::services;

class FakeSystemd : public QObject, protected QDBusContext {
  Q_OBJECT
  Q_CLASSINFO("D-Bus Interface", "org.freedesktop.systemd1.Manager")
public:
  enum class Mode { Accept, Early, Refuse, Silent, Delayed };
  Mode mode = Mode::Accept;
  QString earlyResult = "done";
  QString primary;  // JobRemoved names this unit instead of the one asked for (an alias)
  QSet<QString> subscribers;
  int subscribeCalls = 0;
  QStringList calls;
  QString lastJob;
  QList<QDBusMessage> delayed;
  QDBusConnection *bus = nullptr;

  void Complete(const QString &path, const QString &result, const QString &unit = "x.service") {
    emit JobRemoved(path.section('/', -1).toUInt(), QDBusObjectPath(path), unit, result);
  }
  void AnswerDelayed() {
    for (const QDBusMessage &m : std::exchange(delayed, {}))
      bus->send(m.createReply(QVariant::fromValue(QDBusObjectPath(NewJob()))));
  }

public slots:
  void Subscribe() {
    ++subscribeCalls;
    if (subscribers.contains(message().service())) {
      sendErrorReply("org.freedesktop.systemd1.AlreadySubscribed", "Client is already subscribed.");
      return;
    }
    subscribers.insert(message().service());
  }
  QDBusObjectPath StartUnit(const QString &unit, const QString &) { return Job("StartUnit", unit); }
  QDBusObjectPath StopUnit(const QString &unit, const QString &) { return Job("StopUnit", unit); }
  QDBusObjectPath RestartUnit(const QString &unit, const QString &) { return Job("RestartUnit", unit); }

signals:
  void JobRemoved(uint id, const QDBusObjectPath &job, const QString &unit, const QString &result);

private:
  QString NewJob() { return lastJob = QString("/org/freedesktop/systemd1/job/%1").arg(++jobs_); }
  QDBusObjectPath Job(const QString &method, const QString &unit) {
    calls << method + ' ' + unit;
    switch (mode) {
      case Mode::Refuse:
        sendErrorReply(QDBusError::AccessDenied, "Access denied by polkit");
        return {};
      case Mode::Silent:  // never answers: the method deadline must
        setDelayedReply(true);
        return {};
      case Mode::Delayed:
        setDelayedReply(true);
        delayed << message();
        return {};
      case Mode::Early: {
        // The job finishes before systemd's reply leaves: the signal is sent first.
        setDelayedReply(true);
        const QString path = NewJob();
        emit JobRemoved(jobs_, QDBusObjectPath(path), primary.isEmpty() ? unit : primary, earlyResult);
        bus->send(message().createReply(QVariant::fromValue(QDBusObjectPath(path))));
        return {};
      }
      case Mode::Accept:
        break;
    }
    return QDBusObjectPath(NewJob());
  }
  uint jobs_ = 0;
};

namespace {
struct Recorder {
  QList<OperationEvent> events;
  OperationCallback callback() { return [this](const OperationEvent &e) { events << e; }; }
  bool Finished() const { return !events.isEmpty() && events.last().stage == OperationEvent::Stage::Finished; }
  OperationEvent Last() const { return events.last(); }
};
}  // namespace

class OperationTest : public QObject {
  Q_OBJECT
  QTemporaryDir dirs_[2];
  PrivateBus buses_[2];
  QDBusConnection client_[2] = {QDBusConnection(QString()), QDBusConnection(QString())};
  QDBusConnection service_[2] = {QDBusConnection(QString()), QDBusConnection(QString())};
  FakeSystemd *fake_[2] = {};
  int round_ = 0;

  std::unique_ptr<OperationController> Controller(int methodMs = 5000, int jobMs = 5000) {
    OperationController::Options options;
    options.connection = [this](Bus bus) { return client_[bus == Bus::System ? 0 : 1]; };
    options.methodTimeoutMs = methodMs;
    options.jobTimeoutMs = jobMs;
    return std::make_unique<OperationController>(options);
  }
  FakeSystemd &Sys() { return *fake_[0]; }
  FakeSystemd &User() { return *fake_[1]; }

private slots:
  void initTestCase() {
    for (int i = 0; i < 2; ++i) {
      QVERIFY(dirs_[i].isValid());
      QVERIFY2(buses_[i].Start(dirs_[i].path()), "dbus-daemon did not start");
    }
  }

  // A fresh client connection and fake systemd per test: subscriptions start empty.
  void init() {
    ++round_;
    for (int i = 0; i < 2; ++i) {
      client_[i] = QDBusConnection::connectToBus(buses_[i].address, QString("client-%1-%2").arg(i).arg(round_));
      service_[i] = QDBusConnection::connectToBus(buses_[i].address, QString("service-%1-%2").arg(i).arg(round_));
      QVERIFY(client_[i].isConnected());
      QVERIFY(service_[i].isConnected());
      fake_[i] = new FakeSystemd;
      fake_[i]->bus = &service_[i];
      QVERIFY(service_[i].registerObject("/org/freedesktop/systemd1", fake_[i],
                                         QDBusConnection::ExportAllSlots | QDBusConnection::ExportAllSignals));
      QVERIFY(service_[i].registerService("org.freedesktop.systemd1"));
    }
  }
  void cleanup() {
    for (int i = 0; i < 2; ++i) {
      service_[i].unregisterService("org.freedesktop.systemd1");
      service_[i].unregisterObject("/org/freedesktop/systemd1");
      QDBusConnection::disconnectFromBus(service_[i].name());
      QDBusConnection::disconnectFromBus(client_[i].name());
      delete fake_[i];
      fake_[i] = nullptr;
    }
    QTest::qWait(50);
  }

  void acceptedJobStaysRunningUntilJobRemoved() {
    auto c = Controller();
    Recorder r;
    QSignalSpy finished(c.get(), &OperationController::Finished);
    QVERIFY(c->Start(Bus::System, "x.service", "RestartUnit", r.callback()));
    QCOMPARE(r.events.first().stage, OperationEvent::Stage::Sending);
    QTRY_VERIFY(!r.events.isEmpty() && r.Last().stage == OperationEvent::Stage::Running);
    QCOMPARE(r.Last().jobPath, Sys().lastJob);
    QTest::qWait(300);  // accepted but pending: no result yet
    QVERIFY(!r.Finished());
    QVERIFY(c->Active(Bus::System, "x.service"));
    Sys().Complete(Sys().lastJob, "done");
    QTRY_VERIFY(r.Finished());
    QVERIFY(r.Last().success);
    QCOMPARE(r.Last().result, QString("done"));
    QCOMPARE(finished.size(), 1);
    QVERIFY(!c->Active(Bus::System, "x.service"));
    QCOMPARE(Sys().calls, QStringList{"RestartUnit x.service"});
  }

  void eachJobResult_data() {
    QTest::addColumn<QString>("result");
    for (const char *r : {"failed", "dependency", "timeout", "canceled", "skipped"}) QTest::newRow(r) << QString(r);
  }
  void eachJobResult() {
    QFETCH(QString, result);
    auto c = Controller();
    Recorder r;
    c->Start(Bus::System, "x.service", "StartUnit", r.callback());
    QTRY_VERIFY(!r.events.isEmpty() && r.Last().stage == OperationEvent::Stage::Running);
    Sys().Complete(Sys().lastJob, result);
    QTRY_VERIFY(r.Finished());
    QVERIFY(!r.Last().success);
    QCOMPARE(r.Last().result, result);
    QVERIFY(r.Last().error.contains(result));
  }

  void earlySignalBeforeReplyIsBuffered() {
    auto c = Controller();
    Sys().mode = FakeSystemd::Mode::Early;
    Sys().earlyResult = "failed";
    Recorder r;
    c->Start(Bus::System, "x.service", "StopUnit", r.callback());
    QTRY_VERIFY(r.Finished());
    QCOMPARE(r.Last().result, QString("failed"));
    QCOMPARE(r.Last().jobPath, Sys().lastJob);
  }

  void aliasCompletesByJobPath() {
    auto c = Controller();
    Recorder r;
    c->Start(Bus::System, "display-manager.service", "RestartUnit", r.callback());
    QTRY_VERIFY(!r.events.isEmpty() && r.Last().stage == OperationEvent::Stage::Running);
    Sys().Complete(Sys().lastJob, "done", "gdm.service");
    QTRY_VERIFY(r.Finished());
    QVERIFY(r.Last().success);
    // And when the early signal names the primary unit.
    Sys().mode = FakeSystemd::Mode::Early;
    Sys().primary = "gdm.service";
    Recorder early;
    c->Start(Bus::System, "display-manager.service", "RestartUnit", early.callback());
    QTRY_VERIFY(early.Finished());
    QVERIFY(early.Last().success);
  }

  void consecutiveOperationsSubscribeOnce() {
    auto c = Controller();
    for (int i = 0; i < 3; ++i) {
      Recorder r;
      c->Start(Bus::System, "x.service", "RestartUnit", r.callback());
      QTRY_VERIFY(!r.events.isEmpty() && r.Last().stage == OperationEvent::Stage::Running);
      Sys().Complete(Sys().lastJob, "done");
      QTRY_VERIFY(r.Finished());
      QVERIFY2(r.Last().success, qPrintable(r.Last().error));
    }
    QCOMPARE(Sys().subscribeCalls, 1);
  }

  void alreadySubscribedConnectionIsFine() {
    // Two controllers on one connection: the second Subscribe is refused by systemd.
    auto first = Controller();
    auto second = Controller();
    for (auto *c : {first.get(), second.get()}) {
      Recorder r;
      c->Start(Bus::System, "x.service", "StartUnit", r.callback());
      QTRY_VERIFY(!r.events.isEmpty() && r.Last().stage == OperationEvent::Stage::Running);
      Sys().Complete(Sys().lastJob, "done");
      QTRY_VERIFY(r.Finished());
      QVERIFY2(r.Last().success, qPrintable(r.Last().error));
    }
    QCOMPARE(Sys().subscribeCalls, 2);
  }

  void sameUnitOnBothBusesAndSameJobPath() {
    auto c = Controller();
    Recorder sys, user;
    c->Start(Bus::System, "x.service", "StartUnit", sys.callback());
    c->Start(Bus::User, "x.service", "StartUnit", user.callback());
    QTRY_VERIFY(!sys.events.isEmpty() && sys.Last().stage == OperationEvent::Stage::Running);
    QTRY_VERIFY(!user.events.isEmpty() && user.Last().stage == OperationEvent::Stage::Running);
    QCOMPARE(sys.Last().jobPath, user.Last().jobPath);  // both fakes number jobs from 1
    User().Complete(User().lastJob, "failed");
    QTRY_VERIFY(user.Finished());
    QCOMPARE(user.Last().result, QString("failed"));
    QTest::qWait(200);
    QVERIFY(!sys.Finished());
    QVERIFY(c->Active(Bus::System, "x.service"));
    QVERIFY(!c->Active(Bus::User, "x.service"));
    Sys().Complete(Sys().lastJob, "done");
    QTRY_VERIFY(sys.Finished());
    QVERIFY(sys.Last().success);
  }

  void polkitRefusal() {
    auto c = Controller();
    Sys().mode = FakeSystemd::Mode::Refuse;
    Recorder r;
    c->Start(Bus::System, "x.service", "StopUnit", r.callback());
    QTRY_VERIFY(r.Finished());
    QCOMPARE(r.Last().result, QString("refused"));
    QVERIFY(r.Last().error.contains("polkit"));
    QVERIFY(!c->Active(Bus::System, "x.service"));
  }

  void ownerLossWhileRunningIsUnknownAndResubscribes() {
    auto c = Controller();
    Recorder r;
    c->Start(Bus::System, "x.service", "StartUnit", r.callback());
    QTRY_VERIFY(!r.events.isEmpty() && r.Last().stage == OperationEvent::Stage::Running);
    QVERIFY(service_[0].unregisterService("org.freedesktop.systemd1"));
    QTRY_VERIFY(r.Finished());
    QCOMPARE(r.Last().result, QString("unknown"));
    // A new systemd forgets subscriptions: the next operation subscribes again.
    Sys().subscribers.clear();
    QVERIFY(service_[0].registerService("org.freedesktop.systemd1"));
    Recorder again;
    c->Start(Bus::System, "x.service", "StartUnit", again.callback());
    QTRY_VERIFY(!again.events.isEmpty() && again.Last().stage == OperationEvent::Stage::Running);
    Sys().Complete(Sys().lastJob, "done");
    QTRY_VERIFY(again.Finished());
    QVERIFY(again.Last().success);
    QCOMPARE(Sys().subscribeCalls, 2);
  }

  void ownerLossWhileSending() {
    auto c = Controller();
    Sys().mode = FakeSystemd::Mode::Delayed;
    Recorder r;
    c->Start(Bus::System, "x.service", "StartUnit", r.callback());
    QTRY_COMPARE(Sys().delayed.size(), 1);
    QVERIFY(service_[0].unregisterService("org.freedesktop.systemd1"));
    QTRY_VERIFY(r.Finished());
    QCOMPARE(r.Last().result, QString("unknown"));
    Sys().AnswerDelayed();  // a late reply belongs to nobody
    QTest::qWait(200);
    QCOMPARE(r.events.size(), 2);
  }

  void methodTimeoutIsUnknown() {
    auto c = Controller(300, 5000);
    Sys().mode = FakeSystemd::Mode::Silent;
    Recorder r;
    c->Start(Bus::System, "x.service", "StartUnit", r.callback());
    QTRY_VERIFY_WITH_TIMEOUT(r.Finished(), 5000);
    QCOMPARE(r.Last().result, QString("unknown"));
  }

  void jobTimeoutIsUnknownAndLateSignalIsIgnored() {
    auto c = Controller(5000, 300);
    Recorder first;
    c->Start(Bus::System, "x.service", "StartUnit", first.callback());
    QTRY_VERIFY_WITH_TIMEOUT(first.Finished(), 5000);
    QCOMPARE(first.Last().result, QString("unknown"));
    QVERIFY(first.Last().error.contains("unknown"));
    const QString oldJob = first.Last().jobPath;
    // A newer operation on the same unit must not take the old job's result.
    Recorder second;
    c->Start(Bus::System, "x.service", "StartUnit", second.callback());
    QTRY_VERIFY(!second.events.isEmpty() && second.Last().stage == OperationEvent::Stage::Running);
    Sys().Complete(oldJob, "failed");
    QTest::qWait(100);
    QVERIFY(!second.Finished());
    Sys().Complete(Sys().lastJob, "done");
    QTRY_VERIFY(second.Finished());
    QVERIFY(second.Last().success);
  }

  void duplicateOperationIsRefused() {
    auto c = Controller();
    Recorder r, dup, other;
    QVERIFY(c->Start(Bus::System, "x.service", "StartUnit", r.callback()));
    QCOMPARE(c->Start(Bus::System, "x.service", "StopUnit", dup.callback()), quint64(0));
    QVERIFY(dup.Finished());
    QCOMPARE(dup.Last().result, QString("error"));
    QVERIFY(c->Start(Bus::System, "y.service", "StartUnit", other.callback()));  // another unit is fine
    QTRY_VERIFY(!r.events.isEmpty() && r.Last().stage == OperationEvent::Stage::Running);
    QTRY_VERIFY(!other.events.isEmpty() && other.Last().stage == OperationEvent::Stage::Running);
    QCOMPARE(Sys().calls.size(), 2);
    QVERIFY(!Sys().calls.contains("StopUnit x.service"));
  }

  void unsupportedActionIsRefused() {
    auto c = Controller();
    Recorder r;
    QCOMPARE(c->Start(Bus::System, "x.service", "FreezeUnit", r.callback()), quint64(0));
    QVERIFY(r.Finished());
    QVERIFY(Sys().calls.isEmpty());
  }
};

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  OperationTest test;
  return QTest::qExec(&test, argc, argv);
}

#include "operation-test.moc"
