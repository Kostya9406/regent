#include "core/Startup.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTextStream>
#include <QTemporaryFile>

#include <mutex>

namespace td::startup {

namespace {

QString UserDir() {
  return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/autostart";
}

QStringList SystemDirs() {
  QStringList dirs;
  QString xdg = qEnvironmentVariable("XDG_CONFIG_DIRS", "/etc/xdg");
  for (const QString &d : xdg.split(':', Qt::SkipEmptyParts)) dirs << d + "/autostart";
  return dirs;
}

// Reads the [Desktop Entry] group only; localized keys are ignored.
QMap<QString, QString> ReadEntry(const QString &path) {
  QMap<QString, QString> m;
  QFile f(path);
  if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return m;
  bool inGroup = false;
  QTextStream in(&f);
  while (!in.atEnd()) {
    QString l = in.readLine().trimmed();
    if (l.startsWith('[')) {
      inGroup = l == "[Desktop Entry]";
      continue;
    }
    if (!inGroup || l.startsWith('#')) continue;
    int eq = l.indexOf('=');
    if (eq > 0) m.insert(l.left(eq).trimmed(), l.mid(eq + 1).trimmed());
  }
  return m;
}

bool IsTrue(const QString &v) { return v.compare("true", Qt::CaseInsensitive) == 0; }

// Rewrites `keys` inside [Desktop Entry] of `text`, appending missing ones.
QString WithKeys(const QString &text, const QMap<QString, QString> &keys) {
  QStringList lines = text.split('\n');
  QMap<QString, QString> pending = keys;
  int groupEnd = -1;
  bool inGroup = false;
  for (int i = 0; i < lines.size(); ++i) {
    QString t = lines[i].trimmed();
    if (t.startsWith('[')) {
      if (inGroup && groupEnd < 0) groupEnd = i;
      inGroup = t == "[Desktop Entry]";
      continue;
    }
    if (!inGroup) continue;
    int eq = t.indexOf('=');
    if (eq <= 0) continue;
    QString k = t.left(eq).trimmed();
    if (pending.contains(k)) lines[i] = k + '=' + pending.take(k);
  }
  if (groupEnd < 0) {
    groupEnd = int(lines.size());
    while (groupEnd > 0 && lines[groupEnd - 1].trimmed().isEmpty()) --groupEnd;
  }
  for (auto it = pending.cbegin(); it != pending.cend(); ++it) lines.insert(groupEnd++, it.key() + '=' + it.value());
  return lines.join('\n');
}

}  // namespace

namespace {
const QString kOff = QStringLiteral("-- [regent off] ");

QString UserLua() { return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/hypr/autostart.lua"; }
QString OmarchyLua() { return QStringLiteral("/usr/share/omarchy/default/hypr/autostart.lua"); }

QByteArray Hash(const QByteArray &bytes) {
  return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

// ---- Recognising a call, without running any Lua.

struct Call {
  QString command;
  bool candidate = false;  // looks like one of ours: listed, editable or not
  bool editable = false;
  QString reason;          // why not editable
};
void Space(const QString &s, int *p) {
  while (*p < s.size() && (s[*p] == ' ' || s[*p] == '\t' || s[*p] == '\r')) ++*p;
}
bool Word(const QString &s, int *p, const QString &word) {
  Space(s, p);
  if (!s.mid(*p).startsWith(word)) return false;
  *p += word.size();
  return true;
}
// A short string with only simple escapes; anything cleverer is not ours to rewrite.
bool Literal(const QString &s, int *p, QString *value) {
  Space(s, p);
  if (*p >= s.size() || (s[*p] != '"' && s[*p] != '\'')) return false;
  const QChar quote = s[(*p)++];
  while (*p < s.size()) {
    QChar ch = s[(*p)++];
    if (ch == quote) return true;
    if (ch == '\\') {
      if (*p >= s.size()) return false;
      ch = s[(*p)++];
      if (ch == '\n' || ch == '\r' || ch.isDigit() || ch == 'x' || ch == 'u' || ch == 'z') return false;
      if (ch == 'n') ch = '\n';
      else if (ch == 't') ch = '\t';
      else if (ch != '\\' && ch != '"' && ch != '\'') return false;
    }
    *value += ch;
  }
  return false;
}
// o.launch_on_start("…"), hl.exec_cmd("…") or hl.exec_cmd(o.launch("…")), alone on its line.
Call ParseCall(const QString &s) {
  Call result;
  int p = 0;
  bool exec = false;
  if (!Word(s, &p, "o.launch_on_start")) {
    p = 0;
    if (!Word(s, &p, "hl.exec_cmd")) return result;
    exec = true;
  }
  result.candidate = true;
  if (!Word(s, &p, "(")) { result.reason = QObject::tr("Unsupported Lua call"); return result; }
  Space(s, &p);
  const bool nested = exec && s.mid(p).startsWith("o.launch");
  if (nested && (!Word(s, &p, "o.launch") || !Word(s, &p, "("))) {
    result.reason = QObject::tr("Unsupported nested call"); return result;
  }
  if (!Literal(s, &p, &result.command)) {
    result.reason = QObject::tr("The command is not a plain one-line string"); return result;
  }
  if (!Word(s, &p, ")") || (nested && !Word(s, &p, ")"))) {
    result.reason = QObject::tr("The call continues on another line or takes more arguments"); return result;
  }
  Space(s, &p);
  if (p < s.size() && !s.mid(p).startsWith("--")) {
    result.reason = QObject::tr("Other code shares this line"); return result;
  }
  result.editable = true;
  return result;
}

// Where Lua's lexer stands between lines: in code, in a long bracket
// ([[…]], --[==[…]==]) or in a short string continued by \ or \z.
struct LexState {
  enum class Mode { Code, Long, Short, ShortSkip } mode = Mode::Code;
  QString close;  // Long: the closing bracket
  QChar quote;    // Short
  bool Clean() const { return mode == Mode::Code; }
};
// [=*[ at i: the long bracket's level, or -1.
int LongBracket(const QString &s, int i) {
  if (i >= s.size() || s[i] != '[') return -1;
  int j = i + 1;
  while (j < s.size() && s[j] == '=') ++j;
  return j < s.size() && s[j] == '[' ? j - i - 1 : -1;
}
// Advances over one line (without its '\n'). *bracket: a long bracket opened or closed here.
void LexLine(const QString &line, LexState *state, bool *bracket) {
  QString s = line;
  if (s.endsWith('\r')) s.chop(1);
  using Mode = LexState::Mode;
  bool continued = false;
  for (int i = 0; i < s.size();) {
    switch (state->mode) {
      case Mode::Long: {
        const int end = s.indexOf(state->close, i);
        *bracket = true;
        if (end < 0) return;
        i = end + int(state->close.size());
        state->mode = Mode::Code;
        break;
      }
      case Mode::ShortSkip:
        if (s[i].isSpace()) ++i;
        else state->mode = Mode::Short;
        break;
      case Mode::Short:
        if (s[i] == '\\') {
          if (i + 1 >= s.size()) { continued = true; i = int(s.size()); }  // the string goes on
          else if (s[i + 1] == 'z') { state->mode = Mode::ShortSkip; i += 2; }
          else i += 2;
        } else {
          if (s[i] == state->quote) state->mode = Mode::Code;
          ++i;
        }
        break;
      case Mode::Code: {
        if (s[i] == '"' || s[i] == '\'') {
          state->mode = Mode::Short;
          state->quote = s[i++];
          break;
        }
        const bool comment = s.mid(i, 2) == QLatin1String("--");
        const int at = comment ? i + 2 : i;
        if (const int level = LongBracket(s, at); level >= 0) {
          state->mode = Mode::Long;
          state->close = ']' + QString(level, '=') + ']';
          *bracket = true;
          i = at + level + 2;
          break;
        }
        if (comment) return;  // a line comment: the rest of the line
        ++i;
        break;
      }
    }
  }
  // An unfinished short string ends at the newline (Lua rejects it; luac will say so).
  if (state->mode == Mode::Short && !continued) state->mode = Mode::Code;
}

void AddHyprland(const QString &path, bool user, QVector<Entry> *out) {
  QFile f(path);
  if (!f.open(QIODevice::ReadOnly)) return;  // bytes as they are: CRLF stays CRLF
  const QByteArray bytes = f.readAll();
  const QByteArray fingerprint = Hash(bytes);
  const QList<QByteArray> raw = bytes.split('\n');
  LexState state;
  for (int i = 0; i < raw.size(); ++i) {
    const QString line = QString::fromUtf8(raw[i]);
    const bool clean = state.Clean();
    bool bracket = false;
    LexLine(line, &state, &bracket);
    if (!clean) continue;  // inside a long comment or string: not code
    QString body = line.trimmed();
    const bool disabled = body.startsWith(kOff.trimmed());
    if (disabled) body = body.mid(kOff.trimmed().size()).trimmed();
    Call call = ParseCall(body);
    if (!call.candidate) continue;
    // Commenting a line out, or back in, must change nothing but that line:
    // the line must leave the lexer as it found it, both ways, and no long
    // bracket may start or end on it (--[[ would swallow the lines below).
    LexState alone;
    bool bodyBracket = false;
    LexLine(body, &alone, &bodyBracket);
    if (call.editable && (bracket || bodyBracket || !alone.Clean() || !state.Clean())) {
      call.editable = false;
      call.reason = QObject::tr("A long comment or string starts or ends on this line");
    }
    Entry e;
    e.source = Entry::Source::Hyprland;
    e.id = QString("%1:%2").arg(path).arg(i + 1);
    e.exec = call.command.isEmpty() ? body : call.command;
    // A readable name: without a leading "sleep N &&" or shell substitutions.
    QString name = e.exec;
    static const QRegularExpression sleepFirst("^sleep\\s+[0-9.]+\\s*&&\\s*");
    name.remove(sleepFirst);
    for (const QString &cut : {QStringLiteral("$("), QStringLiteral("|"), QStringLiteral("&&"), QStringLiteral(";")})
      if (int at = name.indexOf(cut); at > 0) name = name.left(at);
    name = name.trimmed();
    e.name = name.size() > 48 ? name.left(47) + "…" : name;
    e.path = path;
    e.user = user;
    e.enabled = !disabled;
    e.line = i;
    e.lineText = line;
    e.editable = user && call.editable;
    e.reason = !user ? QObject::tr("Omarchy's startup is read-only") : call.editable ? QString() : call.reason;
    e.fingerprint = fingerprint;
    e.comment = user ? QObject::tr("Your Hyprland autostart, line %1").arg(i + 1)
                     : QObject::tr("Omarchy's own startup, line %1: change it with an override in your autostart.lua").arg(i + 1);
    *out << e;
  }
}

// ---- Writing: validated, fingerprinted, one undo step.

// Edits and undos of autostart.lua, from any thread, take turns at the
// read-compare-write step, so neither can slip between another's check and write.
std::mutex &CommitLock() {
  static std::mutex lock;
  return lock;
}

bool ReadAll(const QString &path, QByteArray *bytes, QString *error) {
  QFile f(path);
  if (!f.open(QIODevice::ReadOnly)) {
    *error = QObject::tr("Cannot read %1: %2").arg(path, f.errorString());
    return false;
  }
  *bytes = f.readAll();
  return true;
}

bool AtomicWrite(const QString &path, const QByteArray &bytes, QString *error) {
  QSaveFile out(path);
  if (!out.open(QIODevice::WriteOnly) || out.write(bytes) != bytes.size() || !out.commit()) {
    *error = QObject::tr("Cannot write %1: %2. The file was left as it was.").arg(path, out.errorString());
    return false;
  }
  return true;
}

struct UndoRecord {
  QString path;
  QByteArray before, afterHash;
};
bool ReadUndo(UndoRecord *record, QString *error) {
  QFile file(LuaUndoPath());
  if (!file.open(QIODevice::ReadOnly)) {
    *error = QObject::tr("There is no saved startup change to undo.");
    return false;
  }
  const QJsonObject json = QJsonDocument::fromJson(file.read(16 * 1024 * 1024)).object();
  record->path = json.value("path").toString();
  record->before = QByteArray::fromBase64(json.value("before").toString().toLatin1());
  record->afterHash = json.value("afterHash").toString().toLatin1();
  if (record->path.isEmpty() || record->afterHash.isEmpty() || !json.contains("before")) {
    *error = QObject::tr("The saved startup change at %1 is damaged; nothing was undone.").arg(LuaUndoPath());
    return false;
  }
  return true;
}

constexpr int kLuacDeadlineMs = 3000;

QString LuacFailure(QProcess &check) {
  const QString why = QString::fromUtf8(check.readAllStandardError()).trimmed();
  return QObject::tr("The change would leave autostart.lua invalid, so it was not written: %1")
      .arg(why.isEmpty() ? QObject::tr("luac exited with code %1").arg(check.exitCode()) : why.section('\n', 0, 2));
}
QString LuacMissing(const QString &why) {
  return QObject::tr("Editing autostart.lua needs luac (package lua) to check the result; it could not run: %1. "
                     "Nothing was changed.").arg(why);
}

// Blocking: for SetEnabled/UndoLuaEdit. The page uses LuaEditor instead.
bool ValidateLua(const QByteArray &candidate, QString *error) {
  QTemporaryFile temp(QDir::tempPath() + "/regent-lua-XXXXXX.lua");
  if (!temp.open() || temp.write(candidate) != candidate.size() || !temp.flush()) {
    *error = QObject::tr("Could not prepare a temporary Lua file. Nothing was changed.");
    return false;
  }
  QDeadlineTimer deadline(kLuacDeadlineMs);
  QProcess check;
  check.start("luac", {"-p", temp.fileName()});
  if (!check.waitForStarted(int(deadline.remainingTime()))) {
    *error = LuacMissing(check.errorString());
    return false;
  }
  if (!check.waitForFinished(int(qMax<qint64>(0, deadline.remainingTime())))) {
    check.kill();
    check.waitForFinished(1000);
    *error = QObject::tr("luac took longer than 3 seconds; nothing was changed.");
    return false;
  }
  if (check.exitStatus() != QProcess::NormalExit || check.exitCode() != 0) {
    *error = LuacFailure(check);
    return false;
  }
  return true;
}
}  // namespace

QString HyprlandCommand(const QString &line, bool *disabled) {
  QString t = line.trimmed();
  *disabled = t.startsWith(kOff.trimmed());
  if (*disabled) t = t.mid(kOff.trimmed().size()).trimmed();
  if (t.startsWith("--")) return {};
  const Call call = ParseCall(t);
  return call.editable ? call.command.trimmed() : QString();
}

QString LuaUndoPath() {
  return QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) + "/regent/autostart-undo.json";
}

bool HasLuaUndo() { return QFileInfo::exists(LuaUndoPath()); }

bool PrepareLuaEdit(const Entry &e, bool enabled, QByteArray *candidate, QString *error) {
  if (e.source != Entry::Source::Hyprland || !e.user || !e.editable) {
    *error = e.reason.isEmpty() ? QObject::tr("This startup entry is read-only.") : e.reason;
    return false;
  }
  QByteArray original;
  if (!ReadAll(e.path, &original, error)) return false;
  if (Hash(original) != e.fingerprint) {
    *error = QObject::tr("%1 changed since it was listed. Reload and try again.").arg(e.path);
    return false;
  }
  QList<QByteArray> lines = original.split('\n');
  if (e.line < 0 || e.line >= lines.size() || QString::fromUtf8(lines[e.line]) != e.lineText) {
    *error = QObject::tr("The startup line changed. Reload and try again.");
    return false;
  }
  QByteArray &line = lines[e.line];
  qsizetype indent = 0;
  while (indent < line.size() && (line[indent] == ' ' || line[indent] == '\t')) ++indent;
  const QByteArray marker = kOff.toUtf8();
  const bool off = line.mid(indent).startsWith(marker);
  if (enabled == off) {
    if (enabled) line.remove(indent, marker.size());
    else line.insert(indent, marker);
  }
  *candidate = lines.join('\n');
  return true;
}

bool CommitLuaEdit(const Entry &e, const QByteArray &candidate, QString *error) {
  std::lock_guard guard(CommitLock());
  QByteArray original;
  if (!ReadAll(e.path, &original, error)) return false;
  if (Hash(original) != e.fingerprint) {
    *error = QObject::tr("%1 changed while the change was being checked. Nothing was written; reload and try again.")
                 .arg(e.path);
    return false;
  }
  // The undo step is safe on disk before the file changes, or the file does not change.
  const QString backup = LuaUndoPath();
  const QString dir = QFileInfo(backup).absolutePath();
  const bool created = !QFileInfo::exists(dir);
  if (!QDir().mkpath(dir)) {
    *error = QObject::tr("Cannot create %1 for the undo backup. Nothing was written.").arg(dir);
    return false;
  }
  if (created) QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
  const QJsonObject record{{"path", e.path}, {"before", QString::fromLatin1(original.toBase64())},
                           {"afterHash", QString::fromLatin1(Hash(candidate))}};
  QSaveFile save(backup);
  if (!save.open(QIODevice::WriteOnly) ||
      !save.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) ||
      save.write(QJsonDocument(record).toJson(QJsonDocument::Compact)) < 0 || !save.commit()) {
    *error = QObject::tr("Cannot save the undo backup at %1: %2. Nothing was written.").arg(backup, save.errorString());
    return false;
  }
  return AtomicWrite(e.path, candidate, error);
}

bool PrepareLuaUndo(QString *path, QByteArray *before, QByteArray *afterHash, QString *error) {
  UndoRecord record;
  if (!ReadUndo(&record, error)) return false;
  QByteArray current;
  if (!ReadAll(record.path, &current, error)) return false;
  if (Hash(current) != record.afterHash) {
    *error = QObject::tr("%1 changed since Regent edited it. Undo would overwrite that change, so it was refused.")
                 .arg(record.path);
    return false;
  }
  *path = record.path;
  *before = record.before;
  *afterHash = record.afterHash;
  return true;
}

bool CommitLuaUndo(const QString &path, const QByteArray &before, const QByteArray &afterHash, QString *error) {
  std::lock_guard guard(CommitLock());
  QByteArray current;
  if (!ReadAll(path, &current, error)) return false;
  // Checked again here, after luac: an editor may have saved meanwhile.
  if (Hash(current) != afterHash) {
    *error = QObject::tr("%1 changed while the undo was being checked. Nothing was written.").arg(path);
    return false;
  }
  if (!AtomicWrite(path, before, error)) return false;  // the backup stays for another try
  QFile::remove(LuaUndoPath());
  return true;
}

bool UndoLuaEdit(QString *error) {
  QString path;
  QByteArray before, afterHash;
  return PrepareLuaUndo(&path, &before, &afterHash, error) && ValidateLua(before, error) &&
         CommitLuaUndo(path, before, afterHash, error);
}

// ---- LuaEditor: the same steps, with luac run asynchronously.

LuaEditor::LuaEditor(QObject *parent) : QObject(parent) {}

LuaEditor::~LuaEditor() { Cancel(); }

void LuaEditor::Cancel() {
  if (!check_) return;
  QProcess *check = std::exchange(check_, nullptr);
  check->disconnect(this);
  if (check->state() == QProcess::NotRunning) {
    check->deleteLater();  // Cancel may run inside the process's own signal
  } else {
    // Never waited for: let go, it deletes itself once SIGKILL has taken effect.
    check->kill();
    check->setParent(nullptr);
    connect(check, &QProcess::finished, check, &QObject::deleteLater);
  }
  temp_.reset();
  deadline_.stop();
  commit_ = {};
}

void LuaEditor::SetEnabled(const Entry &e, bool enabled) {
  QString error;
  QByteArray candidate;
  if (Busy()) return Done(false, tr("Another startup change is still being checked."));
  if (!PrepareLuaEdit(e, enabled, &candidate, &error)) return Done(false, error);
  Check(candidate, [e, candidate](QString *error) { return CommitLuaEdit(e, candidate, error); });
}

void LuaEditor::Undo() {
  QString path, error;
  QByteArray before, afterHash;
  if (Busy()) return Done(false, tr("Another startup change is still being checked."));
  if (!PrepareLuaUndo(&path, &before, &afterHash, &error)) return Done(false, error);
  Check(before, [path, before, afterHash](QString *error) { return CommitLuaUndo(path, before, afterHash, error); });
}

void LuaEditor::Check(const QByteArray &candidate, std::function<bool(QString *)> commit) {
  temp_ = std::make_unique<QTemporaryFile>(QDir::tempPath() + "/regent-lua-XXXXXX.lua");
  if (!temp_->open() || temp_->write(candidate) != candidate.size() || !temp_->flush()) {
    temp_.reset();
    return Done(false, tr("Could not prepare a temporary Lua file. Nothing was changed."));
  }
  commit_ = std::move(commit);
  check_ = new QProcess(this);
  connect(check_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart) return;
    const QString why = check_->errorString();
    Cancel();
    Done(false, LuacMissing(why));
  });
  connect(check_, &QProcess::finished, this, [this] {
    QProcess *check = std::exchange(check_, nullptr);
    deadline_.stop();
    temp_.reset();
    auto commit = std::exchange(commit_, {});
    check->deleteLater();
    if (check->exitStatus() != QProcess::NormalExit || check->exitCode() != 0) return Done(false, LuacFailure(*check));
    QString error;
    const bool ok = commit(&error);
    Done(ok, error);
  });
  deadline_.setSingleShot(true);
  deadline_.disconnect(this);
  connect(&deadline_, &QTimer::timeout, this, [this] {
    Cancel();
    Done(false, tr("luac took longer than 3 seconds; nothing was changed."));
  });
  deadline_.start(kLuacDeadlineMs);  // one deadline for starting and finishing
  check_->start("luac", {"-p", temp_->fileName()});
}

