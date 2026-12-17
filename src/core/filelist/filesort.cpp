#include "filesort.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "fileparallel.h"
#include "filesortkeys.h"

namespace ldirstat::detail {
namespace {

using Rows = std::vector<uint32_t>;
constexpr size_t kTaskSize = 16384;
constexpr size_t kRadixBlock = 65536;
static_assert(kRadixBlock % kTaskSize == 0);

size_t blocks(size_t count, size_t width) {
    return (count + width - 1) / width;
}

// Store the raw ref so allocating a large record array doesn't initialize every slot.
// The directory service uses the same representation with directory indices for rows.
struct Record {
    uint64_t key;
    uint32_t row;
    uint32_t ref;
};
static_assert(sizeof(Record) == 16);
static_assert(std::is_trivially_default_constructible_v<Record>);

struct RecordLess {
    const DirEntryStore *entries = nullptr;
    const NameStore *names = nullptr;
    size_t tailFrom = 0;
    bool descending = false;

    bool operator()(const Record &a, const Record &b) const {
        if (a.key != b.key) return a.key < b.key;
        if (names) {
            const auto x = names->getUnlocked((*entries)[EntryRef{a.ref}].name);
            const auto y = names->getUnlocked((*entries)[EntryRef{b.ref}].name);
            const int tail = compareFoldedTail(x, y, tailFrom);
            if (tail) return descending ? tail > 0 : tail < 0;
        }
        return a.row < b.row;
    }
};

// Find the first split where the next left item no longer precedes the last
// selected right item. Its minimality gives the opposite inequality as well:
// otherwise one fewer left item would already have satisfied the test.
template<class Item, class Less>
size_t leftCount(std::span<const Item> left, std::span<const Item> right, size_t prefix, Less less) {
    size_t low = prefix > right.size() ? prefix - right.size() : 0;
    size_t high = std::min(prefix, left.size());
    while (low < high) {
        const size_t fromLeft = (low + high) / 2;
        const size_t fromRight = prefix - fromLeft;
        if (less(left[fromLeft], right[fromRight - 1]))
            low = fromLeft + 1;
        else
            high = fromLeft;
    }
    return low;
}

template<class Out, class Item> Out project(Item value, uint32_t rowMask) {
    if constexpr (std::is_same_v<Out, Item>)
        return value;
    else if constexpr (std::is_same_v<Item, Record>)
        return value.row;
    else
        return static_cast<uint32_t>(value) & rowMask;
}

// Run widths are multiples of kTaskSize. Each task therefore deals with at most one pair.
template<bool kEnabled, class Item, class Out, class Less>
bool mergeTask(std::span<const Item> left,
               std::span<const Item> right,
               size_t offset,
               std::span<Out> out,
               Less less,
               uint32_t rowMask,
               CancelTicket cancel) {
    const size_t begin = leftCount(left, right, offset, less);
    const size_t end = leftCount(left, right, offset + out.size(), less);
    const Item *a = left.data() + begin;
    const Item *aEnd = left.data() + end;
    const Item *b = right.data() + (offset - begin);
    const Item *bEnd = right.data() + (offset + out.size() - end);

    constexpr uint32_t slice = std::is_same_v<Item, uint64_t> ? kRowSlice : kCancelCheckInterval;
    CancelPoll<kEnabled> poll(cancel);
    return forEachPolledSlice<kEnabled, slice>(0, static_cast<uint32_t>(out.size()), poll, [&](uint32_t i, uint32_t stop) {
        while (i < stop && a != aEnd && b != bEnd) {
            const bool takeLeft = less(*a, *b);
            out[i++] = project<Out>(takeLeft ? *a : *b, rowMask);
            a += takeLeft;
            b += !takeLeft;
        }
        while (i < stop && a != aEnd)
            out[i++] = project<Out>(*a++, rowMask);
        while (i < stop)
            out[i++] = project<Out>(*b++, rowMask);
    });
}

struct Packing {
    int rowBits;
    int shift;

