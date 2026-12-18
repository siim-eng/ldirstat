#pragma once

#include "direntry.h"
#include <vector>

namespace ldirstat {

class DirEntryStore;

// Sparse, best-effort index. The flags on the entries remain authoritative even
// when this index cannot grow (in particular, when a scan runs out of pages).
struct ScanProblems {
    std::vector<EntryRef> refs;
    bool complete = true;

    void add(EntryRef ref);
    void merge(ScanProblems other);
    void prune(const DirEntryStore &store, EntryRef root);
};

struct WorkerProblems {
    ScanProblems direct;
    ScanProblems vanishedParents;

    void record(DirEntry &entry, EntryRef ref, uint8_t flag, int error = 0);
};

// Run only after all workers join, before directory bytes reach the ancestors.
void unlinkVanished(DirEntryStore &store, EntryRef root, ScanProblems &parents);

} // namespace ldirstat
