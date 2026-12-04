#include "filesort.h"

#include "fileparallel.h"
#include "filesortkeys.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <functional>
#include <memory>
#include <span>
#include <type_traits>

namespace ldirstat::detail {

namespace {

// Larger radix blocks save merge passes. Smaller comparison-sort blocks keep name sorts responsive to cancellation.
// Each merge pass pairs runs of equal width, except at the tail. kMergeTask divides a full pair's
// output size at every pass, so each task reads from just one pair, even in the final merge.
constexpr size_t kRadixBlock = size_t(1) << 16u;
constexpr size_t kSortBlock = size_t(1) << 14u;
constexpr size_t kMergeTask = size_t(1) << 14u;
constexpr size_t kGatherTask = size_t(1) << 14u;
static_assert(std::has_single_bit(kRadixBlock) && std::has_single_bit(kSortBlock) && std::has_single_bit(kMergeTask));
static_assert(kMergeTask <= 2 * kSortBlock && kMergeTask <= 2 * kRadixBlock);

// Trivial on purpose: make_unique_for_overwrite must not write the array (n items) before the gather can
// poll, so no field has a default initializer (EntryRef has one, hence the raw value).
struct KeyRow {
    // cppcheck-suppress uninitMemberVarNoCtor
    uint64_t key;
    // cppcheck-suppress uninitMemberVarNoCtor
    uint32_t row;
    // cppcheck-suppress uninitMemberVarNoCtor
    uint32_t ref; // Name sort: EntryRef::value of the entry, so ties skip the file row lookup
};
static_assert(sizeof(KeyRow) == 16);
static_assert(std::is_trivially_default_constructible_v<KeyRow>);

struct KeyRowLess {
    bool operator()(const KeyRow &a, const KeyRow &b) const { return a.key != b.key ? a.key < b.key : a.row < b.row; }
};

// Keys hold the first kTailFrom folded name bytes; ties compare the rest of the names.
template<bool kDescending, size_t kTailFrom = kNameTailFrom> struct NameLess {
    const DirEntryStore *entries;
    const NameStore *names;

    bool operator()(const KeyRow &a, const KeyRow &b) const {
        if (a.key != b.key) return a.key < b.key;
        const int c = compareFoldedTail(names->getUnlocked((*entries)[EntryRef{a.ref}].name),
                                        names->getUnlocked((*entries)[EntryRef{b.ref}].name),
                                        kTailFrom);
        if (c != 0) return kDescending ? c > 0 : c < 0;
        return a.row < b.row;
    }
};

// How many of the first k merged items come from a? The other k - result come from b.
// Breaking ties by row gives each output boundary a unique split.
template<typename Item, typename Less>
size_t coRank(const Item *a, size_t na, const Item *b, size_t nb, size_t k, const Less &less) {
    size_t lo = k > nb ? k - nb : 0;
    size_t hi = std::min(k, na);
    while (lo < hi) {
        const size_t i = lo + (hi - lo) / 2;
        if (less(a[i], b[k - i - 1]))
            lo = i + 1;
        else
            hi = i;
    }
    return lo;
}

template<bool kBranchless, typename Item, typename Out, typename Project, typename Less>
void mergeRuns(const Item *a,
               const Item *aEnd,
               const Item *b,
               const Item *bEnd,
               Out *out,
               const Project &project,
               const Less &less) {
    if constexpr (kBranchless) {
        // Random integer keys would mispredict about every other step.
        while (a != aEnd && b != bEnd) {
            const bool takeB = less(*b, *a);
            *out++ = project(takeB ? *b : *a);
            b += takeB;
            a += !takeB;
        }
    } else {
        // Name compares are expensive and often decided by the prefix key: keep the branch.
        while (a != aEnd && b != bEnd) {
            if (less(*b, *a))
                *out++ = project(*b++);
            else
                *out++ = project(*a++);
        }
    }
    while (a != aEnd)
        *out++ = project(*a++);
    while (b != bEnd)
        *out++ = project(*b++);
}

// LSD radix sort of packed keys, 8 bits per pass. Digits that are equal in every key are skipped.
// scratch holds n items. About 3x faster than std::sort on a 16K block.
void radixSortBlock(uint64_t *data, size_t n, uint64_t *scratch) {
    if (n < 2) return;
    uint64_t diff = 0;
    for (size_t i = 1; i < n; ++i)
        diff |= data[i] ^ data[0];
    std::array<unsigned, 8> live{};
    size_t liveCount = 0;
    for (unsigned shift = 0; shift < 64; shift += 8)
        if (((diff >> shift) & 0xFFu) != 0) live[liveCount++] = shift;
    if (liveCount == 0) return;

    std::array<std::array<uint32_t, 256>, 8> offsets{};
    for (size_t i = 0; i < n; ++i)
        for (size_t d = 0; d < liveCount; ++d)
            ++offsets[d][(data[i] >> live[d]) & 0xFFu];
    uint64_t *from = data;
    uint64_t *to = scratch;
    for (size_t d = 0; d < liveCount; ++d) {
        std::array<uint32_t, 256> &offset = offsets[d];
        uint32_t sum = 0;
        for (uint32_t &o : offset) {
            const uint32_t count = o;
            o = sum;
            sum += count;
        }
        const unsigned shift = live[d];
        for (size_t i = 0; i < n; ++i)
            to[offset[(from[i] >> shift) & 0xFFu]++] = from[i];
        std::swap(from, to);
    }
    if (from != data) std::copy(from, from + n, data);
}

// Packed keys compare as integers and use the radix sort; other items use std::sort.
template<typename Item, typename Less>
constexpr bool kRadixBlocks = std::is_same_v<Item, uint64_t> && std::is_same_v<Less, std::less<uint64_t>>;

// Sorts items[0, n) and writes rowOf(item) of the sorted order into `sorted`. prepare(begin, end) runs on
// each block right before the block is sorted. Releases `items` before it returns. Returns false when
// cancelled; `sorted` is then incomplete.
template<bool kCancellable, typename Item, typename Less, typename RowOf, typename Prepare>
bool sortItems(std::unique_ptr<Item[]> &items,
               size_t n,
               std::vector<uint32_t> &sorted,
               const Less &less,
               const RowOf &rowOf,
               const Prepare &prepare,
               uint32_t threads,
               CancelTicket cancel) {
    constexpr bool kRadix = kRadixBlocks<Item, Less>;
    constexpr bool kBranchless = kRadix || std::is_same_v<Less, KeyRowLess>;
    constexpr size_t kBlock = kRadix ? kRadixBlock : kSortBlock;
    const size_t blocks = (n + kBlock - 1) / kBlock;
    // One block of scratch per worker for the radix sort.
    const std::unique_ptr<Item[]> blockScratch =
        kRadix ? std::make_unique_for_overwrite<Item[]>(std::min(n, kBlock) * std::max<uint32_t>(threads, 1)) : nullptr;
    auto sortBlock = [&](Item *begin, Item *end, uint32_t worker) {
        if constexpr (kRadix)
            radixSortBlock(begin, static_cast<size_t>(end - begin), blockScratch.get() + size_t(worker) * std::min(n, kBlock));
        else
            std::sort(begin, end, less);
    };

    if (blocks <= 1) {
        prepare(0, n);
        sortBlock(items.get(), items.get() + n, 0);
        if (!allocateRows<kCancellable>(sorted, n, cancel)) return false;
        std::transform(items.get(), items.get() + n, sorted.begin(), rowOf);
        items.reset();
        return true;
    }

    Item *data = items.get();
    const bool sortedBlocks = runTasks<kCancellable>(threads, blocks, cancel, [&](size_t b, uint32_t worker) {
        const size_t begin = b * kBlock;
        const size_t end = std::min(n, begin + kBlock);
        prepare(begin, end);
        sortBlock(data + begin, data + end, worker);
        return true;
    });
    if (!sortedBlocks) return false;

    std::unique_ptr<Item[]> other = std::make_unique_for_overwrite<Item[]>(n);
    std::unique_ptr<Item[]> *src = &items;
    std::unique_ptr<Item[]> *dst = &other;
    const size_t tasks = (n + kMergeTask - 1) / kMergeTask;
    for (size_t width = kBlock; width < n; width *= 2) {
        const bool last = width * 2 >= n;
        if (last) {
            dst->reset(); // the last pass writes rows only
            if (!allocateRows<kCancellable>(sorted, n, cancel)) return false;
        }
        const Item *from = src->get();
        Item *to = dst->get();
        const bool merged = runTasks<kCancellable>(threads, tasks, cancel, [&](size_t t, uint32_t) {
            const size_t outBegin = t * kMergeTask;
            const size_t outEnd = std::min(n, outBegin + kMergeTask);
            const size_t pairBegin = outBegin / (2 * width) * (2 * width);
            const size_t mid = std::min(n, pairBegin + width);
            const size_t pairEnd = std::min(n, pairBegin + 2 * width);
            const Item *a = from + pairBegin;
            const Item *b = from + mid;
            const size_t na = mid - pairBegin;
            const size_t nb = pairEnd - mid;
            const size_t k0 = outBegin - pairBegin;
            const size_t k1 = outEnd - pairBegin;
            const size_t i0 = coRank(a, na, b, nb, k0, less);
            const size_t i1 = coRank(a, na, b, nb, k1, less);
            if (last)
                mergeRuns<kBranchless>(a + i0, a + i1, b + (k0 - i0), b + (k1 - i1), sorted.data() + outBegin, rowOf, less);
            else
                mergeRuns<kBranchless>(a + i0, a + i1, b + (k0 - i0), b + (k1 - i1), to + outBegin, std::identity{}, less);
            return true;
        });
        if (!merged) return false;
        std::swap(src, dst);
    }
    items.reset();
    other.reset();
    return true;
}

// Finds the directory of each file row for one gather task. Rows mostly arrive in preorder, so the
// directory of the previous row is a good start: a row in it or past it costs O(1) or O(log gap). Any
// other row (a re-sort from another key) pays a full O(log D) search.
class FolderCursor {
public:
    explicit FolderCursor(const FileIndex &index)
        : index_(&index),
          dirs_(index.dirRows()) {}

