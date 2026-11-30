#include "filequeryrunner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <string_view>
#include <thread>
#include <type_traits>

namespace ldirstat {

namespace {

// Jobs with less work than this per thread use fewer threads; tiny jobs run on the calling thread only.
constexpr size_t kMinWorkPerThread = size_t(1) << 15u;
// Filter chunks per thread, so threads that finish early take more.
constexpr uint32_t kChunksPerThread = 4;

// Sort: blocks are sorted on their own (LSD radix for packed integer keys, std::sort otherwise), then
// merged in passes of doubling width. Each merge pass is cut into tasks of kMergeTask output items
// (merge path), so all threads work on every pass and the ticket is checked per task. A power of two
// <= 2 * block divides every pair of runs, so a task never spans two pairs.
// Radix blocks are cheap per item, so they are larger (two fewer merge passes at 10 M rows). A block
// of names costs more per item: it stays small to keep the cancel latency near a millisecond.
constexpr size_t kRadixBlock = size_t(1) << 16u;
constexpr size_t kSortBlock = size_t(1) << 14u;
constexpr size_t kMergeTask = size_t(1) << 14u;
constexpr size_t kGatherTask = size_t(1) << 14u;
static_assert(std::has_single_bit(kRadixBlock) && std::has_single_bit(kSortBlock) && std::has_single_bit(kMergeTask));
static_assert(kMergeTask <= 2 * kSortBlock && kMergeTask <= 2 * kRadixBlock);

uint32_t workerCount(int requested, size_t work) {
    const size_t byWork = work / kMinWorkPerThread + 1;
    const auto wanted = static_cast<size_t>(std::max(requested, 1));
    return static_cast<uint32_t>(std::min(wanted, byWork));
}

// Runs fn(worker) for worker in [0, threads): worker 0 on the calling thread, the rest on std::jthreads
// that are joined before return. The first exception of any worker is rethrown after the join.
template<typename Fn> void runWorkers(uint32_t threads, const Fn &fn) {
    if (threads <= 1) {
        fn(0u);
        return;
    }
    std::exception_ptr error;
    std::mutex errorMutex;
    auto guarded = [&](uint32_t worker) {
        try {
            fn(worker);
        } catch (...) {
            std::lock_guard lock(errorMutex);
            if (!error) error = std::current_exception();
        }
    };
    {
        std::vector<std::jthread> workers;
        workers.reserve(threads - 1);
        for (uint32_t worker = 1; worker < threads; ++worker)
            workers.emplace_back(guarded, worker);
        guarded(0u);
    }
    if (error) std::rethrow_exception(error);
}

// Runs task(t, worker) for t in [0, taskCount) on up to `threads` workers. The ticket is checked before
// each task, and a task returns false when it saw the ticket fire inside. Returns false when cancelled.
template<bool kCancellable, typename Task>
bool runTasks(uint32_t threads, size_t taskCount, CancelTicket cancel, const Task &task) {
    std::atomic<size_t> next{0};
    std::atomic<bool> stopped{false};
    const auto used = static_cast<uint32_t>(std::clamp<size_t>(taskCount, 1, std::max<uint32_t>(threads, 1)));
    runWorkers(used, [&](uint32_t worker) {
        for (size_t t = next.fetch_add(1, std::memory_order_relaxed); t < taskCount;
             t = next.fetch_add(1, std::memory_order_relaxed)) {
            if constexpr (kCancellable) {
                if (stopped.load(std::memory_order_relaxed) || cancel.cancelled()) {
                    stopped.store(true, std::memory_order_relaxed);
                    return;
                }
            }
            if (!task(t, worker)) {
                stopped.store(true, std::memory_order_relaxed);
                return;
            }
        }
    });
    return !stopped.load(std::memory_order_relaxed);
}

// Appends begin, begin + 1, ..., end - 1 to out. Returns false when cancelled.
template<bool kCancellable>
bool appendRowRange(std::vector<uint32_t> &out, uint32_t begin, uint32_t end, CancelPoll<kCancellable> &poll) {
    // Writing a row number costs far less than reading an entry: poll per 16 intervals (16 KiB of rows).
    constexpr uint32_t kSlice = kCancelCheckInterval * 16;
    // Callers reserve the most rows they can append, so this growth (an unpolled copy) is only a fallback.
    if (out.capacity() < out.size() + (end - begin)) out.reserve(std::max(out.capacity() * 2, out.size() + (end - begin)));
    while (begin < end) {
        const uint32_t sliceEnd = (!kCancellable || end - begin <= kSlice) ? end : begin + kSlice;
        if (poll.charge(sliceEnd - begin)) return false;
        const size_t old = out.size();
        out.resize(old + (sliceEnd - begin));
        std::iota(out.begin() + static_cast<std::ptrdiff_t>(old), out.end(), begin);
        begin = sliceEnd;
    }
    return true;
}

// Appends rows to out in polled slices. Returns false when cancelled.
template<bool kCancellable>
bool appendRows(std::vector<uint32_t> &out, const std::vector<uint32_t> &rows, CancelPoll<kCancellable> &poll) {
    constexpr size_t kSlice = size_t(kCancelCheckInterval) * 16; // a plain copy is cheap per row
    for (size_t pos = 0; pos < rows.size();) {
        const size_t sliceEnd = (!kCancellable || rows.size() - pos <= kSlice) ? rows.size() : pos + kSlice;
        if (poll.cancelled()) return false;
        out.insert(out.end(),
                   rows.begin() + static_cast<std::ptrdiff_t>(pos),
                   rows.begin() + static_cast<std::ptrdiff_t>(sliceEnd));
        pos = sliceEnd;
    }
    return true;
}

// Resizes an empty vector to n zeroed rows in polled slices. Returns false when cancelled.
template<bool kCancellable> bool allocateRows(std::vector<uint32_t> &out, size_t n, CancelTicket cancel) {
    constexpr size_t kSlice = size_t(1) << 18u;
    out.reserve(n);
    while (out.size() < n) {
        if constexpr (kCancellable) {
            if (cancel.cancelled()) return false;
        }
        out.resize(kCancellable ? std::min(n, out.size() + kSlice) : n);
    }
    return true;
}

// --- filter --------------------------------------------------------------------------------------------

struct TextNeedles {
    std::array<std::string_view, kMaxTextTerms> needles{};
    uint32_t count = 0;
    uint32_t allMask = 0;
};

struct FilterJob {
    const FileIndex &index;
    const DirEntryStore &entries;
    const NameStore &names;
    uint32_t rootDir = 0;
    TextNeedles text;
};

// Walks one preorder chunk of directories with a stack of folded relative paths. A directory matches a
// term when its parent did, or when the needle occurs in the last (k - 1) bytes of the parent path plus
// "/" + name, so the cost per entry is O(k + name), not O(path).
template<bool kCancellable> class FilterWorker {
public:
    FilterWorker(const FilterJob &job, CancelTicket cancel)
        : job_(job),
          poll_(cancel) {
        path_.resize(4096);
    }

    // Appends the matching file rows of directories [dirBegin, dirEnd) to out. Returns false when cancelled.
    bool run(uint32_t dirBegin, uint32_t dirEnd, std::vector<uint32_t> &out) {
        const std::span<const FileIndex::DirRow> dirs = job_.index.dirRows();
        const uint32_t allMask = job_.text.allMask;
        stack_.clear();
        stack_.push_back({job_.rootDir, 0, 0});

        uint32_t d = dirBegin;
        if (d == job_.rootDir) {
            const FileIndex::DirRow &root = dirs[d];
            if (!scanFiles(stack_.back(), root.fileBegin, root.directFileEnd, out)) return false;
            ++d;
        } else {
            // Rebuild the ancestor frames of the first directory, from the root down.
            ancestors_.clear();
            for (uint32_t a = dirs[d].parentDir; a != job_.rootDir; a = dirs[a].parentDir) {
                if (poll_.charge(1)) return false;
                ancestors_.push_back(a);
            }
            for (auto it = ancestors_.rbegin(); it != ancestors_.rend(); ++it) {
                if (poll_.charge(1)) return false;
                const Frame frame = enterDir(*it, stack_.back());
                stack_.push_back(frame);
            }
        }

        while (d < dirEnd) {
            if (poll_.charge(1)) return false;
            const FileIndex::DirRow &row = dirs[d];
            while (stack_.back().dir != row.parentDir)
                stack_.pop_back();
            const Frame parent = stack_.back();
            if (parent.mask == allMask) {
                // Only for an ancestor rebuilt above: the rest of its subtree in this chunk matches.
                const uint32_t stop = std::min(dirs[parent.dir].dirEnd, dirEnd);
                if (!appendRowRange(out, row.fileBegin, job_.index.fileBeginOf(stop), poll_)) return false;
                d = stop;
                continue;
            }
            const Frame frame = enterDir(d, parent);
            if (frame.mask == allMask) {
                const uint32_t stop = std::min(row.dirEnd, dirEnd);
                if (!appendRowRange(out, row.fileBegin, job_.index.fileBeginOf(stop), poll_)) return false;
                d = stop;
                continue;
            }
            stack_.push_back(frame);
            if (!scanFiles(frame, row.fileBegin, row.directFileEnd, out)) return false;
            ++d;
        }
        return true;
    }

private:
    struct Frame {
        uint32_t dir;
        uint32_t pathLen; // folded path relative to the root, in path_[0, pathLen)
        uint32_t mask;    // terms matched by the path
    };

    std::string_view nameOf(EntryRef ref) const { return job_.names.getUnlocked(job_.entries[ref].name); }

    // Writes "/" + fold(name) at pathLen ("/" is left out directly below the root). Returns the new length.
    uint32_t appendName(uint32_t pathLen, std::string_view name) {
        const size_t needed = size_t(pathLen) + 1 + name.size();
        if (needed > path_.size()) path_.resize(std::max(needed, path_.size() * 2));
        char *out = path_.data() + pathLen;
        if (pathLen != 0) *out++ = '/';
        for (const char c : name)
            *out++ = foldAscii(c);
        return static_cast<uint32_t>(out - path_.data());
    }

    // The window of term t: the last (k - 1) bytes before pathLen, then the appended part up to newLen.
    std::string_view window(uint32_t t, uint32_t pathLen, uint32_t newLen) const {
        const auto back = static_cast<uint32_t>(job_.text.needles[t].size() - 1);
        const uint32_t start = pathLen > back ? pathLen - back : 0;
        return {path_.data() + start, newLen - start};
    }

    Frame enterDir(uint32_t dirIdx, const Frame &parent) {
        const uint32_t newLen = appendName(parent.pathLen, nameOf(job_.index.dirRef(dirIdx)));
        uint32_t mask = parent.mask;
        for (uint32_t t = 0; t < job_.text.count; ++t) {
            const uint32_t bit = 1u << t;
            if ((mask & bit) == 0 && window(t, parent.pathLen, newLen).find(job_.text.needles[t]) != std::string_view::npos)
                mask |= bit;
        }
        return {dirIdx, newLen, mask};
    }

    bool fileMatches(const Frame &dir, uint32_t newLen) const {
        for (uint32_t t = 0; t < job_.text.count; ++t) {
            if ((dir.mask & (1u << t)) != 0) continue;
            if (window(t, dir.pathLen, newLen).find(job_.text.needles[t]) == std::string_view::npos) return false;
        }
        return true;
    }

    bool scanFiles(const Frame &dir, uint32_t begin, uint32_t end, std::vector<uint32_t> &out) {
        const std::span<const EntryRef> files = job_.index.fileRefs();
        for (uint32_t f = begin; f < end;) {
            const uint32_t sliceEnd = (!kCancellable || end - f <= kCancelCheckInterval) ? end : f + kCancelCheckInterval;
            if (poll_.charge(sliceEnd - f)) return false;
            for (; f < sliceEnd; ++f) {
                const uint32_t newLen = appendName(dir.pathLen, nameOf(files[f]));
                if (fileMatches(dir, newLen)) out.push_back(f);
            }
        }
        return true;
    }

    const FilterJob &job_;
    CancelPoll<kCancellable> poll_;
    std::vector<char> path_;
    std::vector<Frame> stack_;
    std::vector<uint32_t> ancestors_;
};

// Splits the root's directory range into chunks of about equal work (directories + files).
std::vector<uint32_t> chunkBounds(const FileIndex &index, uint32_t rootDir, uint32_t chunkCount) {
    const FileIndex::DirRow &root = index.dir(rootDir);
    auto workBefore = [&](uint32_t d) {
        return uint64_t(d - rootDir) + (index.fileBeginOf(d) - root.fileBegin);
    };
    const uint64_t total = workBefore(root.dirEnd);
    std::vector<uint32_t> bounds;
    bounds.reserve(chunkCount + 1);
    bounds.push_back(rootDir);
    for (uint32_t c = 1; c < chunkCount; ++c) {
        const uint64_t target = total * c / chunkCount;
        uint32_t lo = bounds.back();
        uint32_t hi = root.dirEnd;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2;
            if (workBefore(mid) < target)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo > bounds.back() && lo < root.dirEnd) bounds.push_back(lo);
    }
    bounds.push_back(root.dirEnd);
    return bounds;
}

template<bool kCancellable> bool filterRows(const QueryRequest &request, std::vector<uint32_t> &rows) {
    const FileIndex &index = *request.index;
    const FileIndex::DirRow &root = index.dir(request.rootDir);
    CancelPoll<kCancellable> poll(request.cancel);

    FilterJob job{index, *request.entries, *request.names, request.rootDir, {}};
    if (request.query != nullptr) {
        for (const QueryTerm &term : request.query->terms) {
            const uint32_t t = job.text.count++;
            job.text.needles[t] = term.text;
            job.text.allMask |= 1u << t;
        }
    }

    if (job.text.count == 0) {
        rows.reserve(root.fileEnd - root.fileBegin);
        return appendRowRange(rows, root.fileBegin, root.fileEnd, poll);
    }

    const uint64_t work = uint64_t(root.dirEnd - request.rootDir) + (root.fileEnd - root.fileBegin);
    const uint32_t threads = workerCount(request.threadCount, work);
    const std::vector<uint32_t> bounds = chunkBounds(index, request.rootDir, threads == 1 ? 1 : threads * kChunksPerThread);
    const size_t chunkCount = bounds.size() - 1;

    std::vector<std::vector<uint32_t>> outputs(chunkCount);
    std::atomic<size_t> nextChunk{0};
    std::atomic<bool> stopped{false};
    runWorkers(std::min<uint32_t>(threads, static_cast<uint32_t>(chunkCount)), [&](uint32_t) {
        FilterWorker<kCancellable> worker(job, request.cancel);
        for (size_t c = nextChunk.fetch_add(1, std::memory_order_relaxed); c < chunkCount;
             c = nextChunk.fetch_add(1, std::memory_order_relaxed)) {
            if (stopped.load(std::memory_order_relaxed)) return;
            // Reserve every file of the chunk: the output never reallocates (an unpolled copy of all rows
            // so far), and pages that no match is written to are never touched.
            outputs[c].reserve(index.fileBeginOf(bounds[c + 1]) - index.fileBeginOf(bounds[c]));
            if (!worker.run(bounds[c], bounds[c + 1], outputs[c])) {
                stopped.store(true, std::memory_order_relaxed);
                return;
            }
        }
    });
    if (stopped.load(std::memory_order_relaxed)) return false;

    // A mostly full single output is kept as is; otherwise the rows are copied to an exact-size vector in
    // polled slices, so a selective query does not hold the reservation for every file.
    if (chunkCount == 1 && outputs[0].size() >= outputs[0].capacity() / 2) {
        rows = std::move(outputs[0]);
        return true;
    }
    size_t total = 0;
    for (const std::vector<uint32_t> &output : outputs)
        total += output.size();
    rows.reserve(total);
    for (std::vector<uint32_t> &output : outputs) {
        if (!appendRows(rows, output, poll)) return false;
        std::vector<uint32_t>().swap(output);
    }
    return true;
}

// --- sort ----------------------------------------------------------------------------------------------

// Numeric keys are mapped so that ascending (key, row) order is the requested order.
template<SortKey kKey, bool kDescending> uint64_t numericKey(const DirEntry &entry) {
    if constexpr (kKey == SortKey::Size) {
        return kDescending ? ~entry.allocatedSize : entry.allocatedSize;
    } else if constexpr (kKey == SortKey::Modified) {
        const uint32_t minutes = entry.modifiedMinutes();
        if (minutes == 0) return UINT32_MAX; // unknown: last in both directions
        return kDescending ? uint32_t(~minutes) : minutes - 1;
    } else if constexpr (kKey == SortKey::Links) {
        return kDescending ? uint32_t(~entry.hardLinks) : entry.hardLinks;
    } else {
        (void)entry;
        return 0;
    }
}

uint64_t foldedPrefixKey(std::string_view name) {
    uint64_t key = 0;
    for (size_t i = 0; i < 8; ++i)
        key = key << 8u | (i < name.size() ? static_cast<uint8_t>(foldAscii(name[i])) : 0u);
    return key;
}

// Compares folded names whose 8-byte prefix keys are equal.
int compareFoldedTail(std::string_view a, std::string_view b) {
    const size_t common = std::min(a.size(), b.size());
    for (size_t i = std::min<size_t>(common, 8); i < common; ++i) {
        const auto ca = static_cast<uint8_t>(foldAscii(a[i]));
        const auto cb = static_cast<uint8_t>(foldAscii(b[i]));
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (a.size() == b.size()) return 0;
    return a.size() < b.size() ? -1 : 1;
}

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

template<bool kDescending> struct NameLess {
    const DirEntryStore *entries;
    const NameStore *names;

    bool operator()(const KeyRow &a, const KeyRow &b) const {
        if (a.key != b.key) return a.key < b.key;
        const int c = compareFoldedTail(names->getUnlocked((*entries)[EntryRef{a.ref}].name),
                                        names->getUnlocked((*entries)[EntryRef{b.ref}].name));
        if (c != 0) return kDescending ? c > 0 : c < 0;
        return a.row < b.row;
    }
};

// Number of items of a that belong to the first k items of the merge of a and b (a strict total order).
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
        case SortKey::Name: return descending ? sortByName<true>(sorted) : sortByName<false>(sorted);
        }
        return true;
    }