    // Shifting in the row can discard only constant high bits. Any that remain
    // are equal for all rows, so there is no need to mask them away.
    uint64_t pack(uint64_t key, uint32_t row) const { return ((key >> shift) << rowBits) | row; }
};

// Reuse one block of scratch per worker across all stable byte passes and tasks.
template<bool kEnabled>
bool radixBlock(uint64_t *keys, std::span<const uint32_t> rows, Packing packing, uint64_t *scratch, CancelTicket cancel) {
    CancelPoll<kEnabled> poll(cancel);
    const auto count = static_cast<uint32_t>(rows.size());
    const uint64_t first = packing.pack(keys[0], rows[0]);
    uint64_t varying = 0;
    uint32_t previousRow = rows[0];
    bool ascendingRows = true;
    if (!forEachPolledSlice<kEnabled, kRowSlice>(0, count, poll, [&](uint32_t begin, uint32_t end) {
        for (uint32_t i = begin; i < end; ++i) {
            const uint32_t row = rows[i];
            ascendingRows &= row >= previousRow;
            previousRow = row;
            keys[i] = packing.pack(keys[i], row);
            varying |= keys[i] ^ first;
        }
    }))
        return false;

    // Stable passes over the key digits keep already-ascending rows in order.
    const auto start = ascendingRows ? static_cast<unsigned>(packing.rowBits) : 0u;
    varying >>= start;
    std::array<unsigned, 8> shifts{};
    size_t passes = 0;
    for (unsigned shift = start; varying; varying >>= 8, shift += 8) {
        if (varying & 255) shifts[passes++] = shift;
    }
    if (passes == 0) return true;

    // Count all varying bytes in one pass over the block so later passes only scatter.
    std::array<std::array<uint32_t, 256>, 8> histograms{};
    if (!forEachPolledSlice<kEnabled, kRowSlice>(0, count, poll, [&](uint32_t begin, uint32_t end) {
        for (uint32_t i = begin; i < end; ++i) {
            const uint64_t value = keys[i];
            for (size_t p = 0; p < passes; ++p)
                ++histograms[p][static_cast<uint8_t>(value >> shifts[p])];
        }
    }))
        return false;

    uint64_t *source = keys;
    uint64_t *target = scratch;
    for (size_t p = 0; p < passes; ++p) {
        auto &offsets = histograms[p];
        uint32_t next = 0;
        for (auto &offset : offsets) {
            const uint32_t length = offset;
            offset = next;
            next += length;
        }
        const unsigned shift = shifts[p];
        if (!forEachPolledSlice<kEnabled, kRowSlice>(0, count, poll, [&](uint32_t begin, uint32_t end) {
            for (uint32_t i = begin; i < end; ++i) {
                const uint64_t value = source[i];
                target[offsets[static_cast<uint8_t>(value >> shift)]++] = value;
            }
        }))
            return false;
        std::swap(source, target);
    }
    if (source == keys) return true;
    return forEachPolledSlice<kEnabled, kRowSlice>(0, count, poll, [&](uint32_t begin, uint32_t end) {
        std::copy(source + begin, source + end, keys + begin);
    });
}

template<bool kEnabled> class BlockOrder {
public:
    BlockOrder(size_t count, uint32_t threads, CancelTicket cancel, Rows &sorted)
        : count_(count),
          threads_(threads),
          cancel_(cancel),
          sorted_(sorted) {}

    bool records(std::unique_ptr<Record[]> items, RecordLess less) const {
        auto sortBlock = [&](size_t task, uint32_t) {
            const size_t begin = task * kTaskSize;
            std::sort(items.get() + begin, items.get() + std::min(begin + kTaskSize, count_), less);
            return true;
        };
        if (count_ <= kTaskSize) {
            if (cancel_.cancelled()) return false;
            sortBlock(0, 0);
        } else if (!runTasks<kEnabled>(threads_, blocks(count_, kTaskSize), cancel_, sortBlock)) {
            return false;
        }
        return merge(std::move(items), kTaskSize, less, 0);
    }

    bool packed(std::unique_ptr<uint64_t[]> keys, const Rows &rows, Packing packing) const {
        auto makeScratch = [&](uint32_t) {
            return std::make_unique_for_overwrite<uint64_t[]>(std::min(count_, kRadixBlock));
        };
        auto sortBlock = [&](size_t task, const auto &scratch) {
            const size_t begin = task * kRadixBlock;
            const size_t size = std::min(kRadixBlock, count_ - begin);
            return radixBlock<kEnabled>(keys.get() + begin,
                                        std::span(rows).subspan(begin, size),
                                        packing,
                                        scratch.get(),
                                        cancel_);
        };
        if (count_ <= kRadixBlock) {
            if (cancel_.cancelled() || !sortBlock(0, makeScratch(0))) return false;
        } else if (!runTasks<kEnabled>(threads_, blocks(count_, kRadixBlock), cancel_, makeScratch, sortBlock)) {
            return false;
        }
        const auto rowMask = static_cast<uint32_t>((uint64_t{1} << packing.rowBits) - 1);
        return merge(std::move(keys), kRadixBlock, std::less<uint64_t>{}, rowMask);
    }

private:
    template<class Item, class Less> bool merge(std::unique_ptr<Item[]> items, size_t width, Less less, uint32_t rowMask) const {
        auto pass = [&](auto *out) {
            return runTasks<kEnabled>(threads_, blocks(count_, kTaskSize), cancel_, [&](size_t task, uint32_t) {
                const size_t start = task * kTaskSize;
                const size_t offset = start % (2 * width);
                const size_t pair = start - offset;
                const size_t mid = std::min(pair + width, count_);
                const size_t end = std::min(pair + 2 * width, count_);
                const std::span<const Item> left(items.get() + pair, mid - pair);
                const std::span<const Item> right(items.get() + mid, end - mid);
                return mergeTask<kEnabled>(left,
                                           right,
                                           offset,
                                           std::span(out + start, std::min(kTaskSize, count_ - start)),
                                           less,
                                           rowMask,
                                           cancel_);
            });
        };

        // Keep only the live runs when the last pass can emit row IDs directly.
        if (cancel_.cancelled()) return false;
        if (count_ > 2 * width) {
            auto spare = std::make_unique_for_overwrite<Item[]>(count_);
            do {
                if (!pass(spare.get())) return false;
                items.swap(spare);
                width *= 2;
            } while (count_ > 2 * width);
        }
        if (!allocateRows<kEnabled>(sorted_, count_, cancel_)) return false;
        if (count_ > width) return pass(sorted_.data());

        CancelPoll<kEnabled> poll(cancel_);
        return forEachPolledSlice<kEnabled, kRowSlice>(0, static_cast<uint32_t>(count_), poll, [&](uint32_t begin, uint32_t end) {
            for (uint32_t i = begin; i < end; ++i)
                sorted_[i] = project<uint32_t>(items[i], rowMask);
        });
    }

    size_t count_;
    uint32_t threads_;
    CancelTicket cancel_;
    Rows &sorted_;
};

// One cursor per task. Direct file intervals follow each other in preorder,
// including zero-length intervals at a shared file boundary.
class FolderCursor {
public:
    explicit FolderCursor(const FileIndex &index)
        : index_(index) {}

