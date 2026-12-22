#include "direntrystore.h"

#include <algorithm>
#include <functional>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

namespace ldirstat {
namespace {

struct RemovedTotals {
    uint64_t allocated = 0;
    uint64_t apparent = 0;
    uint32_t files = 0;
};

struct ShrunkDirectory {
    uint64_t size = 0;
    EntryRef ref;
    uint32_t order = 0;
};

// Only shrunk directories can be out of order. They originally preceded every
// unchanged sibling of their new size, so insert them before ties.
void mergeShrunk(DirEntryStore &store, DirEntry &dir, std::vector<ShrunkDirectory> &shrunk) {
    std::ranges::sort(shrunk, [](const ShrunkDirectory &a, const ShrunkDirectory &b) {
        return a.size != b.size ? a.size > b.size : a.order < b.order;
    });
    EntryRef *link = &dir.firstChild;
    for (const auto &item : shrunk) {
        while (link->valid() && store[*link].allocatedSize > item.size)
            link = &store[*link].nextSibling;
        store[item.ref].nextSibling = *link;
        *link = item.ref;
        link = &store[item.ref].nextSibling;
    }
}

} // namespace

void DirEntryStore::removeFiles(std::span<const EntryRef> refs) {
    const auto isTarget = [this](EntryRef ref) {
        if (!ref.valid()) return false;
        const DirEntry &entry = (*this)[ref];
        return entry.parent.valid() && (entry.isFile() || entry.type == EntryType::Symlink);
    };
    if (refs.size() == 1) {
        if (isTarget(refs.front())) remove(refs.front());
        return;
    }

    // Append each new path parent-first, stopping at the first shared ancestor.
    // Reversing the result visits children before parents without recursion.
    std::unordered_map<uint32_t, RemovedTotals> totals;
    std::vector<EntryRef> dirs;
    size_t maxChildren = 0;
    for (EntryRef ref : refs) {
        if (!isTarget(ref)) continue;
        const auto start = dirs.size();
        for (EntryRef dir = (*this)[ref].parent; dir.valid(); dir = (*this)[dir].parent) {
            if (!totals.try_emplace(dir.value).second) break;
            dirs.push_back(dir);
            maxChildren = std::max<size_t>(maxChildren, (*this)[dir].childCount);
        }
        std::ranges::reverse(std::span(dirs).subspan(start));
    }

    // Finish allocating scratch before touching the tree. Clearing parent marks
    // targets in place, so duplicates need no extra storage or accounting.
    std::vector<ShrunkDirectory> shrunk;
    shrunk.reserve(std::min(maxChildren, dirs.size()));
    for (EntryRef ref : refs)
        if (isTarget(ref)) (*this)[ref].parent = kNoEntry;

    for (EntryRef ref : std::views::reverse(dirs)) {
        DirEntry &dir = (*this)[ref];
        auto &removed = totals.at(ref.value);
        shrunk.clear();
        dir.flags &= static_cast<uint8_t>(~DirEntry::kIncompleteSubtreeFlag);
        EntryRef *link = &dir.firstChild;
        while (link->valid()) {
            DirEntry &child = (*this)[*link];
            if (!child.parent.valid()) {
                removed.allocated += child.allocatedSize;
                removed.apparent += apparentContribution(child);
                removed.files += child.isFile();
                --dir.childCount;
                *link = child.nextSibling;
                child.nextSibling = kNoEntry;
                continue;
            }

            if (child.hasIncompleteTotal()) dir.flags |= DirEntry::kIncompleteSubtreeFlag;
            const auto it = child.isDir() ? totals.find(link->value) : totals.end();
            if (it != totals.end()) {
                const auto &delta = it->second;
                removed.allocated += delta.allocated;
                removed.apparent += delta.apparent;
                removed.files += delta.files;
                if (delta.allocated != 0) {
                    shrunk.push_back({child.allocatedSize, *link, static_cast<uint32_t>(shrunk.size())});
                    *link = child.nextSibling;
                    continue;
                }
            }
            link = &child.nextSibling;
        }
        dir.allocatedSize -= removed.allocated;
        dir.apparentSize -= removed.apparent;
        dir.fileCount -= removed.files;
        mergeShrunk(*this, dir, shrunk);
    }
}

void DirEntryStore::updateHardLinks(std::span<const HardLinks> files) {
    std::unordered_set<uint32_t> dirs;
    for (const HardLinks &file : files) {
        DirEntry &entry = (*this)[file.ref];
        if (!entry.parent.valid() || !entry.isFile() || file.count == 0 || file.count == entry.hardLinks) continue;
        const uint64_t oldAllocated = entry.allocatedSize;
        const uint64_t oldApparent = apparentContribution(entry);
        entry.hardLinks = file.count;
        entry.allocatedSize = file.allocatedBytes / file.count;
        for (EntryRef dir = entry.parent; dir.valid(); dir = (*this)[dir].parent) {
            DirEntry &ancestor = (*this)[dir];
            ancestor.allocatedSize += entry.allocatedSize - oldAllocated; // wraps correctly for a smaller share
            ancestor.apparentSize += apparentContribution(entry) - oldApparent;
            dirs.insert(dir.value);
        }
    }

    std::vector<EntryRef> children;
    for (const uint32_t value : dirs) {
        DirEntry &dir = (*this)[EntryRef{value}];
        children.clear();
        for (EntryRef child = dir.firstChild; child.valid(); child = (*this)[child].nextSibling)
            children.push_back(child);
        std::ranges::stable_sort(children, std::greater{}, [this](EntryRef child) { return (*this)[child].allocatedSize; });
        EntryRef *link = &dir.firstChild;
        for (const EntryRef child : children) {
            *link = child;
            link = &(*this)[child].nextSibling;
        }
        *link = kNoEntry;
    }
}

} // namespace ldirstat
