#include "core/DiskScan.h"

#include <QObject>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace td::diskscan {

QString Dir::Path() const {
  if (!parent) return name;
  QString p = parent->Path();
  return p.endsWith('/') ? p + name : p + '/' + name;
}

QString CategoryName(int c) {
  switch (c) {
    case Media: return QObject::tr("Media");
    case Documents: return QObject::tr("Documents");
    case Code: return QObject::tr("Code");
    case Archives: return QObject::tr("Archives");
    case Applications: return QObject::tr("Applications");
    case System: return QObject::tr("System");
    default: return QObject::tr("Other");
  }
}

Category CategoryOf(const char *name) {
  const char *dot = std::strrchr(name, '.');
  if (!dot || dot == name) return Other;
  char ext[12];
  size_t n = std::strlen(dot + 1);
  if (n == 0 || n >= sizeof ext) return Other;
  for (size_t i = 0; i <= n; ++i) ext[i] = char(std::tolower(static_cast<unsigned char>(dot[1 + i])));
  static const std::pair<const char *, Category> table[] = {
      {"jpg", Media}, {"jpeg", Media}, {"png", Media}, {"gif", Media}, {"webp", Media}, {"heic", Media},
      {"svg", Media}, {"bmp", Media}, {"tif", Media}, {"tiff", Media}, {"raw", Media}, {"dng", Media},
      {"cr2", Media}, {"nef", Media}, {"psd", Media}, {"mp3", Media}, {"flac", Media}, {"ogg", Media},
      {"opus", Media}, {"wav", Media}, {"m4a", Media}, {"aac", Media}, {"mp4", Media}, {"mkv", Media},
      {"webm", Media}, {"mov", Media}, {"avi", Media}, {"m4v", Media},
      {"pdf", Documents}, {"doc", Documents}, {"docx", Documents}, {"odt", Documents}, {"xls", Documents},
      {"xlsx", Documents}, {"ods", Documents}, {"ppt", Documents}, {"pptx", Documents}, {"odp", Documents},
      {"txt", Documents}, {"md", Documents}, {"epub", Documents}, {"csv", Documents}, {"rtf", Documents},
      {"c", Code}, {"h", Code}, {"cpp", Code}, {"hpp", Code}, {"cc", Code}, {"rs", Code}, {"go", Code},
      {"py", Code}, {"js", Code}, {"ts", Code}, {"tsx", Code}, {"jsx", Code}, {"java", Code}, {"kt", Code},
      {"qml", Code}, {"sh", Code}, {"rb", Code}, {"lua", Code}, {"json", Code}, {"toml", Code}, {"yaml", Code},
      {"yml", Code}, {"html", Code}, {"css", Code}, {"sql", Code}, {"o", Code}, {"pyc", Code},
      {"zip", Archives}, {"tar", Archives}, {"gz", Archives}, {"xz", Archives}, {"zst", Archives},
      {"bz2", Archives}, {"7z", Archives}, {"rar", Archives}, {"iso", Archives}, {"img", Archives},
      {"deb", Applications}, {"rpm", Applications}, {"appimage", Applications}, {"apk", Applications},
      {"exe", Applications}, {"msi", Applications}, {"jar", Applications}, {"flatpak", Applications},
      {"so", System}, {"ko", System}, {"a", System}, {"log", System}, {"cache", System}, {"db", System},
      {"sqlite", System}, {"sqlite3", System}, {"tmp", System}, {"swp", System}, {"lock", System},
  };
  for (const auto &[e, c] : table)
    if (std::strcmp(e, ext) == 0) return c;
  return Other;
}

}  // namespace td::diskscan
