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

// Saves a scan to a gzip-compressed file in the ncdu JSON export format 1.2, with optional ld_* fields. Loads such
// files and those of ncdu and gdu.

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
    // Loading only. The file has hard links without a link count, or no sizes of directories (gdu leaves out both),
    // so totals can differ from those in the program that wrote it.
    bool hasForeignEstimates = false;
};

// Written by loadScan(), for a progress display on another thread.
struct LoadProgress {
    enum class Phase : uint8_t {
        Reading, // also adds up the totals
        Links,   // finds the links of each file and shares its size between them, if the file has no link counts
        Totals,  // corrects the totals of the directories with such links
        Sorting,
    };
    std::atomic<Phase> phase{Phase::Reading};
    std::atomic<uint64_t> bytesRead{0}; // of the file
    std::atomic<uint64_t> entries{0};   // updated in steps while reading
    std::atomic<uint64_t> done{0};      // links or directories of the phase, unused in the other phases
    std::atomic<uint64_t> total{0};

    void begin(Phase next, uint64_t count) {
        done = 0;
        total = count;
        phase = next;
    }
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

// Loads a file of LDirStat, ncdu or gdu, compressed by gzip or plain, from the current position of `fd` to its end.
// `out` must be new. It is only complete and valid if the result is Kind::None. Otherwise, discard it.
// The sibling order, the file types and all totals are as after a live scan. Owners and groups are not loaded.
// Uses one more thread to read the file and at most 8 workers to sort. `progress` must be new.
SavedScanError loadScan(int fd, LoadedScan &out, int workers, const std::stop_token &stop, LoadProgress &progress);

} // namespace ldirstat
