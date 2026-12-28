#pragma once

#include "savedscan/savedscan.h"

#include <QString>

#include <cstdint>
#include <functional>

namespace ldirstat {

// "ldirstat-<last part of the path>-<date of the scan>.json.gz"
QString suggestedScanFileName(const QString &scanPath, int64_t scannedAt);

// Completes a file name that lacks ".json.gz".
QString withScanFileSuffix(const QString &path);

// The message for a failed save to `path`. Empty if there was no error, or for a stop by the user.
QString saveErrorMessage(const QString &path, const SavedScanError &error);

struct ScanFileTarget {
    QString path;
    bool replace = false; // the user agreed to replace the file that exists there
};

// Saves what `write` writes to the file descriptor. Only the owner can read the file.
// Calls `beginPublish` once, when the complete file is on the disk but does not have its name yet. It returns false to
// discard the file. After it returned true, the save can no longer be stopped.
// If nothing is saved, an existing file stays as it was and no other file is left behind.
// Returns the message for an error, or an empty string. Can run on any thread.
QString writeScanFile(const ScanFileTarget &target,
                      const std::function<SavedScanError(int fd)> &write,
                      const std::function<bool()> &beginPublish);

} // namespace ldirstat
