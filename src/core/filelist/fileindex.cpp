#include "fileindex.h"

#include "filesort.h"

#include <algorithm>
#include <memory>

namespace ldirstat {

namespace {

// Runs body(begin, end) over [0, n) in slices of kCancelCheckInterval, checking the ticket before each.
template<bool kCancellable, typename Body> bool forEachPolledSlice(size_t n, CancelTicket cancel, const Body &body) {
    for (size_t begin = 0; begin < n;) {
        const size_t end = (!kCancellable || n - begin <= kCancelCheckInterval) ? n : begin + kCancelCheckInterval;
        if constexpr (kCancellable) {
            if (cancel.cancelled()) return false;
        }
        body(begin, end);
        begin = end;
    }
    return true;
}

// Two stable 16-bit counting passes over the ref half: the dir-index half is already ascending.
// The ticket is checked once per slice of kCancelCheckInterval keys, outside the inner loops. The scratch
// is not zero-filled, so nothing proportional to n runs before the first check.
template<bool kCancellable> bool sortDirLookup(std::vector<uint64_t> &keys, CancelTicket cancel) {
    constexpr uint32_t kDigits = 1u << 16u;
    const size_t n = keys.size();
    const std::unique_ptr<uint64_t[]> scratch = std::make_unique_for_overwrite<uint64_t[]>(n);
    std::vector<uint32_t> offsets(kDigits);
    auto forEachSlice = [&](auto &&body) {
        return forEachPolledSlice<kCancellable>(n, cancel, body);
    };
    // keys -> scratch on the low digit, scratch -> keys on the high digit.
    uint64_t *from = keys.data();
    uint64_t *to = scratch.get();
    for (const unsigned shift : {32u, 48u}) {
        std::fill(offsets.begin(), offsets.end(), 0);
        const bool counted = forEachSlice([&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i)
                ++offsets[(from[i] >> shift) & (kDigits - 1)];
        });
        if (!counted) return false;
        uint32_t sum = 0;
        for (uint32_t &offset : offsets) {
            const uint32_t count = offset;
            offset = sum;
            sum += count;
        }
        const bool scattered = forEachSlice([&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i)
                to[offsets[(from[i] >> shift) & (kDigits - 1)]++] = from[i];
        });
        if (!scattered) return false;
        std::swap(from, to);
    }
    return true;
}

// Appends the non-directory children from `child` on. kCheck: check the ticket every interval children.
template<bool kCheck>
bool appendDirectFiles(const DirEntryStore &entries, EntryRef child, std::vector<EntryRef> &files, CancelTicket cancel) {
    uint32_t sinceCheck = 0;
    while (child.valid()) {
        if constexpr (kCheck) {
            if (++sinceCheck == kCancelCheckInterval) {
                sinceCheck = 0;
                if (cancel.cancelled()) return false;
            }
        }
        const DirEntry &entry = entries[child];
        if (!entry.isDir()) files.push_back(child);
        child = entry.nextSibling;
    }
    return true;
}

// The first directory child from `child` on, or kNoEntry. Sets cancelled when the ticket fired.
template<bool kCheck>
EntryRef nextSubdirectory(const DirEntryStore &entries, EntryRef child, CancelTicket cancel, bool &cancelled) {
    uint32_t sinceCheck = 0;
    while (child.valid()) {
        if constexpr (kCheck) {
            if (++sinceCheck == kCancelCheckInterval) {
                sinceCheck = 0;
                if (cancel.cancelled()) {
                    cancelled = true;
                    return kNoEntry;
                }
            }
        }
        const DirEntry &entry = entries[child];
        if (entry.isDir()) return child;
        child = entry.nextSibling;
    }
    return kNoEntry;
}

} // namespace

std::unique_ptr<FileIndex> FileIndex::build(const DirEntryStore &entries,
                                            const NameStore &names,
                                            EntryRef scanRoot,
                                            uint64_t generation,
                                            CancelTicket cancel) {
    if (cancel.enabled()) return buildImpl<true>(entries, names, scanRoot, generation, cancel);
    return buildImpl<false>(entries, names, scanRoot, generation, cancel);
}

