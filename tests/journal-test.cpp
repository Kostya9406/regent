// The service journal: JournalController against fake journalctl scripts,
// and the Services page against a fake systemd on private buses. Nothing here
// reads the real journal or talks to the real systemd.

#include "core/JournalController.h"
#include "core/OperationController.h"
#include "core/Snapshot.h"
#include "ui/Page.h"
#include "ui/pages/Pages.h"

#include <QApplication>
#include <QComboBox>
#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusMetaType>
#include <QDir>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QTemporaryDir>
#include <QTest>
#include <QToolButton>
#include <QTreeWidget>

#include "private-bus.h"

using namespace td;
using services::Bus;
using services::JournalController;
using State = services::JournalController::State;

// ListUnits' a(ssssssouso), enough for services::List.
struct FakeRow {
  QString name, description, load, active, sub, following;
  QDBusObjectPath path;
  uint jobId = 0;
  QString jobType;
  QDBusObjectPath jobPath;
};
Q_DECLARE_METATYPE(FakeRow)
QDBusArgument &operator<<(QDBusArgument &a, const FakeRow &u) {
  a.beginStructure();
  a << u.name << u.description << u.load << u.active << u.sub << u.following << u.path << u.jobId << u.jobType << u.jobPath;
  a.endStructure();
  return a;
}
const QDBusArgument &operator>>(const QDBusArgument &a, FakeRow &u) {
  a.beginStructure();
  a >> u.name >> u.description >> u.load >> u.active >> u.sub >> u.following >> u.path >> u.jobId >> u.jobType >> u.jobPath;
  a.endStructure();
  return a;
}

class FakeManager : public QObject, protected QDBusContext {
  Q_OBJECT
  Q_CLASSINFO("D-Bus Interface", "org.freedesktop.systemd1.Manager")
public:
  QStringList units;
public slots:
  QList<FakeRow> ListUnits() {
    QList<FakeRow> rows;
    for (const QString &u : units)
      rows << FakeRow{u, "Fake " + u, "loaded", "active", "running", {}, QDBusObjectPath("/org/freedesktop/systemd1/unit/x"), 0,
                      {}, QDBusObjectPath("/")};
    return rows;
  }
};

namespace {
void Write(const QString &path, const QByteArray &bytes, bool executable = false) {
  QFile f(path);
  QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
  QCOMPARE(f.write(bytes), bytes.size());
  f.close();
  if (executable) QVERIFY(f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
}
QByteArray Record(const QString &cursor, const QString &message, int priority = 6) {
  return QString(R"({"__CURSOR":"%1","__REALTIME_TIMESTAMP":"1700000000000000","PRIORITY":"%2","MESSAGE":"%3"})")
             .arg(cursor).arg(priority).arg(message).toUtf8() + '\n';
}
QStringList Messages(const JournalController &c, bool diagnostics = false) {
  QStringList out;
  for (const auto &r : c.Records())
    if (r.diagnostic == diagnostics) out << r.message;
  return out;
}
}  // namespace

class JournalTest : public QObject {
  Q_OBJECT
  QTemporaryDir dir_;
  int scripts_ = 0;
  QString log_;

  // A fake journalctl: logs its arguments, then runs `body`.
  QString Fake(const QByteArray &body) {
    const QString path = dir_.filePath(QString("journalctl-%1").arg(++scripts_));
    Write(path, "#!/bin/bash\necho \"$*\" >> '" + log_.toUtf8() + "'\n" + body, true);
    return path;
  }
  QStringList Calls() {
    QFile f(log_);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
  }
  std::unique_ptr<JournalController> Controller(const QString &program, services::OperationController *ops = nullptr) {
    auto c = std::make_unique<JournalController>(nullptr, ops);
    c->SetProgram(program);
    return c;
  }

private slots:
  void init() {
    QVERIFY(dir_.isValid());
    log_ = dir_.filePath(QString("calls-%1.log").arg(QTest::currentTestFunction()));
    QFile::remove(log_);
  }

