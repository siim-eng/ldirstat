#pragma once

#include <QString>

namespace ldirstat {

// The path argument of the command line: a directory to scan, or a saved scan to open.
struct StartupPath {
    QString path; // canonical. Empty if there is an error.
    bool isDirectory = false;
    QString error;
};

// Does not read the file, so it can still turn out not to be a saved scan.
StartupPath checkStartupPath(const QString &arg);

} // namespace ldirstat
