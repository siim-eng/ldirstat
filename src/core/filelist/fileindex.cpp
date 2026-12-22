#include "fileindex.h"

#include <algorithm>
#include <memory>

#include "fileparallel.h"
#include "filesort.h"

namespace ldirstat {

namespace {

// Both growth and trimming can move millions of rows when scan totals are incomplete.
template<class T> bool reallocateRows(std::vector<T> &rows, size_t capacity, CancelPoll &poll) {
    std::vector<T> replacement;
    replacement.reserve(capacity);
    if (!detail::appendRows(replacement, rows, poll)) return false;
    rows.swap(replacement);
    return !poll.cancelled();
}

template<class T> bool append(std::vector<T> &rows, T value, CancelPoll &poll) {
    if (rows.size() == rows.capacity()) {
        const size_t capacity = std::max<size_t>(1, rows.size() * 2);
        if (!reallocateRows(rows, capacity, poll)) return false;
    }
    rows.push_back(value);
    return true;
}

} // namespace

std::unique_ptr<FileIndex> FileIndex::build(const DirEntryStore &entries,
                                            const NameStore &names,
                                            EntryRef scanRoot,
                                            CancelTicket cancel) {
    if (cancel.cancelled() || !scanRoot.valid() || !entries[scanRoot].isDir()) return nullptr;

    std::unique_ptr<FileIndex> index(new FileIndex);
    CancelPoll poll(cancel);
    if (!index->collectRows(entries, scanRoot, poll)) return nullptr;

    // Avoid retaining a nearly doubled file buffer for the lifetime of the scan.
    auto &files = index->files_;
    if (files.capacity() - files.size() > files.size() / 8 + 1024) {
        if (!reallocateRows(files, files.size(), poll)) return nullptr;
    }
    if (!index->buildRanks(entries, names, cancel, poll)) return nullptr;
    // The owner can change the atomic ticket during the build.
    // cppcheck-suppress knownConditionTrueFalse
    if (cancel.cancelled()) return nullptr;
    return index;
}

bool FileIndex::collectRows(const DirEntryStore &entries, EntryRef scanRoot, CancelPoll &poll) {
    const DirEntry &root = entries[scanRoot];
    const uint64_t capacity = uint64_t{entries.pageCount()} * DirEntryStore::kEntriesPerPage;
    dirs_.reserve(std::min(capacity, uint64_t{root.dirCount} + 1));
    // The scan counts only regular files. Leave room for links and other entries.
    files_.reserve(std::min(capacity, uint64_t{root.fileCount} + root.fileCount / 32 + 1024));

    // Each open directory owns a slice of pending children in sibling order. Indices survive stack growth.
    struct Frame {
        uint32_t dir;
        uint32_t first;
        uint32_t next;
    };
    std::vector<Frame> stack;
    std::vector<EntryRef> pending;
    auto enter = [&](EntryRef ref, uint32_t parent) {
        const auto first = static_cast<uint32_t>(pending.size());
        const Frame frame{dirCount(), first, first};
        DirRow row{ref, parent, fileCount()};
        for (EntryRef child = entries[ref].firstChild; child.valid();) {
            if (poll.charge(1)) return false;
            const DirEntry &entry = entries[child];
            if (!append(entry.isDir() ? pending : files_, child, poll)) return false;
            child = entry.nextSibling;
        }
        row.directFileEnd = fileCount();
        return append(dirs_, row, poll) && append(stack, frame, poll);
    };

    if (!enter(scanRoot, kNoDir)) return false;
    while (!stack.empty()) {
        if (poll.charge(1)) return false;
        Frame &frame = stack.back();
        if (frame.next < pending.size()) {
            const EntryRef child = pending[frame.next++];
            if (!enter(child, frame.dir)) return false;
            continue;
        }
        DirRow &row = dirs_[frame.dir];
        row.fileEnd = fileCount();
        row.dirEnd = dirCount();
        pending.resize(frame.first);
        stack.pop_back();
    }
    return true;
}

bool FileIndex::buildRanks(const DirEntryStore &entries, const NameStore &names, CancelTicket cancel, CancelPoll &poll) {
    std::vector<uint32_t> byName;
    if (!detail::sortDirsByName(entries, names, dirRows(), byName, cancel)) return false;

    // Accumulate offsets per parent in name order. Each sibling reserves its entire subtree,
    // so the stable grouping needs no second copy of the sorted directory list.
    std::vector<uint32_t> preceding;
    if (!detail::allocateRows(preceding, dirCount(), cancel) || !detail::allocateRows(ranks_, dirCount(), cancel)) return false;
    for (const uint32_t d : byName) {
        if (poll.charge(1)) return false;
        const DirRow &row = dirs_[d];
        uint32_t &before = preceding[row.parentDir];
        ranks_[d] = 1 + before;
        before += row.dirEnd - d;
    }

    // Preorder guarantees that the parent's rank is already absolute. Root remains zero.
    for (uint32_t d = 1; d < dirCount(); ++d) {
        if (poll.charge(1)) return false;
        ranks_[d] += ranks_[dirs_[d].parentDir];
    }
    return true;
}

size_t FileIndex::memoryBytes() const {
    return sizeof(*this) + files_.capacity() * sizeof(EntryRef) + dirs_.capacity() * sizeof(DirRow)
           + ranks_.capacity() * sizeof(uint32_t);
}

uint32_t FileIndex::dirOfFile(uint32_t row) const {
    // Equal ends are empty directories. The owner is the first direct range ending strictly after row.
    const auto owner = std::upper_bound(dirs_.begin(), dirs_.end(), row, [](uint32_t file, const DirRow &dir) {
        return file < dir.directFileEnd;
    });
    return static_cast<uint32_t>(owner - dirs_.begin());
}

std::optional<uint32_t> FileIndex::dirIndexOf(EntryRef ref) const {
    const auto found = std::ranges::find(dirs_, ref, &DirRow::ref);
    if (found == dirs_.end()) return std::nullopt;
    return static_cast<uint32_t>(found - dirs_.begin());
}

FileIndex::RowRange FileIndex::rowsUnder(uint32_t d) const {
    if (d >= dirCount()) return {};
    return {dirs_[d].fileBegin, dirs_[d].fileEnd};
}

} // namespace ldirstat
