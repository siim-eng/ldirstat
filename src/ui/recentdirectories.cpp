#include "recentdirectories.h"
#include "appsettings.h"

#include <QDir>
#include <QFileInfo>
#include <QSettings>

namespace ldirstat {

namespace {

QString normalizedPath(const QString &path) {
    if (path.isEmpty()) return {};
    return QDir::cleanPath(QDir(path).absolutePath());
}

// Home and "/" have their own Open Home and Open Root buttons on the Welcome screen, so they are not listed.
// A directory given on the command line arrives as its canonical path, which differs from $HOME when home is
// reached through a symlink (/home -> /var/home on Fedora Atomic), so both spellings of home are left out.
QStringList directoriesWithOwnButton() {
    const QString home = normalizedPath(QDir::homePath());
    QStringList result{QStringLiteral("/"), home};
    const QString canonicalHome = QFileInfo(home).canonicalFilePath();
    if (!canonicalHome.isEmpty() && canonicalHome != home) result.append(canonicalHome);
    return result;
}

// Cleans every path and keeps the first occurrence of each, up to kMaxRecentDirectories.
QStringList normalizedList(const QStringList &paths) {
    const QStringList excluded = directoriesWithOwnButton();
    QStringList result;
    result.reserve(kMaxRecentDirectories);
    for (const QString &path : paths) {
        const QString clean = normalizedPath(path);
        if (clean.isEmpty() || excluded.contains(clean) || result.contains(clean)) continue;
        result.append(clean);
        if (result.size() == kMaxRecentDirectories) break;
    }
    return result;
}

void store(QSettings &settings, const QStringList &paths) {
    // The whole list is one key, so a write replaces it at once and never interleaves with another process.
    if (paths.isEmpty())
        settings.remove(settingskeys::kRecentDirectories);
    else
        settings.setValue(settingskeys::kRecentDirectories, paths);
    settings.sync();
}

} // namespace

QStringList recentDirectories(QSettings &settings) {
    settings.sync(); // pick up what another LDirStat process saved
    return normalizedList(settings.value(settingskeys::kRecentDirectories).toStringList());
}

void addRecentDirectory(QSettings &settings, const QString &path) {
    if (path.isEmpty()) return;
    QStringList paths = recentDirectories(settings);
    paths.prepend(path);
    store(settings, normalizedList(paths)); // drops the older copy of path and the entry past the limit
}

void removeRecentDirectory(QSettings &settings, const QString &path) {
    QStringList paths = recentDirectories(settings);
    if (paths.removeAll(normalizedPath(path)) > 0) store(settings, paths);
}

void clearRecentDirectories(QSettings &settings) {
    store(settings, {});
}

} // namespace ldirstat
