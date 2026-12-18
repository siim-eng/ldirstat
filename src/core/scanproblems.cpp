#include "scanproblems.h"

#include "direntrystore.h"
#include <algorithm>
#include <cassert>
#include <utility>

namespace ldirstat {

void ScanProblems::add(EntryRef ref) {
    refs.push_back(ref);
}

void ScanProblems::record(DirEntry &entry, EntryRef ref, ScanProblem problem, int error) {
    assert(problem != ScanProblem::None && !entry.hasDirectProblem());
    entry.setScanProblem(problem);
    entry.scanErrno = static_cast<uint16_t>(error);
    add(ref);
}

void ScanProblems::merge(ScanProblems other) {
    if (refs.empty()) {
        refs = std::move(other.refs);
    } else {
        refs.insert(refs.end(), other.refs.begin(), other.refs.end());
    }
}

void ScanProblems::prune(const DirEntryStore &store, EntryRef root) {
    if (!store[root].hasIncompleteTotal()) {
        *this = {};
        return;
    }
    std::erase_if(refs, [&](EntryRef ref) {
        while (ref.valid() && ref != root)
            ref = store[ref].parent;
        return !ref.valid();
    });
}

namespace {

// remove() assumes a propagated tree. At this stage only the two direct
// counts and the sibling chain include the disappeared directory.
void unlinkChildren(DirEntryStore &store, EntryRef parent) {
    DirEntry &dir = store[parent];
    EntryRef *link = &dir.firstChild;
    while (link->valid()) {
        DirEntry &child = store[*link];
        if ((child.flags & DirEntry::kVanishedFlag) == 0) {
            link = &child.nextSibling;
            continue;
        }
        *link = child.nextSibling;
        child.parent = kNoEntry;
        child.nextSibling = kNoEntry;
        --dir.childCount;
        --dir.dirCount;
    }
}

} // namespace

void unlinkVanished(DirEntryStore &store, std::vector<EntryRef> &parents) {
    std::sort(parents.begin(), parents.end(), [](EntryRef a, EntryRef b) { return a.value < b.value; });
    parents.erase(std::unique(parents.begin(), parents.end()), parents.end());
    for (EntryRef ref : parents)
        unlinkChildren(store, ref);
}

} // namespace ldirstat
