// The GUI side of a disk scan: spawns the worker, reads its messages a
// bounded amount at a time from the event loop, and never waits for it.

#include "core/DiskScan.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSocketNotifier>
#include <QTimer>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace td::diskscan {
namespace {
constexpr qsizetype kMaxMessage = 1024 * 1024;
constexpr qsizetype kReadBudget = 256 * 1024;  // bytes per wake-up; the notifier fires again for more
constexpr int kMessageBudget = 64;
constexpr int kFinalizeSlice = 20000;  // tree nodes rolled up per event-loop turn

bool Number(const QJsonValue &value, quint64 *out) {
  if (!value.isString()) return false;
  const QString text = value.toString();
  if (text.isEmpty() || text.size() > 20) return false;
  for (QChar c : text)
    if (c < '0' || c > '9') return false;
  bool ok = false;
  *out = text.toULongLong(&ok);
  return ok;
}
void CloseFd(int *fd) {
  if (*fd >= 0) close(*fd);
  *fd = -1;
}
}  // namespace

struct Scanner::Process : std::enable_shared_from_this<Process> {
  pid_t pid = -1;
  int input = -1, output = -1;
  QSocketNotifier *reader = nullptr, *writer = nullptr;
  QTimer *reaper = nullptr;
  QByteArray buffer, commands;
  std::shared_ptr<Result> result = std::make_shared<Result>();
  QHash<quint64, Dir *> dirs;
  std::function<void(const Progress &)> progress;
  std::function<void(std::shared_ptr<Result>)> done;
  QElapsedTimer sinceProgress;
  // reported: the result is final; nothing from the worker touches it any more.
  bool paused = false, terminating = false, reported = false, validDone = false;
  // Finalizing the tree, a slice at a time.
  std::vector<Dir *> order;
  size_t orderAt = 0, rolled = 0;

  bool Active() const { return !reported; }

  void Report() {
    if (reported) return;
    reported = true;
    StopReading();
    if (!result->root) {
      result->root = std::make_unique<Dir>();
      result->root->name = QStringLiteral("(scan failed)");
    }
    std::sort(result->largest.begin(), result->largest.end(),
              [](const File &a, const File &b) { return a.bytes > b.bytes; });
    if (result->largest.size() > 200) result->largest.resize(200);
    order = {result->root.get()};
    Finalize();
  }

  // Sums each subtree and sorts children by size, in slices, then hands the result over.
  void Finalize() {
    int budget = kFinalizeSlice;
    while (orderAt < order.size() && budget-- > 0) {
      for (auto &child : order[orderAt]->children) order.push_back(child.get());
      ++orderAt;
    }
    while (orderAt == order.size() && rolled < order.size() && budget-- > 0) {
      Dir *d = order[order.size() - 1 - rolled++];
      d->bytes += d->ownFileBytes;
      if (d->parent) {
        d->parent->bytes += d->bytes;
        d->parent->files += d->files;
      }
      std::sort(d->children.begin(), d->children.end(),
                [](const auto &a, const auto &b) { return a->bytes > b->bytes; });
    }
    if (rolled < order.size()) {
      std::weak_ptr<Process> weak = shared_from_this();
      QTimer::singleShot(0, qApp, [weak] {
        if (auto self = weak.lock()) self->Finalize();
      });
      return;
    }
    order = {};
    dirs.clear();
    auto callback = std::exchange(done, {});
    progress = {};
    if (callback) callback(result);
  }

  // Once reported, the worker's output is not read: closing it also tells a
  // worker still writing to stop (EPIPE).
  void StopReading() {
    if (reader) {
      reader->setEnabled(false);
      reader->deleteLater();
      reader = nullptr;
    }
    CloseFd(&output);
    buffer.clear();
  }

  void Fail(const QString &error) {
    if (reported) return;
    result->error = error;
    Terminate(false);
    Report();
  }

  void Send(const QByteArray &command) {
    if (input < 0) return;
    if (commands.size() < 4096) commands += command;
    FlushCommands();
  }
  void FlushCommands() {
    while (input >= 0 && !commands.isEmpty()) {
      const ssize_t n = write(input, commands.constData(), commands.size());
      if (n > 0) commands.remove(0, n);
      else if (n < 0 && errno == EINTR) continue;
      else if (n < 0 && errno == EAGAIN) break;  // the writer notifier tries again
      else {
        commands.clear();
        if (writer) {
          writer->setEnabled(false);
          writer->deleteLater();
          writer = nullptr;
        }
        CloseFd(&input);
      }
    }
    if (writer) writer->setEnabled(!commands.isEmpty());
  }

