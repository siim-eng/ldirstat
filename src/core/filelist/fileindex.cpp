#include "fileindex.h"

#include <algorithm>
#include <memory>

#include "filesort.h"

namespace ldirstat {

namespace {

// Both growth and trimming can move millions of rows when scan totals are incomplete.
template<class T, bool kEnabled> bool reallocateRows(std::vector<T> &rows, size_t capacity, CancelPoll<kEnabled> &poll) {
    std::vector<T> replacement;
    replacement.reserve(capacity);
    const size_t slice = kEnabled ? kCancelCheckInterval : rows.size();
    for (size_t pos = 0; pos < rows.size(); pos += slice) {
        if (poll.cancelled()) return false;
        const size_t end = std::min(pos + slice, rows.size());
        replacement.insert(replacement.end(), rows.data() + pos, rows.data() + end);
    }
    rows.swap(replacement);
    return !poll.cancelled();
}

template<class T, bool kEnabled> bool append(std::vector<T> &rows, T value, CancelPoll<kEnabled> &poll) {
    if constexpr (kEnabled) {
        if (rows.size() == rows.capacity()) {
            const size_t capacity = std::max<size_t>(1, rows.size() * 2);
            if (!reallocateRows(rows, capacity, poll)) return false;
        }
    }
    rows.push_back(value);
    return true;
}

template<bool kEnabled> bool zeroFill(std::vector<uint32_t> &values, size_t count, CancelPoll<kEnabled> &poll) {
    values.reserve(count);
    while (values.size() < count) {
        if (poll.cancelled()) return false;
        values.resize(std::min(count, values.size() + kCancelCheckInterval));
    }
    return !poll.cancelled();
}

} // namespace

std::unique_ptr<FileIndex> FileIndex::build(const DirEntryStore &entries,
                                            const NameStore &names,
                                            EntryRef scanRoot,
                                            uint64_t generation,
                                            CancelTicket cancel) {
    if (cancel.cancelled() || !scanRoot.valid() || !entries[scanRoot].isDir()) return nullptr;

    std::unique_ptr<FileIndex> index(new FileIndex(generation));
    auto populate = [&](auto poll) {
        if (!index->collectRows(entries, scanRoot, poll)) return false;

        // Avoid retaining a nearly doubled file buffer for the lifetime of the scan.
        auto &files = index->files_;
        if (files.capacity() - files.size() > files.size() / 8 + 1024) {
            if (!reallocateRows(files, files.size(), poll)) return false;
        }
        return index->buildLookup(poll) && index->buildRanks(entries, names, cancel, poll);
    };
    const bool complete = cancel.enabled() ? populate(CancelPoll<true>(cancel)) : populate(CancelPoll<false>(cancel));
    // The owner can change the atomic ticket during the build.
    // cppcheck-suppress knownConditionTrueFalse
    if (!complete || cancel.cancelled()) return nullptr;
    return index;
}

template<bool kEnabled> bool FileIndex::collectRows(const DirEntryStore &entries, EntryRef scanRoot, CancelPoll<kEnabled> &poll) {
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

template<bool kEnabled> bool FileIndex::buildLookup(CancelPoll<kEnabled> &poll) {
    constexpr uint32_t buckets = 1u << 16;
    constexpr uint32_t mask = buckets - 1;
    std::vector<uint32_t> counts;
    if (!zeroFill(counts, 2 * buckets, poll)) return false;
    uint32_t *low = counts.data();
    uint32_t *high = low + buckets;
    lookup_.reserve(dirCount());
    for (uint32_t d = 0; d < dirCount(); ++d) {
        if (poll.charge(1)) return false;
        const uint32_t ref = dirRef(d).value;
        lookup_.push_back((uint64_t{ref} << 32) | d);
        ++low[ref & mask];
        ++high[ref >> 16];
    }

    // Exclusive offsets and forward scatters keep equal high halves ordered by the low half.
    for (uint32_t *offsets : {low, high}) {
        uint32_t next = 0;
        for (uint32_t i = 0; i < buckets; ++i) {
            if (poll.charge(1)) return false;
            const uint32_t count = offsets[i];
            offsets[i] = next;
            next += count;
        }
    }
    auto scratch = std::make_unique_for_overwrite<uint64_t[]>(dirCount());
    for (const uint64_t packed : lookup_) {
        if (poll.charge(1)) return false;
        scratch[low[(packed >> 32) & mask]++] = packed;
    }
    for (uint32_t i = 0; i < dirCount(); ++i) {
        if (poll.charge(1)) return false;
        const uint64_t packed = scratch[i];
        lookup_[high[packed >> 48]++] = packed;
    }
    return true;
}

template<bool kEnabled>
bool FileIndex::buildRanks(const DirEntryStore &entries,
                           const NameStore &names,
                           CancelTicket cancel,
                           CancelPoll<kEnabled> &poll) {
    std::vector<uint32_t> byName;
    if (!detail::sortDirsByName(entries, names, dirRows(), byName, cancel)) return false;

    // Accumulate offsets per parent in name order. Each sibling reserves its entire subtree,
    // so the stable grouping needs no second copy of the sorted directory list.
    std::vector<uint32_t> preceding;
    if (!zeroFill(preceding, dirCount(), poll) || !zeroFill(ranks_, dirCount(), poll)) return false;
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
           + lookup_.capacity() * sizeof(uint64_t) + ranks_.capacity() * sizeof(uint32_t);
}

uint32_t FileIndex::dirOfFile(uint32_t row) const {
    // Equal ends are empty directories. The owner is the first direct range ending strictly after row.
    const auto owner = std::upper_bound(dirs_.begin(), dirs_.end(), row, [](uint32_t file, const DirRow &dir) {
        return file < dir.directFileEnd;
    });
    return static_cast<uint32_t>(owner - dirs_.begin());
}

std::optional<uint32_t> FileIndex::dirIndexOf(EntryRef ref) const {
    const auto found = std::lower_bound(lookup_.begin(), lookup_.end(), uint64_t{ref.value} << 32);
    if (found == lookup_.end() || (*found >> 32) != ref.value) return std::nullopt;
    return static_cast<uint32_t>(*found);
}

FileIndex::RowRange FileIndex::rowsUnder(uint32_t d, ListMode mode) const {
    if (d >= dirCount()) return {};
    const DirRow &row = dirs_[d];
    if (mode == ListMode::Directories) return {d + 1, row.dirEnd};
    return {row.fileBegin, row.fileEnd};
}

} // namespace ldirstat
