#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <vector>

#include "cancelticket.h"
#include "dedup/filehash.h"
#include "direntrystore.h"
#include "namestore.h"

namespace ldirstat {

// Files that share their size with at least one other file. Owns everything findDuplicates() needs.
struct DedupCandidates {
    struct File {
        uint64_t size = 0;
        uint64_t pathOffset = 0; // null-terminated path in `paths`
        EntryRef ref;
    };
    std::vector<File> files; // tree order
    std::vector<char> paths;
    bool complete = false; // false if cancelled
};

enum class DedupStage : uint8_t {
    Identify,
    Sample,
    Hash, // includes Verify
    Done, // sent once, only when the run completes
};

struct DedupOptions {
    bool verifyBytes = false;
    int workers = 4; // 1 for HDDs, clamped to at least 1
};

// Counters restart at each stage. Identify counts paths. Later stages count copies, so hard links
// to one file count once.
struct DedupProgress {
    DedupStage stage = DedupStage::Identify;
    uint64_t filesDone = 0;
    uint64_t filesTotal = 0;
    uint64_t bytesDone = 0;
    uint64_t bytesTotal = 0;   // set for Hash, then fixed
    uint64_t filesSkipped = 0; // whole run: unreadable or changed paths
};
// Runs on a worker thread, one call at a time, and must return quickly.
using DedupProgressFn = std::function<void(const DedupProgress &)>;

struct DuplicateFile {
    EntryRef ref;
    uint32_t copy = 0;           // numbered from 0 in each group. Hard links share a copy number.
    uint32_t linkCount = 0;      // includes links outside the scan
    uint64_t allocatedBytes = 0; // whole inode, not a hard-link share
    FileIdentity identity;
};

struct DuplicateGroup {
    uint64_t size = 0;
    // Upper bound for keeping one copy. Excludes copies with links outside the scan.
    // Copies can also share blocks through reflinks or snapshots.
    uint64_t reclaimableBytes = 0;
    uint32_t firstFile = 0; // index into DedupResult::files
    uint32_t fileCount = 0;
    uint32_t copyCount = 0;
};

struct DedupResult {
    std::vector<DuplicateGroup> groups; // most reclaimable first
    std::vector<DuplicateFile> files;   // by group, then by copy
    uint64_t filesSkipped = 0;
    bool complete = false; // false if cancelled. Every returned group is finished either way.
};

// Reads the stores, which must stay unchanged during the call. Does no disk I/O.
// `root` is the scan root or any folder below it.
DedupCandidates collectDuplicateCandidates(const DirEntryStore &entries,
                                           const NameStore &names,
                                           EntryRef root,
                                           uint64_t minSize, // inclusive
                                           CancelTicket cancel = {});

// Never touches the stores. Blocks until done or cancelled. A read from a stalled network share
// cannot be interrupted, so run it on a thread that the caller can abandon.
DedupResult findDuplicates(DedupCandidates candidates,
                           const DedupOptions &options,
                           const DedupProgressFn &onProgress, // may be empty
                           CancelTicket cancel = {});

namespace detail {

struct DedupTestHooks {
    std::function<FileHash(FileHash)> mapHash; // replaces each computed hash, called on workers
    std::chrono::nanoseconds progressInterval = std::chrono::milliseconds(100);
};

DedupResult findDuplicates(DedupCandidates candidates,
                           const DedupOptions &options,
                           const DedupProgressFn &onProgress,
                           CancelTicket cancel,
                           const DedupTestHooks &hooks);

} // namespace detail
} // namespace ldirstat