template<bool kCancellable>
std::unique_ptr<FileIndex> FileIndex::buildImpl(const DirEntryStore &entries,
                                                const NameStore &names,
                                                EntryRef scanRoot,
                                                uint64_t generation,
                                                CancelTicket cancel) {
    if (!scanRoot.valid() || !entries[scanRoot].isDir()) return nullptr;
    if (cancel.cancelled()) return nullptr;

    std::unique_ptr<FileIndex> index(new FileIndex());
    index->generation_ = generation;
    std::vector<EntryRef> &files = index->files_;
    std::vector<DirRow> &dirs = index->dirs_;

    // fileCount counts regular files only; symlinks and others usually add little on top.
    const DirEntry &rootEntry = entries[scanRoot];
    // Capped by the store size, in case the counts were not propagated.
    const size_t storeEntries = size_t(entries.pageCount()) * DirEntryStore::kEntriesPerPage;
    files.reserve(std::min(storeEntries, static_cast<size_t>(rootEntry.fileCount) + rootEntry.fileCount / 32 + 1024));
    dirs.reserve(std::min(storeEntries, static_cast<size_t>(rootEntry.dirCount) + 1));

    struct Frame {
        uint32_t dir = 0;
        EntryRef nextChild;         // next child to look at for a subdirectory
        bool checkChildren = false; // poll inside long sibling lists
    };
    std::vector<Frame> stack;

    // Count both directory entries and exits toward the poll interval so deep chains stay cancellable in both directions.
    // Wide directories also poll during sibling scans. Short scans rely on the outer poll to avoid
    // a per-child counter, which cost about 5% in filelistbench at 10 M files.
    auto enter = [&](EntryRef ref, uint32_t parentDir) __attribute__((always_inline)) {
        const DirEntry &dirEntry = entries[ref];
        const bool checkChildren = kCancellable && dirEntry.childCount >= kCancelCheckInterval;
        DirRow row;
        row.ref = ref;
        row.parentDir = parentDir;
        row.fileBegin = static_cast<uint32_t>(files.size());
        const bool appended = checkChildren ? appendDirectFiles<true>(entries, dirEntry.firstChild, files, cancel)
                                            : appendDirectFiles<false>(entries, dirEntry.firstChild, files, cancel);
        if (!appended) return false;
        row.directFileEnd = static_cast<uint32_t>(files.size());
        stack.push_back({static_cast<uint32_t>(dirs.size()), dirEntry.firstChild, checkChildren});
        dirs.push_back(row);
        return true;
    };

    if (!enter(scanRoot, kNoDir)) return nullptr;
    uint32_t stepsSinceCheck = 0;
    while (!stack.empty()) {
        if constexpr (kCancellable) {
            if (++stepsSinceCheck == kCancelCheckInterval) {
                stepsSinceCheck = 0;
                if (cancel.cancelled()) return nullptr;
            }
        }
        Frame &top = stack.back();
        bool cancelled = false;
        const EntryRef child = top.checkChildren ? nextSubdirectory<true>(entries, top.nextChild, cancel, cancelled)
                                                 : nextSubdirectory<false>(entries, top.nextChild, cancel, cancelled);
        if (cancelled) return nullptr;
        if (child.valid()) {
            top.nextChild = entries[child].nextSibling;
            const uint32_t parentDir = top.dir; // enter() may reallocate the stack
            if (!enter(child, parentDir)) return nullptr;
            continue;
        }
        DirRow &row = dirs[top.dir];
        row.fileEnd = static_cast<uint32_t>(files.size());
        row.dirEnd = static_cast<uint32_t>(dirs.size());
        stack.pop_back();
    }

    // Only when the root's fileCount underestimated the files (symlinks and others are not counted): the
    // push_back growth above and this shrink are the two copies of the file rows that are not polled.
    if (files.capacity() > files.size() + files.size() / 8 + 1024) {
        if (cancel.cancelled()) return nullptr;
        files.shrink_to_fit();
    }

    // Filled in polled slices: reserve() does not touch the memory, resize() would zero all of it first.
    std::vector<uint64_t> &lookup = index->dirLookup_;
    const auto dirCount = static_cast<uint32_t>(dirs.size());
    lookup.reserve(dirCount);
    for (uint32_t begin = 0; begin < dirCount;) {
        const uint32_t end =
            (!kCancellable || dirCount - begin <= kCancelCheckInterval) ? dirCount : begin + kCancelCheckInterval;
        if (cancel.cancelled()) return nullptr;
        for (uint32_t i = begin; i < end; ++i)
            lookup.push_back(static_cast<uint64_t>(dirs[i].ref.value) << 32u | i);
        begin = end;
    }
    if (!sortDirLookup<kCancellable>(lookup, cancel)) return nullptr;
    if (!index->computeDirRanks<kCancellable>(entries, names, cancel)) return nullptr;
    // A small tree finishes before its first periodic check.
    if (cancel.cancelled()) return nullptr;
    return index;
}