  void fragmentedJsonDuplicatesAndArguments() {
    const QByteArray rec = Record("c1", "first", 3);
    QByteArray body = "printf '%s' '" + rec.left(20) + "'\nsleep 0.3\nprintf '%s\\n' '" + rec.mid(20).trimmed() + "'\n";
    body += "printf '%s' '" + Record("c1", "first again", 3) + "'\n";  // the same cursor: dropped
    body += "printf '%s' '" + Record("c2", "second", 4) + "'\n";
    body += "printf '%s\\n' '-- No entries --'\n";
    auto c = Controller(Fake(body));
    c->SetFollow(false);
    c->SetVisible(true);
    c->Select(Bus::User, "a.service");
    QTRY_COMPARE(c->CurrentState(), State::Loaded);
    QCOMPARE(Messages(*c), (QStringList{"first", "second"}));
    QCOMPARE(c->Records()[0].priority, 3);
    QCOMPARE(c->Records()[0].timestampUsec, qint64(1700000000000000));
    const QString args = Calls().value(0);
    for (const char *a : {"--user", "--unit a.service", "--lines 80", "--output json", "--all",
                          "--output-fields MESSAGE,PRIORITY,__REALTIME_TIMESTAMP,__CURSOR"})
      QVERIFY2(args.contains(a), qPrintable(args));
    QVERIFY(!args.contains("--follow"));
    QVERIFY(!args.contains("--quiet"));
  }

  void boundsOversizeMalformedAndBinary() {
    QByteArray body = "for i in $(seq 1 1100); do printf '{\"__CURSOR\":\"c%d\",\"MESSAGE\":\"m%d\"}\\n' $i $i; done\n";
    body += "printf '{\"__CURSOR\":\"big\",\"MESSAGE\":\"'; head -c 1300000 /dev/zero | tr '\\0' a; printf '\"}\\n'\n";
    body += "printf 'not json\\n'\n";
    body += "printf '{\"__CURSOR\":\"bin\",\"MESSAGE\":[104,105,255]}\\n'\n";
    body += "printf '{\"__CURSOR\":\"last\",\"MESSAGE\":\"tail\"}\\n'\n";
    auto c = Controller(Fake(body));
    c->SetFollow(false);
    c->SetVisible(true);
    c->Select(Bus::System, "a.service");
    QTRY_COMPARE_WITH_TIMEOUT(c->CurrentState(), State::Loaded, 10000);
    QVERIFY(c->Records().size() <= JournalController::kMaxRecords);
    const QStringList notes = Messages(*c, true);
    QVERIFY2(notes.join('|').contains("1 MiB"), qPrintable(notes.join('|')));
    QVERIFY(notes.join('|').contains("malformed"));
    const QStringList messages = Messages(*c);
    QCOMPARE(messages.last(), QString("tail"));
    QVERIFY(messages.contains(QString::fromUtf8("hi\xEF\xBF\xBD")));
    QVERIFY(!messages.contains("m1"));  // the oldest went first
    for (const auto &r : c->Records()) QVERIFY(r.message.size() < 1024 * 1024);
  }

  void followDefaultsOnAndSettlesWithoutEntries() {
    auto c = Controller(Fake("exec sleep 30\n"));
    c->SetVisible(true);
    c->Select(Bus::System, "quiet.service");
    QCOMPARE(c->CurrentState(), State::Loading);
    QTRY_COMPARE_WITH_TIMEOUT(c->CurrentState(), State::Following, 4000);
    QVERIFY(c->Status().contains("No entries yet"));
    QVERIFY(Calls().value(0).contains("--follow"));
    QVERIFY(c->Reading());
    c->SetVisible(false);  // a hidden page stops its reader
    QVERIFY(!c->Reading());
    c->SetVisible(true);   // and showing it follows again
    QVERIFY(c->Reading());
    QTRY_COMPARE(Calls().size(), 2);
  }

  void pauseResumeKeepsGapMarker() {
    auto c = Controller(Fake("printf '%s' '" + Record("c1", "one") + "'\nexec sleep 30\n"));
    c->SetVisible(true);
    c->Select(Bus::System, "a.service");
    QTRY_COMPARE(c->CurrentState(), State::Following);
    c->SetPaused(true);
    QVERIFY(!c->Reading());
    QCOMPARE(c->CurrentState(), State::Paused);
    c->Refresh();  // paused: no reader, only a note that more is there
    QVERIFY(!c->Reading());
    QVERIFY(c->NewRecordsAvailable());
    c->SetPaused(false);
    QVERIFY(c->Reading());
    QTRY_COMPARE(c->CurrentState(), State::Following);
    // The marker stays among the records, after the status moved on.
    QVERIFY(Messages(*c, true).join('|').contains("may be missing"));
    QCOMPARE(Messages(*c), QStringList{"one"});  // the same cursor again is not repeated
    QCOMPARE(Calls().size(), 2);
  }