void LuaEditor::Done(bool ok, const QString &error) { emit Finished(ok, error); }

QVector<Entry> List() {
  QVector<Entry> hyprland;
  AddHyprland(UserLua(), true, &hyprland);
  AddHyprland(OmarchyLua(), false, &hyprland);
  QMap<QString, QString> effective;  // id -> path; user dir wins
  for (const QString &dir : SystemDirs())
    for (const QString &f : QDir(dir).entryList({"*.desktop"}, QDir::Files))
      if (!effective.contains(f)) effective.insert(f, dir + '/' + f);
  for (const QString &f : QDir(UserDir()).entryList({"*.desktop"}, QDir::Files)) effective.insert(f, UserDir() + '/' + f);

  QVector<Entry> out = hyprland;
  QMap<QString, QString> systemPaths;
  for (const QString &dir : SystemDirs())
    for (const QString &f : QDir(dir).entryList({"*.desktop"}, QDir::Files))
      if (!systemPaths.contains(f)) systemPaths.insert(f, dir + '/' + f);
  for (auto it = effective.cbegin(); it != effective.cend(); ++it) {
    QMap<QString, QString> m = ReadEntry(it.value());
    // A mask (user file without Exec) keeps the system entry's name and command.
    if (!m.contains("Exec") && systemPaths.contains(it.key())) {
      QMap<QString, QString> sys = ReadEntry(systemPaths.value(it.key()));
      for (auto k = sys.cbegin(); k != sys.cend(); ++k)
        if (!m.contains(k.key())) m.insert(k.key(), k.value());
    }
    Entry e;
    e.id = it.key();
    e.path = it.value();
    e.user = e.path.startsWith(UserDir());
    e.name = m.value("Name", e.id);
    e.exec = m.value("Exec");
    e.comment = m.value("Comment");
    e.onlyShowIn = m.value("OnlyShowIn");
    e.enabled = !IsTrue(m.value("Hidden")) && m.value("X-GNOME-Autostart-enabled", "true") != "false";
    out << e;
  }
  return out;
}

