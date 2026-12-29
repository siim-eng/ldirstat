#include "startuppath.h"

#include <QFileInfo>

namespace ldirstat {

StartupPath checkStartupPath(const QString &arg) {
    const QFileInfo info(arg);
    // Not absoluteFilePath(): it removes ".." without following the link before it, which can lead to another file.
    const QString path = info.canonicalFilePath();
    if (path.isEmpty()) return {.error = QStringLiteral("%1: no such file or directory").arg(arg)};
    if (info.isDir()) return {.path = path, .isDirectory = true};
    if (info.isFile()) return {.path = path};
    return {.error = QStringLiteral("%1: not a directory or a saved scan").arg(arg)};
}

} // namespace ldirstat