private:
    const DirEntry &entryOf(uint32_t row) const { return (*request_.entries)[files_[row]]; }

    // Runs fill(begin, end) over [0, n) in tasks of kGatherTask rows, polling every kCancelCheckInterval.
    template<typename Fill> bool gather(const Fill &fill) {
        const size_t n = rows_.size();
        return runTasks<kCancellable>(threads_, (n + kGatherTask - 1) / kGatherTask, request_.cancel, [&](size_t t, uint32_t) {
            CancelPoll<kCancellable> poll(request_.cancel);
            const size_t end = std::min(n, (t + 1) * kGatherTask);
            for (size_t i = t * kGatherTask; i < end;) {
                const size_t sliceEnd = kCancellable ? std::min(end, i + kCancelCheckInterval) : end;
                if (poll.charge(static_cast<uint32_t>(sliceEnd - i))) return false;
                fill(i, sliceEnd);
                i = sliceEnd;
            }
            return true;
        });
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

    const QueryRequest &request_;
    const std::vector<uint32_t> &rows_;
    std::span<const EntryRef> files_;
    uint32_t threads_;
};

bool validRequest(const QueryRequest &request) {
    if (request.index == nullptr || request.entries == nullptr || request.names == nullptr) return false;
    if (request.rootDir >= request.index->dirCount() || request.mode != ListMode::Files) return false;
    if (request.query == nullptr) return true;
    if (request.query->terms.size() > kMaxTextTerms) return false;
    return std::all_of(request.query->terms.begin(), request.query->terms.end(), [](const QueryTerm &term) {
        return term.kind == QueryTerm::Kind::Text && !term.text.empty();
    });
}