// Folder ranks in three O(D) steps after the name sort. The scratch (the sort's items and merge buffer,
// then three 4-byte arrays per directory) is freed before return.
template<bool kCancellable>
bool FileIndex::computeDirRanks(const DirEntryStore &entries, const NameStore &names, CancelTicket cancel) {
    const auto dirCount = static_cast<uint32_t>(dirs_.size());
    // a. Every directory but the root, by folded name; folded-equal names by directory index.
    std::vector<uint32_t> byName;
    if (!detail::sortDirsByName(entries, names, dirs_, byName, cancel)) return false;

    // b. Bucket by parent: a stable counting sort keeps each parent's children in name order. next[p + 1]
    // counts p's children; after the prefix sum next[p] is where they start.
    std::vector<uint32_t> next(size_t(dirCount) + 1, 0);
    const bool counted = forEachPolledSlice<kCancellable>(dirCount - 1, cancel, [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i)
            ++next[dirs_[i + 1].parentDir + 1];
    });
    if (!counted) return false;
    for (uint32_t p = 1; p <= dirCount; ++p)
        next[p] += next[p - 1];
    std::vector<uint32_t> children(dirCount - 1);
    const bool placed = forEachPolledSlice<kCancellable>(byName.size(), cancel, [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i)
            children[next[dirs_[byName[i]].parentDir]++] = byName[i];
    });
    if (!placed) return false;
    byName = {};
    next = {};

    // c. Hand out ranks in tree order. The children are grouped by ascending parent index, and a parent
    // precedes its children in preorder, so each group's parent is ranked before the group starts. The
    // first child ranks right after its parent; each next sibling after the previous sibling's subtree.
    dirRank_.resize(dirCount);
    dirRank_[0] = 0;
    uint32_t parent = kNoDir;
    uint32_t rank = 0;
    return forEachPolledSlice<kCancellable>(children.size(), cancel, [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            const uint32_t child = children[i];
            const uint32_t childParent = dirs_[child].parentDir;
            if (childParent != parent) {
                parent = childParent;
                rank = dirRank_[parent] + 1;
            }
            dirRank_[child] = rank;
            rank += dirs_[child].dirEnd - child;
        }
    });
}

uint32_t FileIndex::dirOfFile(uint32_t fileRow) const {
    const auto it =
        std::partition_point(dirs_.begin(), dirs_.end(), [fileRow](const DirRow &row) { return row.directFileEnd <= fileRow; });
    return static_cast<uint32_t>(it - dirs_.begin());
}

std::optional<uint32_t> FileIndex::dirIndexOf(EntryRef dir) const {
    const uint64_t key = static_cast<uint64_t>(dir.value) << 32u;
    const auto it = std::lower_bound(dirLookup_.begin(), dirLookup_.end(), key);
    if (it == dirLookup_.end() || (*it >> 32u) != dir.value) return std::nullopt;
    return static_cast<uint32_t>(*it);
}

FileIndex::RowRange FileIndex::rowsUnder(uint32_t rootDir, ListMode mode) const {
    if (rootDir >= dirs_.size()) return {};
    const DirRow &row = dirs_[rootDir];
    if (mode == ListMode::Files) return {row.fileBegin, row.fileEnd};
    return {rootDir + 1, row.dirEnd};
}

size_t FileIndex::memoryBytes() const {
    return sizeof(*this) + files_.capacity() * sizeof(EntryRef) + dirs_.capacity() * sizeof(DirRow)
           + dirLookup_.capacity() * sizeof(uint64_t) + dirRank_.capacity() * sizeof(uint32_t);
}

} // namespace ldirstat
