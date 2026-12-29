#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <sys/types.h>

#include "direntrystore.h"
#include "dirworkqueue.h"
#include "namestore.h"
#include "scanproblems.h"

namespace ldirstat {

// Multi-threaded directory scanner using SYS_getdents64.
// Workers take directories from a shared DirWorkQueue, enumerate entries,
// and push discovered subdirs back as a batch. Worker threads are started
// and joined inside each scan(), continueScan() and sortBySize() call.
class Scanner {
public:
    Scanner(DirEntryStore &entryStore, NameStore &nameStore);
    ~Scanner();

    // Blocks until scan completes or stop() is called.
    // Returns the EntryRef of the root directory, or kNoEntry when rootPath can't be opened as a directory.
    EntryRef scan(const std::string &rootPath, int workerCount);
    bool continueScan(EntryRef root, int workerCount);
    void commitContinueScan(EntryRef root);
    void revertContinueScan(EntryRef root);

    // Published problems are stable between scans. Prune after a batch of removals.
    const ScanProblems &problems() const { return publishedProblems_; }
    void pruneProblems(EntryRef root) { publishedProblems_.prune(entryStore_, root); }

    // Unix time when the displayed tree's scan() started. Continuations keep it. 0 while scanning and after a
    // failed or stopped scan.
    int64_t startedAt() const { return startedAt_; }
    // Device number of the scan root, followed by each committed continued mount. Other scanned directories
    // are on the device of their nearest listed ancestor. A file can still be on another device (a bind-mounted
    // file, or overlayfs), which is not recorded. Entries removed from the tree stay listed.
    const std::vector<std::pair<EntryRef, uint64_t>> &devices() const { return devices_; }

    // Forget everything recorded about the displayed tree. Call it before clearing the stores.
    void clearResults();
    // Publish the problems of a loaded tree instead of the results of the last scan. Call it when the stores hold
    // that tree. References to problems() stay valid.
    void adoptProblems(ScanProblems problems) noexcept;
    int rootError() const { return rootError_; }

    // Signals all workers to stop. Can be called from any thread.
    void stop();

    bool stopped() const { return stop_.load(std::memory_order_acquire); }
    // True when the last scan() or continueScan() ran out of entry pages (DirEntryStore::kMaxPages
    // or ENOMEM). The tree holds what was scanned up to then, with consistent totals; it is not
    // reported as stopped().
    bool truncated() const { return truncated_.load(std::memory_order_relaxed); }
    uint64_t filesScanned() const { return filesScanned_.load(std::memory_order_relaxed); }
    uint64_t dirsScanned() const { return dirsScanned_.load(std::memory_order_relaxed); }

    // Single-threaded post-scan pass. Propagates fileCount, dirCount,
    // size from child directories up to their parents within the scanned subtree.
    void propagate(EntryRef root);

    // Sort each directory's children by allocatedSize (descending, stable for ties).
    // Workers each take one pre-assigned slice from the current-pass tree snapshot.
    void sortBySize(int workerCount);

private:
    // Per-worker scratch state, reused for every directory the worker scans.
    struct WorkerCtx {
        WorkerCtx(DirEntryStore::AppendCursor entries, NameStore::AppendCursor names, WorkerProblems &workerProblems);

        WorkerProblems &problems;

        std::vector<char> getdentsBuf;
        std::vector<EntryRef> subdirBatch;
        std::vector<EntryRef> pathChain;
        std::vector<char> pathBuf;
        DirEntryStore::AppendCursor entryCursor;
        NameStore::AppendCursor nameCursor;
    };

    void runScanWorkers(EntryRef root,
                        int workerCount,
                        std::vector<DirEntryStore::AppendCursor> entryCursors,
                        std::vector<NameStore::AppendCursor> nameCursors);
    void finalizeScan(EntryRef root, std::vector<WorkerProblems> &workerProblems);
    void workerLoop(WorkerCtx &ctx);
    void scanDir(EntryRef dirRef, WorkerCtx &ctx);
    void buildPath(EntryRef ref, std::vector<EntryRef> &chain, std::vector<char> &pathBuf);
    void resetRuntimeState();
    void stopTruncated();

    DirEntryStore &entryStore_;
    NameStore &nameStore_;

    // Errors in the displayed tree. A new full scan clears them; a continuation preserves them until commit.
    ScanProblems publishedProblems_;
    // Errors from the in-flight scan. Published on full-scan success; merged on continuation commit or discarded on revert.
    ScanProblems pendingProblems_;
    // Snapshot of the original mount point, restored if continuation fails or is cancelled.
    DirEntry savedMount_{};
    int rootError_ = 0;
    dev_t rootDev_ = 0; // device of the running scan or continuation, until it is committed
    std::vector<std::pair<EntryRef, uint64_t>> devices_;
    int64_t startedAt_ = 0;
    EntryRef scanRoot_ = kNoEntry;

    std::atomic<bool> stop_{false};          // polled by workers
    std::atomic<bool> stopRequested_{false}; // stop() was called
    std::atomic<bool> truncated_{false};
    std::atomic<uint64_t> filesScanned_{0};
    std::atomic<uint64_t> dirsScanned_{0};

    DirWorkQueue queue_{stop_};
};

} // namespace ldirstat
