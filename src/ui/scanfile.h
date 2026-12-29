#pragma once

#include "jobprogressdialog.h"
#include "savedscan/savedscan.h"

#include <QString>

#include <atomic>
#include <cstdint>
#include <functional>
#include <stop_token>

namespace ldirstat {

struct ScanInfo;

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

struct ScanFileProgress {
    LoadProgress load;
    std::atomic<uint64_t> fileSize{0}; // 0 until the file is open
};

JobProgress describeLoad(const ScanFileProgress &progress);

// Loads the file at `path` as loadScan() does. Can run on any thread.
SavedScanError readScanFile(const QString &path,
                            LoadedScan &scan,
                            int workers,
                            const std::stop_token &stop,
                            ScanFileProgress &progress);

// The message for a failed load of `path`. Empty if there was no error, or for a stop by the user.
QString loadErrorMessage(const QString &path, const SavedScanError &error);

// Describe a loaded scan: one line for the banner, and rich text for its tooltip.
QString savedScanSummary(const ScanInfo &scan);
QString savedScanDetails(const ScanInfo &scan);

} // namespace ldirstat
