#pragma once

#include "direntry.h"
#include <vector>

namespace ldirstat {

class DirEntryStore;

// Sparse index of entries with direct scan problems.
struct ScanProblems {
    std::vector<EntryRef> refs;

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
void unlinkVanished(DirEntryStore &store, ScanProblems &parents);

} // namespace ldirstat