  // Asks the worker to stop, then SIGTERM after 1 s and SIGKILL after 2 s.
  // user: the person pressed Stop (the result says stopped), not a failure.
  void Terminate(bool user) {
    if (user && !reported) result->stopped = true;
    if (terminating) return;
    terminating = true;
    paused = false;
    Send("stop\n");
    std::weak_ptr<Process> weak = shared_from_this();
    QTimer::singleShot(1000, qApp, [weak] {
      if (auto self = weak.lock(); self && self->pid > 0) kill(self->pid, SIGTERM);
    });
    QTimer::singleShot(2000, qApp, [weak] {
      auto self = weak.lock();
      if (!self || self->pid <= 0) return;
      kill(self->pid, SIGKILL);
      // A child in uninterruptible I/O dies only when the I/O returns: stop
      // waiting for it now, and keep reaping it, slowly, until it does.
      self->Fail(QObject::tr("The scan did not end after Stop; it may be stuck in kernel I/O. "
                             "The partial result is shown."));
      if (self->reaper) self->reaper->setInterval(1000);
    });
  }

  bool Message(const QJsonObject &message) {
    if (message.value("v").toInt() != 1 || !message.value("type").isString()) return false;
    const QString type = message.value("type").toString();
    if (type == "root") {
      quint64 own = 0;
      if (result->root || !message.value("path").isString() || !Number(message.value("own"), &own)) return false;
      result->root = std::make_unique<Dir>();
      result->root->name = message.value("path").toString();
      result->root->ownFileBytes = own;
      dirs.insert(0, result->root.get());
      return true;
    }
    if (type == "batch") {
      if (!result->root) return false;
      for (const QJsonValue &value : message.value("dirs").toArray()) {
        const QJsonObject o = value.toObject();
        quint64 id = 0, parent = 0, own = 0;
        if (!Number(o.value("id"), &id) || !Number(o.value("parent"), &parent) ||
            !Number(o.value("own"), &own) || !o.value("name").isString() ||
            dirs.contains(id) || !dirs.contains(parent)) return false;
        auto child = std::make_unique<Dir>();
        child->name = o.value("name").toString();
        child->ownFileBytes = own;
        child->parent = dirs.value(parent);
        Dir *raw = child.get();
        child->parent->children.push_back(std::move(child));
        dirs.insert(id, raw);
      }
      for (const QJsonValue &value : message.value("delta").toArray()) {
        const QJsonObject o = value.toObject();
        quint64 id = 0, bytes = 0, files = 0;
        if (!Number(o.value("id"), &id) || !Number(o.value("bytes"), &bytes) ||
            !Number(o.value("files"), &files) || !dirs.contains(id)) return false;
        dirs[id]->ownFileBytes += bytes;
        dirs[id]->files += files;
      }
      for (const QJsonValue &value : message.value("top").toArray()) {
        const QJsonObject o = value.toObject();
        quint64 bytes = 0;
        if (!o.value("path").isString() || !Number(o.value("bytes"), &bytes)) return false;
        result->largest.push_back({o.value("path").toString(), bytes});
      }
      if (result->largest.size() > 400) {  // only the top 200 can matter
        std::partial_sort(result->largest.begin(), result->largest.begin() + 200, result->largest.end(),
                          [](const File &a, const File &b) { return a.bytes > b.bytes; });
        result->largest.resize(200);
      }
      const QJsonObject stats = message.value("stats").toObject();
      quint64 files = 0, dirsCount = 0, unreadable = 0, excluded = 0, bytes = 0;
      if (!Number(stats.value("files"), &files) || !Number(stats.value("dirs"), &dirsCount) ||
          !Number(stats.value("unreadable"), &unreadable) || !Number(stats.value("excluded"), &excluded) ||
          !Number(stats.value("bytes"), &bytes)) return false;
      const QJsonArray categoryBytes = stats.value("categoryBytes").toArray();
      const QJsonArray categoryFiles = stats.value("categoryFiles").toArray();
      if (categoryBytes.size() != CategoryCount || categoryFiles.size() != CategoryCount) return false;
      for (int c = 0; c < CategoryCount; ++c)
        if (!Number(categoryBytes.at(c), &result->categoryBytes[c]) ||
            !Number(categoryFiles.at(c), &result->categoryFiles[c])) return false;
      result->files = files;
      result->dirs = dirsCount;
      result->unreadable = unreadable;
      result->excluded = excluded;
      for (const QJsonValue &v : message.value("unreadablePaths").toArray())
        if (v.isString() && result->unreadablePaths.size() < 100) result->unreadablePaths.push_back(v.toString());
      for (const QJsonValue &v : message.value("excludedPaths").toArray())
        if (v.isString() && result->excludedPaths.size() < 100) result->excludedPaths.push_back(v.toString());
      // At most five progress reports a second: each one is GUI work.
      if (progress && (!sinceProgress.isValid() || sinceProgress.elapsed() >= 200)) {
        sinceProgress.start();
        progress(Progress{files, dirsCount, bytes, stats.value("current").toString()});
      }
      return true;
    }
    if (type == "done") {
      if (!message.value("stopped").isBool() || !message.value("seconds").isDouble() ||
          !message.value("error").isString()) return false;
      result->stopped = result->stopped || message.value("stopped").toBool();
      result->seconds = message.value("seconds").toDouble();
      if (!message.value("error").toString().isEmpty()) result->error = message.value("error").toString();
      validDone = true;
      Report();
      return true;
    }
    return false;
  }

