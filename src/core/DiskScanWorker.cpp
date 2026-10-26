// The disk-scan child: `regent --disk-scan-worker <root> <base64 JSON exclusions>`.
// Walks the tree and writes newline-delimited JSON (protocol version 1) to
// stdout; reads "pause", "resume" and "stop" lines from stdin. Every number
// is a decimal string, so 64-bit sizes stay exact.

#include "core/DiskScan.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace td::diskscan {
namespace {
QString N(quint64 n) { return QString::number(n); }

// A batch goes out after 200 ms, or once its estimated size reaches this:
// with paths of at most PATH_MAX bytes (6 per byte once JSON-escaped), no
// message can come near the 1 MiB the parent accepts.
constexpr qsizetype kBatchBytes = 256 * 1024;
// Above this much unsent output the walk waits for the parent to read.
constexpr qsizetype kHighWater = 512 * 1024;
constexpr qsizetype kMaxMessage = 1024 * 1024;
// How long the worker waits on a reader that takes nothing before giving up
// on it (progress restarts the clock). Tests shorten this through the
// environment rather than waiting out 30 s.
constexpr qint64 kStallDeadlineMs = 30000;
qint64 StallDeadlineMs() {
  bool ok = false;
  const qint64 ms = qEnvironmentVariableIntValue("REGENT_TEST_DISK_SCAN_STALL_DEADLINE_MS", &ok);
  return ok && ms > 0 ? ms : kStallDeadlineMs;
}
qsizetype Cost(const QString &text) { return text.size() * 6 + 64; }

void NonBlocking(int fd) {
  const int flags = fcntl(fd, F_GETFL);
  if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// The real path when there is one (/home -> /var/home), else the cleaned text.
QString Resolved(const QString &path) {
  char buffer[PATH_MAX];
  const QByteArray bytes = QDir::cleanPath(path).toLocal8Bit();
  if (realpath(bytes.constData(), buffer)) return QString::fromLocal8Bit(buffer);
  return QDir::cleanPath(path);
}

class Worker {
public:
  Worker(const QString &root, const QStringList &exclusions) : asked_(root) {
    std::signal(SIGPIPE, SIG_IGN);  // a closed pipe is an EPIPE, not a death
    NonBlocking(STDIN_FILENO);
    NonBlocking(STDOUT_FILENO);
    root_ = Resolved(root);
    for (const QString &path : exclusions)
      if (QDir::isAbsolutePath(path)) exclusions_ << Resolved(path);
    clock_.start();
  }

  int Run() {
    const QByteArray rootBytes = root_.toLocal8Bit();
    struct stat st;
    QString problem;
    if (asked_.isEmpty() || !QDir::isAbsolutePath(asked_)) problem = QObject::tr("The scan root must be an absolute path: %1").arg(asked_);
    else if (lstat(rootBytes.constData(), &st) != 0) problem = QObject::tr("Cannot read %1: %2").arg(root_, QString::fromLocal8Bit(strerror(errno)));
    else if (!S_ISDIR(st.st_mode)) problem = QObject::tr("%1 is not a folder.").arg(root_);
    else if (Excluded(root_)) problem = QObject::tr("%1 is in the exclusion list.").arg(root_);
    int fd = -1;
    DIR *dir = nullptr;
    if (problem.isEmpty()) {
      fd = open(rootBytes.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
      if (fd < 0) problem = QObject::tr("Cannot open %1: %2").arg(root_, QString::fromLocal8Bit(strerror(errno)));
      else if (!(dir = fdopendir(fd))) {
        problem = QObject::tr("Cannot read %1: %2").arg(root_, QString::fromLocal8Bit(strerror(errno)));
        close(fd);
      }
    }
    if (!problem.isEmpty()) {
      Send(QJsonObject{{"v", 1}, {"type", "root"}, {"path", root_}, {"own", N(0)}});
      Done(problem);
      return 2;
    }
    Send(QJsonObject{{"v", 1}, {"type", "root"}, {"path", root_}, {"own", N(quint64(st.st_blocks) * 512)}});
    const dev_t device = st.st_dev;
    struct Frame {
      int fd;
      DIR *dir;
      quint64 id;
      QString path;
    };
    std::vector<Frame> stack{{fd, dir, 0, root_}};
    std::unordered_set<ino_t> hardlinks;  // one device only, so the inode alone is the file
    quint64 nextId = 0;
    while (!stack.empty() && !stop_ && !broken_) {
      Commands();
      WaitForReader();
      if (paused_ && !stop_) {
        Flush();
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        poll(&pfd, 1, 100);
        continue;
      }
      if (stop_ || broken_) break;
      // Copies: push_back below may move the stack, and a reference with it.
      const int parentFd = stack.back().fd;
      DIR *const parentDir = stack.back().dir;
      const quint64 parentId = stack.back().id;
      const QString parentPath = stack.back().path;
      errno = 0;
      dirent *entry = readdir(parentDir);
      if (!entry) {
        if (errno) Skip(parentPath, false);
        closedir(parentDir);  // closes parentFd too
        stack.pop_back();
        continue;
      }
      if (entry->d_name[0] == '.' && (entry->d_name[1] == '\0' ||
          (entry->d_name[1] == '.' && entry->d_name[2] == '\0'))) continue;
      const QString name = QString::fromLocal8Bit(entry->d_name);
      const QString path = parentPath == "/" ? "/" + name : parentPath + "/" + name;
      current_ = parentPath;
      struct stat item;
      if (fstatat(parentFd, entry->d_name, &item, AT_SYMLINK_NOFOLLOW) != 0) {
        Skip(path, false);
        continue;
      }
      if (S_ISDIR(item.st_mode)) {
        if (item.st_dev != device) continue;  // another filesystem is mounted here
        if (Excluded(path)) {
          Skip(path, true);
          continue;
        }
        const int childFd = openat(parentFd, entry->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        DIR *child = childFd >= 0 ? fdopendir(childFd) : nullptr;
        if (childFd >= 0 && !child) close(childFd);
        // Listed even when unreadable: its own blocks are real, its contents unknown.
        const quint64 id = ++nextId;
        ++dirs_;
        pendingDirs_.append(QJsonObject{{"id", N(id)}, {"parent", N(parentId)},
                                        {"name", name}, {"own", N(quint64(item.st_blocks) * 512)}});
        pendingBytes_ += Cost(name);
        if (!child) Skip(path, false);
        else stack.push_back({childFd, child, id, path});
      } else if (S_ISREG(item.st_mode)) {
        if (item.st_nlink > 1 && !hardlinks.insert(item.st_ino).second) continue;
        const quint64 bytes = quint64(item.st_blocks) * 512;  // allocated, as du counts
        ++files_;
        totalBytes_ += bytes;
        const Category category = CategoryOf(entry->d_name);
        categoryBytes_[category] += bytes;
        ++categoryFiles_[category];
        if (!pendingDelta_.contains(parentId)) pendingBytes_ += 96;
        auto &delta = pendingDelta_[parentId];
        delta.first += bytes;
        ++delta.second;
        Top(path, bytes);
      }
      if (clock_.elapsed() - lastReport_ >= 200 || pendingBytes_ >= kBatchBytes) Batch();
    }
    for (Frame &frame : stack) closedir(frame.dir);
    Batch();
    Done(broken_ ? QObject::tr("The connection to Regent broke; partial result.") : QString());
    return broken_ ? 3 : 0;
  }

private:
  bool Excluded(const QString &path) const {
    for (const QString &exclude : exclusions_)
      if (path == exclude || path.startsWith(exclude == "/" ? exclude : exclude + '/')) return true;
    return false;
  }
  void Skip(const QString &path, bool excluded) {
    ++(excluded ? excludedCount_ : unreadable_);
    // At most 100 samples of each per scan; the counts keep going.
    int &sent = excluded ? excludedSamples_ : unreadableSamples_;
    if (sent >= 100) return;
    ++sent;
    (excluded ? excludedPaths_ : unreadablePaths_).append(path);
    pendingBytes_ += Cost(path);
  }
  void Top(const QString &path, quint64 bytes) {
    auto smaller = [](const File &a, const File &b) { return a.bytes > b.bytes; };  // a min-heap
    if (top_.size() >= 200 && bytes <= top_.front().bytes) return;
    top_.push_back({path, bytes});
    std::push_heap(top_.begin(), top_.end(), smaller);
    if (top_.size() > 200) {
      std::pop_heap(top_.begin(), top_.end(), smaller);
      top_.pop_back();
    }
    pendingTop_.append(QJsonObject{{"path", path}, {"bytes", N(bytes)}});
    pendingBytes_ += Cost(path);
  }
  void Commands() {
    char bytes[256];
    for (;;) {
      const ssize_t n = read(STDIN_FILENO, bytes, sizeof(bytes));
      if (n > 0) commandBuffer_.append(bytes, n);
      else if (n == 0) { stop_ = true; break; }  // Regent is gone
      else { if (errno != EAGAIN && errno != EINTR) stop_ = true; break; }
      if (commandBuffer_.size() > 1024) { stop_ = true; break; }
    }
    for (;;) {
      const qsizetype newline = commandBuffer_.indexOf('\n');
      if (newline < 0) break;
      const QByteArray command = commandBuffer_.left(newline);
      commandBuffer_.remove(0, newline + 1);
      if (command == "stop") stop_ = true;
      else if (command == "pause") paused_ = true;
      else if (command == "resume") paused_ = false;
    }
  }
  void Flush() {
    while (!outgoing_.isEmpty()) {
      const ssize_t n = write(STDOUT_FILENO, outgoing_.constData(), outgoing_.size());
      if (n > 0) outgoing_.remove(0, n);
      else if (n < 0 && errno == EINTR) continue;
      else if (n < 0 && errno == EAGAIN) break;
      else { broken_ = true; break; }
    }
  }
  // True once the reader has taken nothing for the stall deadline; any
  // bytes it took since the last call restart the clock.
  bool Stalled(QElapsedTimer &since, qsizetype &seen) {
    if (outgoing_.size() < seen) since.restart();
    seen = outgoing_.size();
    return since.elapsed() >= StallDeadlineMs();
  }
  // Backpressure: a busy GUI slows the walk down instead of ending it, but a
  // frozen one that never dies must not strand the worker mid-scan either.
  void WaitForReader() {
    QElapsedTimer since;
    since.start();
    qsizetype seen = outgoing_.size();
    while (outgoing_.size() > kHighWater && !broken_ && !stop_) {
      pollfd fds[2] = {{STDOUT_FILENO, POLLOUT, 0}, {STDIN_FILENO, POLLIN, 0}};
      poll(fds, 2, 200);
      if (fds[0].revents & (POLLERR | POLLHUP)) broken_ = true;
      Flush();
      Commands();
      if (Stalled(since, seen)) broken_ = true;
    }
  }
  void Send(const QJsonObject &object) {
    if (broken_) return;
    const QByteArray line = QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
    if (line.size() > kMaxMessage) {  // cannot happen with kBatchBytes; never send what the parent refuses
      broken_ = true;
      return;
    }
    outgoing_ += line;
    Flush();
  }
  void Batch() {
    QJsonArray delta;
    for (auto it = pendingDelta_.cbegin(); it != pendingDelta_.cend(); ++it)
      delta.append(QJsonObject{{"id", N(it.key())}, {"bytes", N(it.value().first)},
                               {"files", N(it.value().second)}});
    QJsonArray catBytes, catFiles;
    for (int c = 0; c < CategoryCount; ++c) {
      catBytes.append(N(categoryBytes_[c]));
      catFiles.append(N(categoryFiles_[c]));
    }
    const QJsonObject stats{{"files", N(files_)}, {"dirs", N(dirs_)},
                            {"unreadable", N(unreadable_)}, {"excluded", N(excludedCount_)},
                            {"bytes", N(totalBytes_)}, {"categoryBytes", catBytes},
                            {"categoryFiles", catFiles}, {"current", current_}};
    Send(QJsonObject{{"v", 1}, {"type", "batch"}, {"dirs", pendingDirs_},
                     {"delta", delta}, {"top", pendingTop_}, {"stats", stats},
                     {"unreadablePaths", unreadablePaths_}, {"excludedPaths", excludedPaths_}});
    pendingDirs_ = {};
    pendingDelta_.clear();
    pendingTop_ = {};
    unreadablePaths_ = {};
    excludedPaths_ = {};
    pendingBytes_ = Cost(current_);
    lastReport_ = clock_.elapsed();
  }
  // Waits until the parent has everything, or is gone (it kills a worker it stopped waiting for).
  void Done(const QString &error) {
    Send(QJsonObject{{"v", 1}, {"type", "done"}, {"stopped", stop_},
                     {"seconds", clock_.elapsed() / 1000.0}, {"error", error}});
    // Normally the parent reads promptly or closes the pipe, and Regent kills
    // a worker it has stopped waiting for. But a frozen GUI that never dies
    // would otherwise strand the worker on POLLOUT forever; cap the wait.
    QElapsedTimer since;
    since.start();
    qsizetype seen = outgoing_.size();
    while (!outgoing_.isEmpty() && !broken_) {
      pollfd pfd{STDOUT_FILENO, POLLOUT, 0};
      poll(&pfd, 1, 200);
      if (pfd.revents & (POLLERR | POLLHUP)) break;
      Flush();
      if (Stalled(since, seen)) break;
    }
  }

  QString asked_, root_, current_;
  QStringList exclusions_;
  QElapsedTimer clock_;
  qint64 lastReport_ = 0;
  QByteArray commandBuffer_, outgoing_;
  QJsonArray pendingDirs_, pendingTop_, unreadablePaths_, excludedPaths_;
  QHash<quint64, QPair<quint64, quint64>> pendingDelta_;
  qsizetype pendingBytes_ = 0;
  std::vector<File> top_;
  quint64 files_ = 0, dirs_ = 0, unreadable_ = 0, excludedCount_ = 0, totalBytes_ = 0;
  int unreadableSamples_ = 0, excludedSamples_ = 0;
  quint64 categoryBytes_[CategoryCount] = {}, categoryFiles_[CategoryCount] = {};
  bool stop_ = false, paused_ = false, broken_ = false;
};
}  // namespace

int WorkerMain(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  if (argc < 4) return 2;
  const QJsonDocument json = QJsonDocument::fromJson(QByteArray::fromBase64(argv[3]));
  if (!json.isArray()) return 2;
  QStringList exclusions;
  for (const QJsonValue &v : json.array()) {
    if (!v.isString()) return 2;
    exclusions << v.toString();
  }
  return Worker(QString::fromLocal8Bit(argv[2]), exclusions).Run();
}

}  // namespace td::diskscan
