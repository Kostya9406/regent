// The disk scanner: real scans of temporary trees, and fake workers (this
// same binary in --disk-scan-worker mode, REGENT_TEST_WORKER says how to
// misbehave) for crashes, hangs and broken protocol. No faults are injected
// into real disks.

#include "core/DiskScan.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <csignal>
#include <cstdlib>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>

using namespace td;

namespace {
bool WriteBytes(const QString &path, qsizetype bytes) {
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly)) return false;
  return file.write(QByteArray(bytes, 'x')) == bytes;
}
quint64 Allocated(const QString &path) {
  struct stat st;
  return lstat(path.toLocal8Bit().constData(), &st) == 0 ? quint64(st.st_blocks) * 512 : 0;
}
// Our live child processes, zombies included (CONFIG_PROC_CHILDREN).
bool ChildrenKnown() { return QFile::exists(QString("/proc/self/task/%1/children").arg(getpid())); }
QList<int> Children() {
  QList<int> out;
  for (const QString &task : QDir("/proc/self/task").entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
    QFile f("/proc/self/task/" + task + "/children");
    if (!f.open(QIODevice::ReadOnly)) continue;
    for (const QString &pid : QString::fromLatin1(f.readAll()).split(' ', Qt::SkipEmptyParts)) out << pid.toInt();
  }
  return out;
}
// The state letter from /proc/<pid>/stat (e.g. 'S' sleeping, 'Z' zombie),
// read without waiting for it: that would reap it, defeating the point.
QChar ProcessState(int pid) {
  QFile f(QString("/proc/%1/stat").arg(pid));
  if (!f.open(QIODevice::ReadOnly)) return QChar();
  const QString line = QString::fromLatin1(f.readAll());
  const int close = line.lastIndexOf(')');
  return close >= 0 && close + 2 < line.size() ? line[close + 2] : QChar();
}

struct Run {
  diskscan::Scanner scanner;
  std::shared_ptr<diskscan::Result> result;
  int calls = 0;
  diskscan::Progress last;
  int progressCalls = 0;
  void Start(const QString &root, const QStringList &exclusions = {}) {
    scanner.Start(root, [this](const diskscan::Progress &p) { last = p; ++progressCalls; },
                  [this](std::shared_ptr<diskscan::Result> r) { result = r; ++calls; }, exclusions);
  }
};

struct FakeWorker {
  explicit FakeWorker(const char *mode) { qputenv("REGENT_TEST_WORKER", mode); }
  ~FakeWorker() { qunsetenv("REGENT_TEST_WORKER"); }
};
}  // namespace