    uint32_t dirOf(uint32_t row) {
        if (dir_ != FileIndex::kNoDir && row >= dirs_[dir_].fileBegin) {
            if (row < dirs_[dir_].directFileEnd) return dir_;
            dir_ = forward(row);
        } else {
            dir_ = index_->dirOfFile(row);
        }
        return dir_;
    }

private:
    // The first directory after dir_ whose directFileEnd is past row (row >= directFileEnd of dir_). Probes
    // dir_ + 1, + 2, + 4, ... then binary-searches the last step. The last directory's directFileEnd is
    // fileCount(), so a valid row always stops the probe.
    uint32_t forward(uint32_t row) const {
        const size_t count = dirs_.size();
        size_t lo = dir_; // directFileEnd(lo) <= row
        size_t hi = lo + 1;
        for (size_t step = 1; hi < count && dirs_[hi].directFileEnd <= row; step *= 2) {
            lo = hi;
            hi = lo + step * 2;
        }
        hi = std::min(hi, count - 1);
        const auto first = dirs_.begin() + static_cast<std::ptrdiff_t>(lo + 1);
        const auto last = dirs_.begin() + static_cast<std::ptrdiff_t>(hi);
        const auto it =
            std::partition_point(first, last, [row](const FileIndex::DirRow &dir) { return dir.directFileEnd <= row; });
        return static_cast<uint32_t>(it - dirs_.begin());
    }

