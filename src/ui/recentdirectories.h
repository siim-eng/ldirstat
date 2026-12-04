#pragma once

#include <QStringList>

class QSettings;

namespace ldirstat {

// The directories of the most recent finished scans, newest first, kept in the app settings
// (settingskeys::kRecentDirectories). A directory is listed once: scanning it again moves it to the front.
// Paths are compared after QDir::cleanPath(), so "/a/b/" and "/a/./b" are the same entry; symlinks are not
// resolved, so the list shows the path the user chose. The home directory and "/" are never listed, because
// the Welcome screen has buttons of their own for them.
//
// Each call rereads the file first, so two LDirStat processes don't drop each other's additions.
inline constexpr qsizetype kMaxRecentDirectories = 8;

// The stored list, cleaned up: absolute clean paths, no empty entries, duplicates, home or "/", at most
// kMaxRecentDirectories (a hand-edited file may hold anything).
QStringList recentDirectories(QSettings &settings);

// Moves path to the front, adding it if it is new, and drops the oldest entries past the limit.
// Home and "/" are ignored.
void addRecentDirectory(QSettings &settings, const QString &path);

void removeRecentDirectory(QSettings &settings, const QString &path);
void clearRecentDirectories(QSettings &settings);

} // namespace ldirstat
