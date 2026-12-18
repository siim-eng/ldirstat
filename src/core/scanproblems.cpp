#include "scanproblems.h"

#include "direntrystore.h"
#include <algorithm>
#include <new>
#include <utility>

namespace ldirstat {

void ScanProblems::add(EntryRef ref) {
    if (!complete) return;
    try {
        refs.push_back(ref);
    } catch (const std::bad_alloc &) {
        complete = false;
    }
}

void ScanProblems::merge(ScanProblems other) {
    if (!complete) return;
    complete = other.complete;
    if (refs.empty()) {
        refs = std::move(other.refs);
    } else {
        try {
            refs.insert(refs.end(), other.refs.begin(), other.refs.end());
        } catch (const std::bad_alloc &) {
            complete = false;
        }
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

void WorkerProblems::record(DirEntry &entry, EntryRef ref, uint8_t flag, int error) {
    entry.flags |= flag;
    entry.scanErrno = static_cast<uint16_t>(error);
    direct.add(ref);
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

void unlinkVanished(DirEntryStore &store, EntryRef root, ScanProblems &parents) {
    if (parents.complete) {
        auto &refs = parents.refs;
        std::sort(refs.begin(), refs.end(), [](EntryRef a, EntryRef b) { return a.value < b.value; });
        refs.erase(std::unique(refs.begin(), refs.end()), refs.end());
        for (EntryRef ref : refs)
            unlinkChildren(store, ref);
        return;
    }

    // No scratch memory left. Follow parent links without allocating a stack.
    EntryRef ref = root;
    for (;;) {
        if (store[ref].firstChild.valid()) {
            unlinkChildren(store, ref);
            if (store[ref].firstChild.valid()) {
                ref = store[ref].firstChild;
                continue;
            }
        }
        while (ref != root && !store[ref].nextSibling.valid())
            ref = store[ref].parent;
        if (ref == root) return;
        ref = store[ref].nextSibling;
    }
}

} // namespace ldirstat