  // limit: a bounded amount per wake-up, so a worker that never pauses
  // cannot keep the GUI from its other events.
  void Read(bool limit = true) {
    qsizetype bytes = 0;
    int messages = 0;
    char chunk[65536];
    while (output >= 0 && !reported) {
      if (limit && (bytes >= kReadBudget || messages >= kMessageBudget)) return;
      const ssize_t n = read(output, chunk, sizeof(chunk));
      if (n == 0) {
        StopReading();
        if (validDone) return;
        // Usually the worker died: its exit status says how, once reaped.
        Reap();
        if (reported) return;
        std::weak_ptr<Process> weak = shared_from_this();
        QTimer::singleShot(2000, qApp, [weak] {
          if (auto self = weak.lock())
            self->Fail(QObject::tr("The scan ended without a final result; the partial result is shown."));
        });
        return;
      }
      if (n < 0) {
        if (errno == EINTR) continue;
        if (errno != EAGAIN) Fail(QObject::tr("Cannot read from the scan: %1").arg(QString::fromLocal8Bit(strerror(errno))));
        return;
      }
      bytes += n;
      buffer.append(chunk, n);
      for (;;) {
        const qsizetype newline = buffer.indexOf('\n');
        if (newline < 0) break;
        if (newline > kMaxMessage) return Fail(QObject::tr("The scan sent a message over 1 MiB; the partial result is shown."));
        const QByteArray line = buffer.left(newline);
        buffer.remove(0, newline + 1);
        ++messages;
        QJsonParseError error;
        const QJsonDocument doc = QJsonDocument::fromJson(line, &error);
        if (error.error != QJsonParseError::NoError || !doc.isObject() || !Message(doc.object()))
          return Fail(QObject::tr("The scan sent a malformed message; the partial result is shown."));
        if (reported) return;
      }
      if (buffer.size() > kMaxMessage) return Fail(QObject::tr("The scan sent a message over 1 MiB; the partial result is shown."));
    }
  }