    const FileIndex *index_;
    std::span<const FileIndex::DirRow> dirs_;
    uint32_t dir_ = FileIndex::kNoDir;
};

template<bool kCancellable> class RowSorter {
public:
    RowSorter(const QueryRequest &request, const std::vector<uint32_t> &rows)
        : request_(request),
          rows_(rows),
          files_(request.index->fileRefs()),
          threads_(workerCount(request.threadCount, rows.size())) {}

    // Writes the sorted rows into `sorted` (empty on entry). Returns false when cancelled.
    bool run(std::vector<uint32_t> &sorted) {
        if (rows_.empty()) return true;
        const bool descending = request_.sort.descending;
        switch (request_.sort.key) {
        case SortKey::None:
            return descending ? sortNumeric<SortKey::None, true>(sorted) : sortNumeric<SortKey::None, false>(sorted);
        case SortKey::Size:
            return descending ? sortNumeric<SortKey::Size, true>(sorted) : sortNumeric<SortKey::Size, false>(sorted);
        case SortKey::Modified:
            return descending ? sortNumeric<SortKey::Modified, true>(sorted) : sortNumeric<SortKey::Modified, false>(sorted);
        case SortKey::Links:
            return descending ? sortNumeric<SortKey::Links, true>(sorted) : sortNumeric<SortKey::Links, false>(sorted);
        case SortKey::Owner:
            return descending ? sortNumeric<SortKey::Owner, true>(sorted) : sortNumeric<SortKey::Owner, false>(sorted);
        case SortKey::Group:
            return descending ? sortNumeric<SortKey::Group, true>(sorted) : sortNumeric<SortKey::Group, false>(sorted);
        case SortKey::Permissions:
            return descending ? sortNumeric<SortKey::Permissions, true>(sorted)
                              : sortNumeric<SortKey::Permissions, false>(sorted);
        case SortKey::Name: return descending ? sortByName<true>(sorted) : sortByName<false>(sorted);
        case SortKey::Folder: return descending ? sortByFolder<true>(sorted) : sortByFolder<false>(sorted);
        }
        return true;
    }

private:
    const DirEntry &entryOf(uint32_t row) const { return (*request_.entries)[files_[row]]; }

    // Runs fill(begin, end, state) over [0, n) in tasks of kGatherTask rows, polling every
    // kCancelCheckInterval. Each task starts with a fresh state from makeState().
    template<typename MakeState, typename Fill> bool gather(const MakeState &makeState, const Fill &fill) {
        const size_t n = rows_.size();
        return runTasks<kCancellable>(threads_, (n + kGatherTask - 1) / kGatherTask, request_.cancel, [&](size_t t, uint32_t) {
            CancelPoll<kCancellable> poll(request_.cancel);
            auto state = makeState();
            const size_t end = std::min(n, (t + 1) * kGatherTask);
            for (size_t i = t * kGatherTask; i < end;) {
                const size_t sliceEnd = kCancellable ? std::min(end, i + kCancelCheckInterval) : end;
                if (poll.charge(static_cast<uint32_t>(sliceEnd - i))) return false;
                fill(i, sliceEnd, state);
                i = sliceEnd;
            }
            return true;
        });
    }

    // Runs fill(begin, end) like gather above, without task state.
    template<typename Fill> bool gather(const Fill &fill) {
        struct NoState {};
        return gather([] { return NoState{}; }, [&](size_t begin, size_t end, NoState &) { fill(begin, end); });
    }

    // Gathers 64-bit keys, then packs (key bits that vary, row) into one uint64_t when they fit, which is
    // always the case for 32-bit keys. Sizes fall back to 16-byte (key, row) items otherwise.
    // cppcheck-suppress unusedPrivateFunction
    template<SortKey kKey, bool kDescending> bool sortNumeric(std::vector<uint32_t> &sorted) {
        const size_t n = rows_.size();
        std::unique_ptr<uint64_t[]> keys = std::make_unique_for_overwrite<uint64_t[]>(n);
        const uint64_t first = numericKey<kKey, kDescending>(entryOf(rows_[0]));
        std::atomic<uint64_t> varying{0};
        uint64_t *out = keys.get();
        const bool gathered = gather([&](size_t begin, size_t end) {
            uint64_t diff = 0;
            for (size_t i = begin; i < end; ++i) {
                const uint64_t key = numericKey<kKey, kDescending>(entryOf(rows_[i]));
                out[i] = key;
                diff |= key ^ first;
            }
            varying.fetch_or(diff, std::memory_order_relaxed);
        });
        if (!gathered) return false;

        // Bits outside [shift, shift + width) are equal in every key, so dropping them keeps the order.
        const uint64_t mask = varying.load(std::memory_order_relaxed);
        const auto shift = static_cast<unsigned>(mask == 0 ? 0 : std::countr_zero(mask));
        const auto width = static_cast<unsigned>(mask == 0 ? 0 : 64 - std::countl_zero(mask)) - shift;
        const auto rowBits = static_cast<unsigned>(std::bit_width(request_.index->fileCount()));
        if (width + rowBits <= 64) {
            const uint64_t widthMask = width == 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
            const uint64_t rowMask = (uint64_t(1) << rowBits) - 1;
            uint64_t *items = keys.get();
            auto pack = [&](size_t begin, size_t end) {
                for (size_t i = begin; i < end; ++i)
                    items[i] = ((items[i] >> shift) & widthMask) << rowBits | rows_[i];
            };
            auto rowOf = [rowMask](uint64_t item) {
                return static_cast<uint32_t>(item & rowMask);
            };
            return sortItems<kCancellable>(keys, n, sorted, std::less<uint64_t>{}, rowOf, pack, threads_, request_.cancel);
        }

        std::unique_ptr<KeyRow[]> items = std::make_unique_for_overwrite<KeyRow[]>(n);
        KeyRow *wide = items.get();
        const bool converted = gather([&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i)
                wide[i] = {keys[i], rows_[i], kNoEntry.value};
        });
        keys.reset();
        if (!converted) return false;
        auto rowOf = [](const KeyRow &item) {
            return item.row;
        };
        auto noPrepare = [](size_t, size_t) {
        };
        return sortItems<kCancellable>(items, n, sorted, KeyRowLess{}, rowOf, noPrepare, threads_, request_.cancel);
    }