  void distinguishesFailures() {
    {
      auto c = Controller(Fake("echo 'Hint: You are currently not seeing messages from other users and the system.' >&2\nexit 1\n"));
      c->SetFollow(false);
      c->SetVisible(true);
      c->Select(Bus::System, "a.service");
      QTRY_COMPARE(c->CurrentState(), State::PermissionDenied);
      QVERIFY(c->Status().contains("systemd-journal"));
    }
    {
      auto c = Controller(Fake("echo 'No journal files were opened due to insufficient permissions.' >&2\nexit 0\n"));
      c->SetFollow(false);
      c->SetVisible(true);
      c->Select(Bus::System, "a.service");
      QTRY_COMPARE(c->CurrentState(), State::PermissionDenied);
    }
    {
      auto c = Controller(Fake("exit 0\n"));
      c->SetFollow(false);
      c->SetVisible(true);
      c->Select(Bus::System, "a.service");
      QTRY_COMPARE(c->CurrentState(), State::Empty);
    }
    {
      auto c = Controller(Fake("echo 'boom <b>bold</b>' >&2\nexit 2\n"));
      c->SetFollow(false);
      c->SetVisible(true);
      c->Select(Bus::System, "a.service");
      QTRY_COMPARE(c->CurrentState(), State::Failed);
      QVERIFY(c->Status().contains("boom <b>bold</b>"));
    }
    {
      auto c = Controller(dir_.filePath("no-such-journalctl"));
      c->SetVisible(true);
      c->Select(Bus::System, "a.service");
      QTRY_COMPARE(c->CurrentState(), State::Missing);
      QVERIFY(!c->Reading());
    }
  }

  void replacedSelectionDropsLateOutput() {
    // The system reader answers late; by then the user unit of the same name is selected.
    const QByteArray body = "if [[ \"$*\" == *--user* ]]; then printf '%s' '" + Record("u1", "USER") +
                            "'; else sleep 0.5; printf '%s' '" + Record("s1", "SYSTEM") + "'; fi\n";
    auto c = Controller(Fake(body));
    c->SetFollow(false);
    c->SetVisible(true);
    c->Select(Bus::System, "same.service");
    QTRY_COMPARE(Calls().size(), 1);  // the system reader is running, its answer still to come
    c->Select(Bus::User, "same.service");
    QTRY_COMPARE(c->CurrentState(), State::Loaded);
    QTest::qWait(800);
    QCOMPARE(Messages(*c), QStringList{"USER"});
    QCOMPARE(c->SelectedBus(), Bus::User);
    c->Select(Bus::User, "same.service");  // the same identity: no new reader
    QTest::qWait(100);
    QCOMPARE(Calls().size(), 2);
    c->Select(Bus::User, QString());  // nothing selected
    QCOMPARE(c->CurrentState(), State::Idle);
    QVERIFY(c->Records().isEmpty());
  }

  void finishedOperationRefreshes() {
    services::OperationController::Options options;
    options.connection = [](Bus) { return QDBusConnection(QString()); };  // never connected
    services::OperationController ops(options);
    auto c = Controller(Fake("printf '%s' '" + Record("c1", "one") + "'\n"), &ops);
    c->SetFollow(false);
    c->SetVisible(true);
    c->Select(Bus::System, "a.service");
    QTRY_COMPARE(c->CurrentState(), State::Loaded);
    services::OperationEvent event;
    event.stage = services::OperationEvent::Stage::Finished;
    event.id = 7;
    event.bus = Bus::User;  // another bus, same name: not ours
    event.unit = "a.service";
    emit ops.Finished(event);
    QTest::qWait(100);
    QCOMPARE(Calls().size(), 1);
    event.bus = Bus::System;
    emit ops.Finished(event);  // not following: read the tail again
    QTRY_COMPARE(Calls().size(), 2);
    QTRY_COMPARE(c->CurrentState(), State::Loaded);
    c->SetPaused(true);
    emit ops.Finished(event);
    QVERIFY(c->NewRecordsAvailable());
    QVERIFY(c->Status().contains("resume"));
    QTest::qWait(100);
    QCOMPARE(Calls().size(), 2);
  }
};

// The Services page on private buses, with a fake journalctl on PATH.
class ServicesPageTest : public QObject {
  Q_OBJECT
  QTemporaryDir dir_;
  PrivateBus buses_[2];
  FakeManager managers_[2];
  QString log_;