    uint32_t rank(uint32_t row) {
        if (row >= begin_ && row < end_) return rank_;
        dir_ = dir_ == FileIndex::kNoDir || row < begin_ ? index_.dirOfFile(row) : forward(row);
        const auto &dir = index_.dir(dir_);
        begin_ = dir.fileBegin;
        end_ = dir.directFileEnd;
        rank_ = index_.dirRank(dir_);
        return rank_;
    }

private:
    uint32_t forward(uint32_t row) const {
        const auto dirs = index_.dirRows();
        size_t low = dir_ + 1;
        size_t high = low;
        for (size_t step = 1; high < dirs.size() && dirs[high].directFileEnd <= row; step *= 2) {
            low = high + 1;
            high += step;
        }
        high = std::min(high, dirs.size());
        while (low < high) {
            const size_t mid = (low + high) / 2;
            if (dirs[mid].directFileEnd <= row)
                low = mid + 1;
            else
                high = mid;
        }
        return static_cast<uint32_t>(low);
    }

    const FileIndex &index_;
    uint32_t dir_ = FileIndex::kNoDir;
    uint32_t begin_ = 0;
    uint32_t end_ = 0;
    uint32_t rank_ = 0;
};

template<bool kEnabled> class RowSorter {
public:
    RowSorter(const QueryRequest &request, const Rows &rows, Rows &sorted)
        : request_(request),
          rows_(rows),
          threads_(workerCount(request.threadCount, rows.size())),
          order_(rows.size(), threads_, request.cancel, sorted) {}

    bool run() const {
        switch (request_.sort.key) {
        case SortKey::Name: return byName<SortKey::Name>();
        case SortKey::Folder: return byName<SortKey::Folder>();
        default: return byNumber();
        }
    }

private:
    template<class Body> bool gather(size_t task, const Body &body) const {
        const auto begin = static_cast<uint32_t>(task * kTaskSize);
        const auto end = static_cast<uint32_t>(std::min(begin + kTaskSize, rows_.size()));
        CancelPoll<kEnabled> poll(request_.cancel);
        return forEachPolledSlice(begin, end, poll, body);
    }

    // run() instantiates both name columns explicitly.
    // cppcheck-suppress unusedPrivateFunction
    template<SortKey column> bool byName() const {
        constexpr bool folder = column == SortKey::Folder;
        const auto &index = *request_.index;
        const auto &entries = *request_.entries;
        const auto &names = *request_.names;
        const bool descending = request_.sort.descending;
        auto items = std::make_unique_for_overwrite<Record[]>(rows_.size());
        auto prepare = [&](size_t task, uint32_t) {
            FolderCursor cursor(index);
            return gather(task, [&](uint32_t begin, uint32_t end) {
                for (uint32_t i = begin; i < end; ++i) {
                    const uint32_t row = rows_[i];
                    const EntryRef ref = index.fileRef(row);
                    const auto name = names.getUnlocked(entries[ref].name);
                    uint64_t key;
                    if constexpr (folder) {
                        const uint32_t rank = cursor.rank(row);
                        key = descending ? folderKey<true>(rank, name) : folderKey<false>(rank, name);
                    } else {
                        key = foldedPrefixKey(name);
                        if (descending) key = ~key;
                    }
                    items[i] = {key, row, ref.value};
                }
            });
        };
        if (!runTasks<kEnabled>(threads_, blocks(rows_.size(), kTaskSize), request_.cancel, prepare)) return false;
        return order_.records(std::move(items), {&entries, &names, folder ? kFolderTailFrom : kNameTailFrom, descending});
    }

    template<SortKey key, bool descending> uint64_t readKey(uint32_t row) const {
        if constexpr (key == SortKey::None) return 0;
        return numericKey<key, descending>((*request_.entries)[request_.index->fileRef(row)]);
    }

    template<SortKey key, bool descending> bool gatherKeys(uint64_t *keys, uint64_t &varying) const {
        // A task can be constant yet differ from every other task. Use one common reference.
        const uint64_t first = readKey<key, descending>(rows_.front());
        const size_t tasks = blocks(rows_.size(), kTaskSize);
        auto differences = std::make_unique_for_overwrite<uint64_t[]>(tasks);
        auto prepare = [&](size_t task, uint32_t) {
            uint64_t bits = 0;
            const bool complete = gather(task, [&](uint32_t begin, uint32_t end) {
                for (uint32_t i = begin; i < end; ++i) {
                    const uint64_t value = readKey<key, descending>(rows_[i]);
                    keys[i] = value;
                    bits |= value ^ first;
                }
            });
            differences[task] = bits;
            return complete;
        };
        if (!runTasks<kEnabled>(threads_, tasks, request_.cancel, prepare)) return false;
        CancelPoll<kEnabled> poll(request_.cancel);
        for (size_t i = 0; i < tasks; ++i) {
            if (poll.charge(1)) return false;
            varying |= differences[i];
        }
        return true;
    }

    // byNumber() selects one of the two explicit direction instantiations.
    // cppcheck-suppress unusedPrivateFunction
    template<bool descending> bool prepareNumbers(uint64_t *keys, uint64_t &varying) const {
        switch (request_.sort.key) {
        case SortKey::Size: return gatherKeys<SortKey::Size, descending>(keys, varying);
        case SortKey::Links: return gatherKeys<SortKey::Links, descending>(keys, varying);
        case SortKey::Modified: return gatherKeys<SortKey::Modified, descending>(keys, varying);
        case SortKey::Owner: return gatherKeys<SortKey::Owner, descending>(keys, varying);
        case SortKey::Group: return gatherKeys<SortKey::Group, descending>(keys, varying);
        case SortKey::Permissions: return gatherKeys<SortKey::Permissions, descending>(keys, varying);
        default: return gatherKeys<SortKey::None, false>(keys, varying);
        }
    }

    bool byNumber() const {
        auto keys = std::make_unique_for_overwrite<uint64_t[]>(rows_.size());
        uint64_t varying = 0;
        const bool complete =
            request_.sort.descending ? prepareNumbers<true>(keys.get(), varying) : prepareNumbers<false>(keys.get(), varying);
        if (!complete) return false;

        // Only constant high and low bits may be discarded. Gaps inside the span stay put.
        const int rowBits = std::bit_width(request_.index->fileCount());
        const int shift = varying ? std::countr_zero(varying) : 0;
        if (rowBits + std::bit_width(varying) - shift <= 64) return order_.packed(std::move(keys), rows_, {rowBits, shift});

        auto items = std::make_unique_for_overwrite<Record[]>(rows_.size());
        auto expand = [&](size_t task, uint32_t) {
            return gather(task, [&](uint32_t begin, uint32_t end) {
                for (uint32_t i = begin; i < end; ++i)
                    items[i] = {keys[i], rows_[i], 0};
            });
        };
        if (!runTasks<kEnabled>(threads_, blocks(rows_.size(), kTaskSize), request_.cancel, expand)) return false;
        keys.reset();
        return order_.records(std::move(items), {});
    }

    const QueryRequest &request_;
    const Rows &rows_;
    uint32_t threads_;
    BlockOrder<kEnabled> order_;
};

} // namespace

bool sortRows(const QueryRequest &request, const Rows &rows, Rows &sorted) {
    if (request.cancel.cancelled()) return false;
    if (rows.empty()) return true;
    return request.cancel.enabled() ? RowSorter<true>(request, rows, sorted).run()
                                    : RowSorter<false>(request, rows, sorted).run();
}

bool sortDirsByName(const DirEntryStore &entries,
                    const NameStore &names,
                    std::span<const FileIndex::DirRow> dirs,
                    Rows &sorted,
                    CancelTicket cancel) {
    if (cancel.cancelled()) return false;
    if (dirs.size() <= 1) return true;
    const size_t count = dirs.size() - 1;
    auto items = std::make_unique_for_overwrite<Record[]>(count);
    auto order = [&]<bool kEnabled>(CancelPoll<kEnabled> poll) {
        if (!forEachPolledSlice(1, static_cast<uint32_t>(dirs.size()), poll, [&](uint32_t begin, uint32_t end) {
            for (uint32_t d = begin; d < end; ++d) {
                const EntryRef ref = dirs[d].ref;
                items[d - 1] = {foldedPrefixKey(names.getUnlocked(entries[ref].name)), d, ref.value};
            }
        }))
            return false;
        return BlockOrder<kEnabled>(count, 1, cancel, sorted).records(std::move(items), {&entries, &names, kNameTailFrom});
    };
    return cancel.enabled() ? order(CancelPoll<true>(cancel)) : order(CancelPoll<false>(cancel));
}

} // namespace ldirstat::detail