    // cppcheck-suppress unusedPrivateFunction
    template<bool kDescending> bool sortByName(std::vector<uint32_t> &sorted) {
        const size_t n = rows_.size();
        std::unique_ptr<KeyRow[]> items = std::make_unique_for_overwrite<KeyRow[]>(n);
        KeyRow *out = items.get();
        const DirEntryStore &entries = *request_.entries;
        const NameStore &names = *request_.names;
        const bool gathered = gather([&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                const uint32_t row = rows_[i];
                const EntryRef ref = files_[row];
                const uint64_t key = foldedPrefixKey(names.getUnlocked(entries[ref].name));
                out[i] = {kDescending ? ~key : key, row, ref.value};
            }
        });
        if (!gathered) return false;
        auto rowOf = [](const KeyRow &item) {
            return item.row;
        };
        auto noPrepare = [](size_t, size_t) {
        };
        return sortItems<kCancellable>(items,
                                       n,
                                       sorted,
                                       NameLess<kDescending>{&entries, &names},
                                       rowOf,
                                       noPrepare,
                                       threads_,
                                       request_.cancel);
    }

    // (folder rank, first 4 folded name bytes) keys, ties by the rest of the name, then row.
    // cppcheck-suppress unusedPrivateFunction
    template<bool kDescending> bool sortByFolder(std::vector<uint32_t> &sorted) {
        const size_t n = rows_.size();
        std::unique_ptr<KeyRow[]> items = std::make_unique_for_overwrite<KeyRow[]>(n);
        KeyRow *out = items.get();
        const FileIndex &index = *request_.index;
        const DirEntryStore &entries = *request_.entries;
        const NameStore &names = *request_.names;
        const bool gathered = gather([&] { return FolderCursor(index); }, [&](size_t begin, size_t end, FolderCursor &cursor) {
            for (size_t i = begin; i < end; ++i) {
                const uint32_t row = rows_[i];
                const EntryRef ref = files_[row];
                const uint32_t rank = index.dirRank(cursor.dirOf(row));
                out[i] = {folderKey<kDescending>(rank, names.getUnlocked(entries[ref].name)), row, ref.value};
            }
        });
        if (!gathered) return false;
        auto rowOf = [](const KeyRow &item) {
            return item.row;
        };
        auto noPrepare = [](size_t, size_t) {
        };
        return sortItems<kCancellable>(items,
                                       n,
                                       sorted,
                                       NameLess<kDescending, kFolderTailFrom>{&entries, &names},
                                       rowOf,
                                       noPrepare,
                                       threads_,
                                       request_.cancel);
    }