  QStringList Calls() {
    QFile f(log_);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
  }

public:
  // Before the application touches D-Bus: the page's buses are the private ones.
  bool Prepare() {
    if (!dir_.isValid()) return false;
    for (int i = 0; i < 2; ++i) {
      QDir().mkpath(dir_.filePath(QString("bus%1").arg(i)));
      if (!buses_[i].Start(dir_.filePath(QString("bus%1").arg(i)))) return false;
    }
    qputenv("DBUS_SYSTEM_BUS_ADDRESS", buses_[0].address.toUtf8());
    qputenv("DBUS_SESSION_BUS_ADDRESS", buses_[1].address.toUtf8());
    log_ = dir_.filePath("journalctl.log");
    QDir().mkpath(dir_.filePath("bin"));
    QFile f(dir_.filePath("bin/journalctl"));
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write("#!/bin/bash\necho \"$*\" >> '" + log_.toUtf8() +
            "'\nprintf '{\"__CURSOR\":\"c1\",\"MESSAGE\":\"<b>hello</b>\",\"PRIORITY\":\"3\"}\\n'\nexec sleep 30\n");
    f.close();
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    qputenv("PATH", dir_.filePath("bin").toUtf8() + ':' + qgetenv("PATH"));
    return true;
  }

private slots:
  void initTestCase() {
    qDBusRegisterMetaType<FakeRow>();
    qDBusRegisterMetaType<QList<FakeRow>>();
    managers_[0].units = {"a.service", "b.service"};
    managers_[1].units = {"a.service"};
    for (int i = 0; i < 2; ++i) {
      QDBusConnection c = QDBusConnection::connectToBus(buses_[i].address, QString("fake-systemd-%1").arg(i));
      QVERIFY(c.registerObject("/org/freedesktop/systemd1", &managers_[i], QDBusConnection::ExportAllSlots));
      QVERIFY(c.registerService("org.freedesktop.systemd1"));
    }
  }

  void listRefreshDoesNotRestartAndBusesStaySeparate() {
    QWidget host;
    auto *header = new QHBoxLayout;
    auto *layout = new QVBoxLayout(&host);
    layout->addLayout(header);
    ui::Page *page = ui::CreateServicesPage(&host);
    page->BuildHeader(header);
    layout->addWidget(page);
    host.resize(900, 700);
    host.show();
    auto snapshot = std::make_shared<Snapshot>();
    page->Update(snapshot);
    auto *tree = page->findChild<QTreeWidget *>();
    QTRY_COMPARE(tree->topLevelItemCount(), 2);
    tree->setCurrentItem(tree->findItems("a.service", Qt::MatchExactly, 1).value(0));
    QTRY_COMPARE(Calls().size(), 1);
    QVERIFY(!Calls().value(0).contains("--user"));
    auto *journal = page->findChild<QPlainTextEdit *>("ServiceJournal");
    QTRY_VERIFY(journal->toPlainText().contains("<b>hello</b>"));  // shown as text, not markup

    // The list is re-read every five samples and rebuilt: the reader keeps running.
    for (int i = 1; i <= 3; ++i) {
      auto next = std::make_shared<Snapshot>();
      next->generation = quint64(i) * 5;
      page->Update(next);
      QTest::qWait(300);
    }
    QTRY_VERIFY(tree->currentItem() && tree->currentItem()->text(1) == "a.service");
    QCOMPARE(Calls().size(), 1);

    // The user bus has its own a.service: its journal, with --user.
    QComboBox *bus = nullptr;
    for (auto *c : host.findChildren<QComboBox *>())
      if (c->count() == 2) bus = c;  // System / User
    QVERIFY(bus);
    bus->setCurrentIndex(1);
    QTRY_COMPARE(tree->topLevelItemCount(), 1);
    QTRY_COMPARE(Calls().size(), 2);
    QVERIFY(Calls().value(1).contains("--user"));
    QVERIFY(Calls().value(1).contains("--unit a.service"));

    // Filtering everything away keeps the pane and does not spawn anything.
    QLineEdit *filter = nullptr;
    for (auto *e : host.findChildren<QLineEdit *>())
      if (e->placeholderText() == "Filter services") filter = e;
    QVERIFY(filter);
    filter->setText("nothing matches");
    QTest::qWait(400);
    QCOMPARE(Calls().size(), 2);
    filter->clear();

    // "Show journal" from a failed operation: the system bus's b.service.
    QVERIFY(page->SelectService(false, "b.service"));
    QTRY_COMPARE(Calls().size(), 3);
    QVERIFY(!Calls().value(2).contains("--user"));
    QVERIFY(Calls().value(2).contains("--unit b.service"));
    QTRY_VERIFY(tree->currentItem() && tree->currentItem()->text(1) == "b.service");
    QCOMPARE(bus->currentIndex(), 0);

    // Hidden, the page stops reading; shown again, it follows again.
    page->hide();
    QTest::qWait(100);
    page->show();
    QTRY_COMPARE(Calls().size(), 4);
    delete page;
  }