class DiskScanTest : public QObject {
  Q_OBJECT
private slots:
  void accountingHardLinksSymlinksAndExclusions() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QDir root(temp.path());
    for (const char *d : {"included", "included/sub", "excluded", "excluded/deep"}) QVERIFY(root.mkpath(d));
    QVERIFY(WriteBytes(temp.filePath("included/one.txt"), 5000));
    QVERIFY(WriteBytes(temp.filePath("included/sub/two.mp4"), 20000));
    QVERIFY(WriteBytes(temp.filePath("excluded/three"), 4096));
    QVERIFY(WriteBytes(temp.filePath("excluded/deep/four"), 4096));
    QVERIFY(::link(temp.filePath("included/one.txt").toLocal8Bit(), temp.filePath("included/alias.txt").toLocal8Bit()) == 0);
    // Symlinks are neither followed nor counted.
    QVERIFY(QFile::link(temp.filePath("excluded"), temp.filePath("included/link-to-dir")));
    QVERIFY(QFile::link(temp.filePath("excluded/three"), temp.filePath("included/link-to-file")));
    Run run;
    run.Start(temp.path(), {temp.filePath("excluded")});
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 10000);
    const auto &r = *run.result;
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY(!r.stopped);
    QCOMPARE(r.files, quint64(2));  // one.txt and its hard link once, two.mp4
    QCOMPARE(r.dirs, quint64(2));
    QCOMPARE(r.excluded, quint64(1));  // the folder; its descendants are never visited
    QCOMPARE(r.excludedPaths, QVector<QString>{QDir(temp.filePath("excluded")).canonicalPath()});
    QCOMPARE(r.unreadable, quint64(0));
    const quint64 expected = Allocated(temp.path()) + Allocated(temp.filePath("included")) +
                             Allocated(temp.filePath("included/sub")) + Allocated(temp.filePath("included/one.txt")) +
                             Allocated(temp.filePath("included/sub/two.mp4"));
    QCOMPARE(r.root->bytes, expected);
    QCOMPARE(r.root->files, quint64(2));
    QCOMPARE(r.root->children.size(), size_t(1));
    QCOMPARE(r.root->children[0]->name, QString("included"));
    QCOMPARE(r.largest.size(), 2);
    QVERIFY(r.largest[0].path.endsWith("two.mp4"));
    QCOMPARE(r.largest[0].bytes, Allocated(temp.filePath("included/sub/two.mp4")));
    quint64 categories = 0;
    for (quint64 c : r.categoryFiles) categories += c;
    QCOMPARE(categories, quint64(2));
    QCOMPARE(run.calls, 1);
  }

  void unreadableFolderIsCountedAndSampled() {
    if (::geteuid() == 0) QSKIP("root reads everything");
    QTemporaryDir temp;
    QVERIFY(QDir(temp.path()).mkdir("locked"));
    QVERIFY(WriteBytes(temp.filePath("locked/secret"), 100));
    QVERIFY(WriteBytes(temp.filePath("open"), 100));
    QVERIFY(::chmod(temp.filePath("locked").toLocal8Bit(), 0) == 0);
    Run run;
    run.Start(temp.path());
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 10000);
    ::chmod(temp.filePath("locked").toLocal8Bit(), 0700);
    QVERIFY(run.result->error.isEmpty());
    QCOMPARE(run.result->unreadable, quint64(1));
    QCOMPARE(run.result->unreadablePaths.size(), 1);
    QVERIFY(run.result->unreadablePaths[0].endsWith("/locked"));
    QCOMPARE(run.result->files, quint64(1));
  }

  void samplesAndLargestAreBounded() {
    QTemporaryDir temp;
    QStringList exclusions;
    for (int i = 0; i < 150; ++i) {
      QVERIFY(QDir(temp.path()).mkdir(QString("x%1").arg(i)));
      exclusions << temp.filePath(QString("x%1").arg(i));
    }
    for (int i = 0; i < 230; ++i) QVERIFY(WriteBytes(temp.filePath(QString("f%1").arg(i)), 4096 * (1 + i / 10)));
    Run run;
    run.Start(temp.path(), exclusions);
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 20000);
    const auto &r = *run.result;
    QCOMPARE(r.excluded, quint64(150));
    QCOMPARE(r.excludedPaths.size(), 100);
    QCOMPARE(r.files, quint64(230));
    QCOMPARE(r.largest.size(), 200);
    for (int i = 1; i < r.largest.size(); ++i) QVERIFY(r.largest[i - 1].bytes >= r.largest[i].bytes);
    // Nothing left out is larger than the smallest kept.
    QSet<QString> kept;
    for (const auto &f : r.largest) kept.insert(QFileInfo(f.path).fileName());
    for (int i = 0; i < 230; ++i) {
      const QString name = QString("f%1").arg(i);
      if (!kept.contains(name)) QVERIFY(Allocated(temp.filePath(name)) <= r.largest.last().bytes);
    }
  }

  void pauseHoldsAndResumeFinishes() {
    QTemporaryDir temp;
    for (int d = 0; d < 30; ++d) {
      QVERIFY(QDir(temp.path()).mkdir(QString("d%1").arg(d)));
      for (int f = 0; f < 100; ++f) QVERIFY(WriteBytes(temp.filePath(QString("d%1/f%2").arg(d).arg(f)), 1));
    }
    Run run;
    run.Start(temp.path());
    run.scanner.SetPaused(true);  // in the pipe before the worker reads its first entry
    QVERIFY(run.scanner.Paused());
    QTest::qWait(700);
    const quint64 seen = run.last.files;
    QTest::qWait(700);
    QVERIFY(!run.result);
    QCOMPARE(run.last.files, seen);
    QVERIFY(seen < 3000);
    run.scanner.SetPaused(false);
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 20000);
    QCOMPARE(run.result->files, quint64(3000));
    QVERIFY(run.result->error.isEmpty());
  }

  void stopKeepsPartialWithoutError() {
    QTemporaryDir temp;
    for (int f = 0; f < 500; ++f) QVERIFY(WriteBytes(temp.filePath(QString("f%1").arg(f)), 1));
    Run run;
    run.Start(temp.path());
    run.scanner.SetPaused(true);
    QTest::qWait(300);
    run.scanner.RequestStop();
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 5000);
    QVERIFY(run.result->stopped);
    QVERIFY2(run.result->error.isEmpty(), qPrintable(run.result->error));  // stopped is not failed
    QVERIFY(run.result->root);
    QVERIFY(!run.scanner.Running());
  }

  void backpressureSlowsTheWorkerDown() {
    QTemporaryDir temp;
    const QString padding(200, 'n');
    for (int d = 0; d < 2500; ++d) QVERIFY(QDir(temp.path()).mkdir(QString("%1-%2").arg(d).arg(padding)));
    Run run;
    run.Start(temp.path());
    ::usleep(1500 * 1000);  // a GUI that does not read for a while: far more than a pipe's worth waits
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 30000);
    QVERIFY2(run.result->error.isEmpty(), qPrintable(run.result->error));
    QCOMPARE(run.result->dirs, quint64(2500));
    QCOMPARE(run.result->root->children.size(), size_t(2500));
    QVERIFY(run.progressCalls >= 1);
  }

  void symlinkedRootIsResolved() {
    QTemporaryDir temp;
    QVERIFY(QDir(temp.path()).mkdir("real"));
    QVERIFY(WriteBytes(temp.filePath("real/file"), 10));
    QVERIFY(QFile::link(temp.filePath("real"), temp.filePath("link")));
    Run run;
    run.Start(temp.filePath("link"));
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 10000);
    QVERIFY2(run.result->error.isEmpty(), qPrintable(run.result->error));
    QCOMPARE(run.result->files, quint64(1));
    QCOMPARE(run.result->root->name, QDir(temp.filePath("real")).canonicalPath());
  }

  void badRootsAreReported_data() {
    QTest::addColumn<QString>("root");
    QTest::addColumn<bool>("excludeIt");
    QTest::newRow("missing") << "/nonexistent/regent-test" << false;
    QTest::newRow("relative") << "relative/path" << false;
    QTest::newRow("file") << "FILE" << false;
    QTest::newRow("excluded") << "DIR" << true;
  }
  void badRootsAreReported() {
    QFETCH(QString, root);
    QFETCH(bool, excludeIt);
    QTemporaryDir temp;
    QVERIFY(WriteBytes(temp.filePath("file"), 1));
    if (root == "FILE") root = temp.filePath("file");
    if (root == "DIR") root = temp.path();
    Run run;
    run.Start(root, excludeIt ? QStringList{temp.path()} : QStringList{});
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 10000);
    QVERIFY(!run.result->error.isEmpty());
    QVERIFY(!run.result->stopped);
    QCOMPARE(run.result->files, quint64(0));
  }

  void crashedWorkerKeepsPartial() {
    FakeWorker fake("crash");
    Run run;
    run.Start("/fake");
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 5000);
    QVERIFY2(run.result->error.contains("signal"), qPrintable(run.result->error));
    QVERIFY(!run.result->stopped);
    QCOMPARE(run.result->root->name, QString("/fake"));
    QCOMPARE(run.result->root->children.size(), size_t(1));
    QCOMPARE(run.result->largest.size(), 1);
    QCOMPARE(run.result->root->bytes, quint64(4096 + 512 + 1000));  // rolled up
  }

  void malformedMessageFreezesPartial() {
    FakeWorker fake("malformed-after-partial");
    Run run;
    run.Start("/fake");
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 5000);
    QVERIFY(run.result->error.contains("malformed"));
    QCOMPARE(run.result->root->children.size(), size_t(1));
    QCOMPARE(run.result->largest.size(), 1);
    const quint64 bytes = run.result->root->bytes;
    QTest::qWait(1000);  // the valid batch after the garbage must not land
    QCOMPARE(run.result->root->children.size(), size_t(1));
    QCOMPARE(run.result->largest.size(), 1);
    QCOMPARE(run.result->root->bytes, bytes);
    QCOMPARE(run.calls, 1);
  }

  void protocolViolations_data() {
    QTest::addColumn<QByteArray>("mode");
    QTest::addColumn<QString>("error");
    QTest::newRow("not json") << QByteArray("malformed") << "malformed";
    QTest::newRow("version 2") << QByteArray("version2") << "malformed";
    QTest::newRow("negative number") << QByteArray("negative") << "malformed";
    QTest::newRow("unknown parent") << QByteArray("orphan") << "malformed";
    QTest::newRow("over 1 MiB") << QByteArray("oversize") << "1 MiB";
    QTest::newRow("silent exit") << QByteArray("exit") << "exited with code 3";
  }
  void protocolViolations() {
    QFETCH(QByteArray, mode);
    QFETCH(QString, error);
    FakeWorker fake(mode.constData());
    Run run;
    run.Start("/fake");
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 5000);
    QVERIFY2(run.result->error.contains(error), qPrintable(run.result->error));
    QVERIFY(run.result->root);
    QCOMPARE(run.calls, 1);
  }

  void exactSixtyFourBitSizes() {
    FakeWorker fake("maxint");
    Run run;
    run.Start("/fake");
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 5000);
    QVERIFY2(run.result->error.isEmpty(), qPrintable(run.result->error));
    QCOMPARE(run.result->root->bytes, std::numeric_limits<quint64>::max());
    QCOMPARE(run.result->files, std::numeric_limits<quint64>::max() - 1);
  }

  void hungWorkerIsKilledAndReaped() {
    FakeWorker fake("hung");
    Run run;
    QElapsedTimer clock;
    clock.start();
    run.Start("/fake");
    QTest::qWait(200);
    run.scanner.RequestStop();
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 5000);
    QVERIFY(clock.elapsed() < 4000);
    QVERIFY(run.result->stopped);
    QVERIFY(run.result->error.contains("kernel I/O"));
    if (!ChildrenKnown()) QSKIP("no /proc/self/task/*/children here");
    QTRY_VERIFY_WITH_TIMEOUT(Children().isEmpty(), 3000);  // SIGKILLed and waited for: no zombie
  }

  void doneGivesUpOnAFrozenReader() {
    qputenv("REGENT_TEST_DISK_SCAN_STALL_DEADLINE_MS", "300");
    const auto unsetStall = qScopeGuard([] { qunsetenv("REGENT_TEST_DISK_SCAN_STALL_DEADLINE_MS"); });
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString padding(200, 'n');
    // Enough output to sit past the kernel pipe's own buffer, but well under
    // the worker's own high-water mark, so this exercises Done()'s wait, not
    // the mid-scan backpressure wait.
    for (int d = 0; d < 400; ++d) QVERIFY(QDir(temp.path()).mkdir(QString("%1-%2").arg(d).arg(padding)));
    if (!ChildrenKnown()) QSKIP("no /proc/self/task/*/children here");
    Run run;
    run.Start(temp.path());
    QList<int> before = Children();
    QVERIFY(!before.isEmpty());
    const int pid = before.first();
    // A GUI frozen for good never pumps events, so the parent never reads
    // the worker's pipe; sleep without processing any (reading its pipe, or
    // reaping it, would both need the event loop), past the shortened
    // deadline, and the worker must still have given up and exited on its
    // own: a zombie, not still sleeping in poll().
    QThread::msleep(1500);
    QCOMPARE(ProcessState(pid), QChar('Z'));
    // Let the parent reap it so no zombie is left for a later test to see.
    QTest::qWait(500);
    QTRY_VERIFY_WITH_TIMEOUT(Children().isEmpty(), 3000);
  }

  void midScanWaitGivesUpOnAFrozenReader() {
    qputenv("REGENT_TEST_DISK_SCAN_STALL_DEADLINE_MS", "300");
    const auto unsetStall = qScopeGuard([] { qunsetenv("REGENT_TEST_DISK_SCAN_STALL_DEADLINE_MS"); });
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString padding(240, 'n');
    // Well past the worker's high-water mark plus the kernel pipe's buffer,
    // so it stalls in the mid-scan backpressure wait, long before Done().
    for (int d = 0; d < 4000; ++d) QVERIFY(QDir(temp.path()).mkdir(QString("%1-%2").arg(d).arg(padding)));
    if (!ChildrenKnown()) QSKIP("no /proc/self/task/*/children here");
    Run run;
    run.Start(temp.path());
    QList<int> before = Children();
    QVERIFY(!before.isEmpty());
    const int pid = before.first();
    // As above: no event loop, so nothing reads the pipe; the worker must
    // give up on its own (a zombie) rather than wait on POLLOUT forever.
    QThread::msleep(1500);
    QCOMPARE(ProcessState(pid), QChar('Z'));
    QTest::qWait(500);
    QTRY_VERIFY_WITH_TIMEOUT(Children().isEmpty(), 3000);
  }

  void liveReaderIsNotCutOffByTheStallDeadline() {
    qputenv("REGENT_TEST_DISK_SCAN_STALL_DEADLINE_MS", "1000");
    const auto unsetStall = qScopeGuard([] { qunsetenv("REGENT_TEST_DISK_SCAN_STALL_DEADLINE_MS"); });
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString padding(240, 'n');
    for (int d = 0; d < 4000; ++d) QVERIFY(QDir(temp.path()).mkdir(QString("%1-%2").arg(d).arg(padding)));
    Run run;
    run.Start(temp.path());
    QTRY_VERIFY_WITH_TIMEOUT(run.result, 15000);
    QVERIFY2(run.result->error.isEmpty(), qPrintable(run.result->error));
    QCOMPARE(run.result->dirs, quint64(4000));
  }

  void replacedScanAndClosedPageGetNothingLate() {
    QTemporaryDir temp;
    QVERIFY(WriteBytes(temp.filePath("f"), 1));
    bool late = false;
    {
      FakeWorker fake("slow");
      Run run;
      run.scanner.Start("/fake", {}, [&](auto) { late = true; });
      // A new scan replaces it: the old one's result never arrives.
      qunsetenv("REGENT_TEST_WORKER");
      run.Start(temp.path());
      QTRY_VERIFY_WITH_TIMEOUT(run.result, 10000);
      QCOMPARE(run.result->files, quint64(1));
      QCOMPARE(run.calls, 1);
    }
    {
      FakeWorker fake("slow");
      auto run = std::make_unique<Run>();
      run->scanner.Start("/fake", {}, [&](auto) { late = true; });
      run.reset();  // the page closes mid-scan: nothing waits, nothing calls back
    }
    QTest::qWait(1500);
    QVERIFY(!late);
    if (ChildrenKnown()) QTRY_VERIFY_WITH_TIMEOUT(Children().isEmpty(), 5000);
  }
};