    const QueryRequest &request_;
    const std::vector<uint32_t> &rows_;
    std::span<const EntryRef> files_;
    uint32_t threads_;
};

template<bool kCancellable>
bool sortDirsByNameImpl(const DirEntryStore &entries,
                        const NameStore &names,
                        std::span<const FileIndex::DirRow> dirs,
                        std::vector<uint32_t> &sorted,
                        CancelTicket cancel) {
    if (dirs.size() <= 1) return true;
    const size_t n = dirs.size() - 1;
    std::unique_ptr<KeyRow[]> items = std::make_unique_for_overwrite<KeyRow[]>(n);
    for (size_t begin = 0; begin < n;) {
        const size_t end = (!kCancellable || n - begin <= kCancelCheckInterval) ? n : begin + kCancelCheckInterval;
        if constexpr (kCancellable) {
            if (cancel.cancelled()) return false;
        }
        for (size_t i = begin; i < end; ++i) {
            const auto dirIdx = static_cast<uint32_t>(i + 1);
            const EntryRef ref = dirs[dirIdx].ref;
            items[i] = {foldedPrefixKey(names.getUnlocked(entries[ref].name)), dirIdx, ref.value};
        }
        begin = end;
    }
    auto rowOf = [](const KeyRow &item) {
        return item.row;
    };
    auto noPrepare = [](size_t, size_t) {
    };
    return sortItems<kCancellable>(items, n, sorted, NameLess<false>{&entries, &names}, rowOf, noPrepare, 1, cancel);
}

} // namespace

bool sortDirsByName(const DirEntryStore &entries,
                    const NameStore &names,
                    std::span<const FileIndex::DirRow> dirs,
                    std::vector<uint32_t> &sorted,
                    CancelTicket cancel) {
    if (cancel.enabled()) return sortDirsByNameImpl<true>(entries, names, dirs, sorted, cancel);
    return sortDirsByNameImpl<false>(entries, names, dirs, sorted, cancel);
}

bool sortRows(const QueryRequest &request, const std::vector<uint32_t> &rows, std::vector<uint32_t> &sorted) {
    if (request.cancel.enabled()) return RowSorter<true>(request, rows).run(sorted);
    return RowSorter<false>(request, rows).run(sorted);
}

} // namespace ldirstat::detail