  void Reap() {
    if (pid <= 0) return;
    int status = 0;
    const pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == 0 || (r < 0 && errno == EINTR)) return;
    pid = -1;
    if (reaper) {
      reaper->stop();
      reaper->deleteLater();
      reaper = nullptr;
    }
    if (!reported) {
      Read(false);  // what it wrote before it went: at most a pipe's worth
      if (!reported) {
        const QString how = r == pid_t(-1) ? QObject::tr("could not be waited for")
                            : WIFSIGNALED(status) ? QObject::tr("was killed by signal %1").arg(WTERMSIG(status))
                                                  : QObject::tr("exited with code %1").arg(WEXITSTATUS(status));
        Fail(QObject::tr("The scan process %1 before it finished; the partial result is shown.").arg(how));
      }
    }
    if (writer) {
      writer->setEnabled(false);
      writer->deleteLater();
      writer = nullptr;
    }
    CloseFd(&input);
    StopReading();
  }

  void Begin(pid_t child, int in, int out) {
    pid = child;
    input = in;
    output = out;
    auto self = shared_from_this();
    // The notifiers and the reaper keep this alive until the child is reaped,
    // also after the page is gone; none of them blocks.
    reader = new QSocketNotifier(output, QSocketNotifier::Read, qApp);
    QObject::connect(reader, &QSocketNotifier::activated, qApp, [self] { self->Read(); });
    writer = new QSocketNotifier(input, QSocketNotifier::Write, qApp);
    writer->setEnabled(false);
    QObject::connect(writer, &QSocketNotifier::activated, qApp, [self] { self->FlushCommands(); });
    reaper = new QTimer(qApp);
    reaper->setInterval(100);
    QObject::connect(reaper, &QTimer::timeout, qApp, [self] { self->Reap(); });
    reaper->start();
  }
};

Scanner::~Scanner() { Stop(); }

void Scanner::Start(const QString &root, std::function<void(const Progress &)> progress,
                    std::function<void(std::shared_ptr<Result>)> done, const QStringList &exclusions) {
  Stop();
  std::signal(SIGPIPE, SIG_IGN);  // writing to a worker that is gone is an EPIPE, not our end
  auto process = process_ = std::make_shared<Process>();
  process->progress = std::move(progress);
  process->done = std::move(done);
  int toChild[2] = {-1, -1}, fromChild[2] = {-1, -1};
  if (pipe2(toChild, O_CLOEXEC | O_NONBLOCK) != 0 || pipe2(fromChild, O_CLOEXEC | O_NONBLOCK) != 0) {
    const QString why = QString::fromLocal8Bit(strerror(errno));
    for (int *fd : {&toChild[0], &toChild[1], &fromChild[0], &fromChild[1]}) CloseFd(fd);
    process->Fail(QObject::tr("Cannot start the scan: %1").arg(why));
    return;
  }
  const QByteArray program = QCoreApplication::applicationFilePath().toLocal8Bit();
  const QByteArray path = root.toLocal8Bit();
  const QByteArray excluded = QJsonDocument(QJsonArray::fromStringList(exclusions)).toJson(QJsonDocument::Compact).toBase64();
  char *argv[] = {const_cast<char *>(program.constData()), const_cast<char *>("--disk-scan-worker"),
                  const_cast<char *>(path.constData()), const_cast<char *>(excluded.constData()), nullptr};
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, toChild[0], STDIN_FILENO);
  posix_spawn_file_actions_adddup2(&actions, fromChild[1], STDOUT_FILENO);
  // The child starts with SIGPIPE at its default; it ignores it itself.
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  sigset_t defaults;
  sigemptyset(&defaults);
  sigaddset(&defaults, SIGPIPE);
  posix_spawnattr_setsigdefault(&attributes, &defaults);
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF);
  pid_t child = -1;
  const int rc = posix_spawn(&child, program.constData(), &actions, &attributes, argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  CloseFd(&toChild[0]);
  CloseFd(&fromChild[1]);
  if (rc != 0) {
    CloseFd(&toChild[1]);
    CloseFd(&fromChild[0]);
    process->Fail(QObject::tr("Cannot start the scan: %1").arg(QString::fromLocal8Bit(strerror(rc))));
    return;
  }
  process->Begin(child, toChild[1], fromChild[0]);
}

void Scanner::SetPaused(bool paused) {
  if (!process_ || !process_->Active() || process_->terminating || process_->paused == paused) return;
  process_->paused = paused;
  process_->Send(paused ? "pause\n" : "resume\n");
}
bool Scanner::Paused() const { return process_ && process_->paused; }
void Scanner::RequestStop() {
  if (process_ && process_->Active()) process_->Terminate(true);
}
void Scanner::Stop() {
  if (!process_) return;
  // Whatever arrives later belongs to nobody; the worker is told to stop and reaped in the background.
  process_->progress = {};
  process_->done = {};
  if (process_->Active()) process_->Terminate(true);
  process_.reset();
}
bool Scanner::Running() const { return process_ && process_->Active(); }

}  // namespace td::diskscan
