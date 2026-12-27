#pragma once

#include <atomic>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <utility>

#include "direntrystore.h"
#include "namestore.h"
#include "scanproblems.h"

// Saves a scan to a gzip-compressed file in the ncdu JSON export format 1.2, with optional ld_* fields.

namespace ldirstat {

struct SavedScanError {
    enum class Kind : uint8_t {
        None,
        Cancelled,
        Io,
        Truncated,
        Damaged, // invalid data in the file, or in the tree to save
        NotAScan,
        OtherVersion,
        TooLarge,
    };
    Kind kind = Kind::None;
    int systemError = 0; // errno, for Io
    uint64_t offset = 0; // loading only: byte in the uncompressed data, or in the file for a gzip header or trailer
};

struct SavedScanInfo {
    std::string program; // saveScan() ignores this and writes "ldirstat"
    std::string version;
    int64_t scannedAt = 0;  // Unix seconds, 0 if unknown
    int64_t exportedAt = 0; // Unix seconds, 0 if unknown
    bool modifiedAfterScan = false;
    bool hasForeignEstimates = false; // loading only
};

struct LoadedScan {
    DirEntryStore entries;
    NameStore names;
    EntryRef root;
    ScanProblems problems;
    SavedScanInfo info;
};

// Writes the tree below `root` to `fd` and flushes it to the disk. The caller owns `fd` and discards the file
// unless the result is Kind::None. The stores must not change until this returns.
// `devices` holds the device numbers of `root` and of continued mounts, as in Scanner::devices().
// Uses at most 8 workers.
// The counters are increased while the file is written, for a progress display.
SavedScanError saveScan(int fd,
                        const DirEntryStore &entries,
                        const NameStore &names,
                        EntryRef root,
                        std::span<const std::pair<EntryRef, uint64_t>> devices,
                        const SavedScanInfo &info,
                        int workers,
                        const std::stop_token &stop,
                        std::atomic<uint64_t> &entriesWritten,
                        std::atomic<uint64_t> &bytesWritten);

// Not implemented yet.
SavedScanError loadScan(int fd, LoadedScan &out, int workers, const std::stop_token &stop, std::atomic<uint64_t> &bytesRead);

} // namespace ldirstat
