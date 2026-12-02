#include "fileindex.h"

#include <algorithm>
#include <memory>

namespace ldirstat {

namespace {

// Two stable 16-bit counting passes over the ref half: the dir-index half is already ascending.
// The ticket is checked once per slice of kCancelCheckInterval keys, outside the inner loops. The scratch
// is not zero-filled, so nothing proportional to n runs before the first check.
template<bool kCancellable> bool sortDirLookup(std::vector<uint64_t> &keys, CancelTicket cancel) {
    constexpr uint32_t kDigits = 1u << 16u;
    const size_t n = keys.size();
    const std::unique_ptr<uint64_t[]> scratch = std::make_unique_for_overwrite<uint64_t[]>(n);
    std::vector<uint32_t> offsets(kDigits);
    auto forEachSlice = [&](auto &&body) {
        for (size_t begin = 0; begin < n;) {
            const size_t end = (!kCancellable || n - begin <= kCancelCheckInterval) ? n : begin + kCancelCheckInterval;
            if constexpr (kCancellable) {
                if (cancel.cancelled()) return false;
            }
            body(begin, end);
            begin = end;
        }
        return true;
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
                                            EntryRef scanRoot,
                                            uint64_t generation,
                                            CancelTicket cancel) {
    if (cancel.enabled()) return buildImpl<true>(entries, scanRoot, generation, cancel);
    return buildImpl<false>(entries, scanRoot, generation, cancel);
}

template<bool kCancellable>
std::unique_ptr<FileIndex> FileIndex::buildImpl(const DirEntryStore &entries,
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
        bool checkChildren = false; // more children than one check interval
    };
    std::vector<Frame> stack;

    // Checks: once per kCancelCheckInterval DFS steps (a step enters or leaves one directory, so a deep
    // chain is polled on the way down too), and inside the child loops of directories with at least
    // kCancelCheckInterval children, so at most about 64 * 64 child visits pass between two loads of the
    // ticket. Measured at 10 M files (bench/filelistbench): a counter in the common short child loops cost
    // about 5 % of the build, a check inside enter() about 3 %, and this layout (with enter() forced
    // inline) stays within noise of the unchecked build.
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
    // A small tree finishes before its first periodic check.
    if (cancel.cancelled()) return nullptr;
    return index;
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
           + dirLookup_.capacity() * sizeof(uint64_t);
}

} // namespace ldirstat