  void busSwitchWithNoMatchingUnitDropsTheJournal() {
    QWidget host;
    auto *header = new QHBoxLayout;
    auto *layout = new QVBoxLayout(&host);
    layout->addLayout(header);
    ui::Page *page = ui::CreateServicesPage(&host);
    page->BuildHeader(header);
    layout->addWidget(page);
    host.resize(900, 700);
    host.show();
    auto snapshot = std::make_shared<Snapshot>();
    page->Update(snapshot);
    auto *tree = page->findChild<QTreeWidget *>();
    QTRY_COMPARE(tree->topLevelItemCount(), 2);

    // b.service exists only on the system bus.
    const int before = Calls().size();
    QVERIFY(page->SelectService(false, "b.service"));
    QTRY_VERIFY(tree->currentItem() && tree->currentItem()->text(1) == "b.service");
    auto *journal = page->findChild<QPlainTextEdit *>("ServiceJournal");
    QTRY_VERIFY(journal->isVisible());
    QTRY_COMPARE(Calls().size(), before + 1);  // the b.service journalctl landed
    const int calls = Calls().size();

    // The user bus has no b.service: the pane must not keep following the
    // system bus's unit once the list on screen cannot show a row for it.
    QComboBox *bus = nullptr;
    for (auto *c : host.findChildren<QComboBox *>())
      if (c->count() == 2) bus = c;
    QVERIFY(bus);
    bus->setCurrentIndex(1);
    QTRY_COMPARE(tree->topLevelItemCount(), 1);
    QVERIFY(!tree->currentItem());
    QTRY_VERIFY(!journal->isVisible());
    QCOMPARE(Calls().size(), calls);  // no journalctl spawned for the wrong bus
    delete page;
  }

  void selectingOnTheOtherBusWithNoCurrentRowKeepsTheJournal() {
    QWidget host;
    auto *header = new QHBoxLayout;
    auto *layout = new QVBoxLayout(&host);
    layout->addLayout(header);
    ui::Page *page = ui::CreateServicesPage(&host);
    page->BuildHeader(header);
    layout->addWidget(page);
    host.resize(900, 700);
    host.show();
    auto snapshot = std::make_shared<Snapshot>();
    page->Update(snapshot);
    auto *tree = page->findChild<QTreeWidget *>();
    QTRY_COMPARE(tree->topLevelItemCount(), 2);
    tree->setCurrentItem(nullptr);  // "Show journal" from a failure, nothing selected
    QVERIFY(!tree->currentItem());
    auto *journal = page->findChild<QPlainTextEdit *>("ServiceJournal");
    const int before = Calls().size();

    // a.service is on the user bus, the list on screen is still the system's:
    // the selection just made must not be dropped while that reload is in flight.
    QVERIFY(page->SelectService(true, "a.service"));
    QVERIFY(journal->isVisible());
    QTRY_VERIFY(tree->currentItem() && tree->currentItem()->text(1) == "a.service");
    QTRY_COMPARE(Calls().size(), before + 1);
    QTest::qWait(600);  // past the journal timer: a dropped selection would have been re-made
    QCOMPARE(Calls().size(), before + 1);
    QVERIFY(journal->isVisible());
    delete page;
  }
};

int main(int argc, char **argv) {
  // The buses are chosen when QtDBus first starts: point both at private
  // daemons before the application (or any test) can reach the real ones.
  ServicesPageTest pageTest;
  if (!pageTest.Prepare()) {
    fprintf(stderr, "private buses could not start\n");
    return 1;
  }
  QApplication app(argc, argv);
  int status = 0;
  {
    JournalTest test;
    status |= QTest::qExec(&test, argc, argv);
  }
  status |= QTest::qExec(&pageTest, argc, argv);
  return status;
}

#include "journal-test.moc"