template<bool kCancellable> QueryResult runQuery(const QueryRequest &request) {
    QueryResult result;
    result.generation = request.index->generation();
    // Small jobs finish before their first periodic poll: check on entry and again before publishing.
    if (request.cancel.cancelled()) {
        result.cancelled = true;
        return result;
    }
    std::vector<uint32_t> rows;
    if (!filterRows<kCancellable>(request, rows)) {
        result.cancelled = true;
        return result;
    }
    if (request.sort.key != SortKey::None && rows.size() > 1) {
        std::vector<uint32_t> sorted;
        if (!RowSorter<kCancellable>(request, rows).run(sorted)) {
            result.cancelled = true;
            return result;
        }
        rows.swap(sorted);
    }
    if (request.cancel.cancelled()) {
        result.cancelled = true;
        return result;
    }
    result.rows = std::move(rows);
    return result;
}

} // namespace

QueryResult runFileQuery(const QueryRequest &request) {
    if (!validRequest(request)) {
        QueryResult result;
        result.invalid = true;
        if (request.index != nullptr) result.generation = request.index->generation();
        return result;
    }
    if (request.cancel.enabled()) return runQuery<true>(request);
    return runQuery<false>(request);
}

SortResult sortFileRows(std::vector<uint32_t> &rows, const QueryRequest &request) {
    // A stale request reports cancelled even when there is nothing to sort, like runFileQuery.
    if (request.cancel.cancelled()) return {true};
    if (rows.size() <= 1 || request.index == nullptr || request.entries == nullptr || request.names == nullptr) return {};
    std::vector<uint32_t> sorted;
    const bool done =
        request.cancel.enabled() ? RowSorter<true>(request, rows).run(sorted) : RowSorter<false>(request, rows).run(sorted);
    if (!done || request.cancel.cancelled()) return {true};
    rows.swap(sorted);
    return {};
}

} // namespace ldirstat
