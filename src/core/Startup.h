#pragma once

// What starts at login, from the two places Omarchy has:
// - Hyprland: ~/.config/hypr/autostart.lua (the user's; o.launch_on_start / hl.exec_cmd lines)
//   and Omarchy's own /usr/share/omarchy/default/hypr/autostart.lua, shown but never edited.
//   Disabling comments the user's line out behind a "-- [regent off]" marker, so it can come back.
// - XDG autostart (~/.config/autostart over /etc/xdg/autostart). Disabling follows the
//   XDG spec: a user-level copy with Hidden=true shadows the system entry.

#include <QByteArray>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QTemporaryFile>
#include <QTimer>
#include <QVector>
#include <functional>
#include <memory>

namespace td::startup {

struct Entry {
  QString id;        // file name, e.g. foo.desktop
  QString name;
  QString exec;
  QString comment;
  QString path;      // the file that is in effect
  bool user = false; // path is under ~/.config/autostart
  bool enabled = true;
  QString onlyShowIn;
  enum class Source { Xdg, Hyprland } source = Source::Xdg;
  int line = -1;     // Hyprland: 0-based line in path
  QString lineText;  // Hyprland: that line as read, to refuse editing a file changed since
  bool editable = true;
  QString reason;
  QByteArray fingerprint; // hash of the entire Lua file at listing time
};

QVector<Entry> List();  // Hyprland entries first, then XDG
// The command of one autostart.lua line, if it starts something: o.launch_on_start("…"),
// hl.exec_cmd("…") or hl.exec_cmd(o.launch("…")). *disabled: commented out by Regent.
QString HyprlandCommand(const QString &line, bool *disabled);

// Editing autostart.lua, never running it: the file must be as listed (a
// hash of all of it), the result must pass `luac -p` within 3 s, and the
// previous contents are kept as one undo step (mode 0600, Regent's state
// directory) before anything is written. The fingerprint is checked again
// right before the atomic write. Undo only restores a file nobody changed
// since Regent's edit.
// Blocking (runs luac in the calling thread); the page uses LuaEditor.
bool SetEnabled(const Entry &e, bool enabled, QString *error);
bool UndoLuaEdit(QString *error);
bool HasLuaUndo();
QString LuaUndoPath();
// The steps on either side of luac, for LuaEditor and tests.
bool PrepareLuaEdit(const Entry &e, bool enabled, QByteArray *candidate, QString *error);
bool CommitLuaEdit(const Entry &e, const QByteArray &candidate, QString *error);
bool PrepareLuaUndo(QString *path, QByteArray *before, QByteArray *afterHash, QString *error);
bool CommitLuaUndo(const QString &path, const QByteArray &before, const QByteArray &afterHash, QString *error);

// The same edits with luac run as a child process on the event loop: the GUI
// never waits for it. One at a time; destroying the editor kills luac and
// writes nothing.
class LuaEditor : public QObject {
  Q_OBJECT
public:
  explicit LuaEditor(QObject *parent = nullptr);
  ~LuaEditor() override;
  bool Busy() const { return check_ != nullptr; }
  void SetEnabled(const Entry &e, bool enabled);
  void Undo();
  void Cancel();  // nothing is written; no Finished
signals:
  void Finished(bool ok, const QString &error);
private:
  void Check(const QByteArray &candidate, std::function<bool(QString *)> commit);
  void Done(bool ok, const QString &error);
  QProcess *check_ = nullptr;
  std::unique_ptr<QTemporaryFile> temp_;
  std::function<bool(QString *)> commit_;
  QTimer deadline_;
};

}  // namespace td::startup