namespace {
void Out(const QByteArray &bytes) {
  for (qsizetype done = 0; done < bytes.size();) {
    const ssize_t n = ::write(STDOUT_FILENO, bytes.constData() + done, bytes.size() - done);
    if (n > 0) done += n;
    else if (n < 0 && errno != EAGAIN && errno != EINTR) return;
  }
}
const QByteArray kRoot = R"({"v":1,"type":"root","path":"/fake","own":"4096"})" "\n";
const QByteArray kStats = R"("stats":{"files":"1","dirs":"1","unreadable":"0","excluded":"0","bytes":"1000",)"
                          R"("categoryBytes":["0","0","0","0","0","0","1000"],"categoryFiles":["0","0","0","0","0","0","1"],"current":"/fake"})";
const QByteArray kBatch = R"({"v":1,"type":"batch","dirs":[{"id":"1","parent":"0","name":"a","own":"512"}],)"
                          R"("delta":[{"id":"1","bytes":"1000","files":"1"}],"top":[{"path":"/fake/a/f","bytes":"1000"}],)" + kStats + "}\n";
const QByteArray kBatch2 = R"({"v":1,"type":"batch","dirs":[{"id":"2","parent":"0","name":"b","own":"512"}],)"
                           R"("delta":[],"top":[{"path":"/fake/b/g","bytes":"9"}],)" + kStats + "}\n";
const QByteArray kDone = R"({"v":1,"type":"done","stopped":false,"seconds":0.1,"error":""})" "\n";

int FakeMain(const QByteArray &mode) {
  if (mode == "malformed") Out("not-json\n");
  else if (mode == "crash") {
    Out(kRoot + kBatch);
    std::abort();
  } else if (mode == "malformed-after-partial") Out(kRoot + kBatch + "garbage\n" + kBatch2 + kDone);
  else if (mode == "version2") Out(R"({"v":2,"type":"root","path":"/fake","own":"1"})" "\n");
  else if (mode == "negative") Out(kRoot + QByteArray(kBatch).replace("\"own\":\"512\"", "\"own\":\"-1\""));
  else if (mode == "orphan") Out(kRoot + QByteArray(kBatch).replace("\"parent\":\"0\"", "\"parent\":\"7\""));
  else if (mode == "oversize") Out(kRoot + QByteArray(1100 * 1024, 'x'));
  else if (mode == "exit") Out(kRoot);
  else if (mode == "maxint") {
    Out(R"({"v":1,"type":"root","path":"/fake","own":"18446744073709551615"})" "\n");
    Out(R"({"v":1,"type":"batch","dirs":[],"delta":[],"top":[],"stats":{"files":"18446744073709551614","dirs":"0",)"
        R"("unreadable":"0","excluded":"0","bytes":"0","categoryBytes":["0","0","0","0","0","0","0"],)"
        R"("categoryFiles":["0","0","0","0","0","0","0"],"current":"/fake"}})" "\n" + kDone);
  } else if (mode == "hung") {
    Out(kRoot);
    std::signal(SIGTERM, SIG_IGN);  // and ignores stop on stdin
    for (;;) pause();
  } else if (mode == "slow") {
    Out(kRoot);
    ::usleep(500 * 1000);
    Out(kDone);
  }
  return 3;
}
}  // namespace

int main(int argc, char **argv) {
  if (argc > 1 && QByteArray(argv[1]) == "--disk-scan-worker") {
    const QByteArray fake = qgetenv("REGENT_TEST_WORKER");
    if (!fake.isEmpty()) return FakeMain(fake);
    return diskscan::WorkerMain(argc, argv);
  }
  QCoreApplication app(argc, argv);
  DiskScanTest test;
  return QTest::qExec(&test, argc, argv);
}

#include "disk-scan-test.moc"