bool SetEnabled(const Entry &e, bool enabled, QString *error) {
  if (e.source == Entry::Source::Hyprland) {
    QByteArray candidate;
    return PrepareLuaEdit(e, enabled, &candidate, error) &&
           ValidateLua(candidate, error) && CommitLuaEdit(e, candidate, error);
  }
  QDir().mkpath(UserDir());
  QString target = UserDir() + '/' + e.id;
  QString system;
  for (const QString &dir : SystemDirs())
    if (system.isEmpty() && QFileInfo::exists(dir + '/' + e.id)) system = dir + '/' + e.id;

  // A user file without Exec is only a mask over the system entry (GNOME Tweaks
  // writes those). Enabling then means removing the mask, not editing it.
  if (enabled && e.user && !system.isEmpty() && !ReadEntry(e.path).contains("Exec")) {
    if (!QFile::remove(e.path)) {
      *error = QObject::tr("%1 could not be removed").arg(e.path);
      return false;
    }
    QMap<QString, QString> sys = ReadEntry(system);
    bool systemEnabled = !IsTrue(sys.value("Hidden")) && sys.value("X-GNOME-Autostart-enabled", "true") != "false";
    if (systemEnabled) return true;
    // The system entry is off itself: fall through and write an enabled user copy of it.
  }

  // Edit the user copy when there is one, otherwise start from the system file.
  QString source = e.user && QFileInfo::exists(e.path) ? e.path : (system.isEmpty() ? e.path : system);
  QFile src(source);
  if (!src.open(QIODevice::ReadOnly | QIODevice::Text)) {
    *error = QObject::tr("%1 could not be read").arg(source);
    return false;
  }
  QString text = QString::fromUtf8(src.readAll());
  src.close();
  QMap<QString, QString> keys{{"Hidden", enabled ? "false" : "true"}};
  if (ReadEntry(source).contains("X-GNOME-Autostart-enabled")) keys.insert("X-GNOME-Autostart-enabled", enabled ? "true" : "false");
  QSaveFile out(target);
  if (!out.open(QIODevice::WriteOnly | QIODevice::Text)) {
    *error = QObject::tr("%1 could not be written").arg(target);
    return false;
  }
  out.write(WithKeys(text, keys).toUtf8());
  if (!out.commit()) {
    *error = QObject::tr("%1 could not be written").arg(target);
    return false;
  }
  return true;
}

}  // namespace td::startup
