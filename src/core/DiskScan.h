#pragma once

// Walks one directory tree in a child process (the same executable with
// --disk-scan-worker): directory sizes (allocated blocks, hard links counted
// once, never crossing into another filesystem or following a symlink), the
// 200 largest files and a per-category breakdown. The GUI reads its messages
// without ever blocking; Pause, Resume and Stop are commands to the worker,
// and Stop ends it with SIGTERM, then SIGKILL, if it does not stop by itself.

#include <QString>
#include <QStringList>
#include <QVector>
#include <functional>
#include <memory>
#include <vector>

namespace td::diskscan {

struct Dir {
  QString name;
  quint64 bytes = 0;  // whole subtree
  quint64 files = 0;  // whole subtree
  quint64 ownFileBytes = 0;
  Dir *parent = nullptr;
  std::vector<std::unique_ptr<Dir>> children;  // sorted by bytes, descending, once done
  QString Path() const;
};

struct File {
  QString path;
  quint64 bytes;
};

enum Category { Media, Documents, Code, Archives, Applications, System, Other, CategoryCount };
QString CategoryName(int c);
Category CategoryOf(const char *name);

struct Result {
  std::unique_ptr<Dir> root;
  QVector<File> largest;  // top 200
  quint64 categoryBytes[CategoryCount] = {};
  quint64 categoryFiles[CategoryCount] = {};
  quint64 files = 0, dirs = 0, unreadable = 0;
  quint64 excluded = 0;
  QVector<QString> unreadablePaths, excludedPaths;  // up to 100 samples each
  QString error;         // the scan failed, or the worker misbehaved: the result is partial
  bool stopped = false;  // the person stopped it: the result is partial
  double seconds = 0;
};

struct Progress {
  quint64 files = 0, dirs = 0, bytes = 0;
  QString current;
};

class Scanner {
public:
  ~Scanner();
  // Callbacks run on the GUI event loop, progress at most five times a
  // second, done exactly once (unless Stop or a new Start came first). The
  // worker checks the root; exclusions are absolute and cover descendants.
  void Start(const QString &root, std::function<void(const Progress &)> progress,
             std::function<void(std::shared_ptr<Result>)> done,
             const QStringList &exclusions = {});
  void SetPaused(bool p);
  bool Paused() const;
  void Stop();         // forget this scan: no more callbacks; the worker is stopped in the background
  void RequestStop();  // stop, and report the partial result
  bool Running() const;

private:
  struct Process;
  std::shared_ptr<Process> process_;
};

int WorkerMain(int argc, char **argv);

}  // namespace td::diskscan
