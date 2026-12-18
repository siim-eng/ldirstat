#pragma once

#include "direntry.h"
#include <vector>

namespace ldirstat {

class DirEntryStore;

// Sparse index of entries with direct scan problems.
struct ScanProblems {
    std::vector<EntryRef> refs;

    void add(EntryRef ref);
    void record(DirEntry &entry, EntryRef ref, ScanProblem problem, int error = 0);
    void merge(ScanProblems other);
    void prune(const DirEntryStore &store, EntryRef root);
};

struct WorkerProblems {
    ScanProblems direct;
    std::vector<EntryRef> vanishedParents;
};

// Run only after all workers join, before directory bytes reach the ancestors.
void unlinkVanished(DirEntryStore &store, std::vector<EntryRef> &parents);

} // namespace ldirstat
