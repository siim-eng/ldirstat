#include "filefilter.h"

#include "filecategorizer.h"
#include "fileparallel.h"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>

namespace ldirstat::detail {

namespace {

// Filter chunks per thread, so threads that finish early take more.
constexpr uint32_t kChunksPerThread = 4;

struct TextNeedles {
    std::array<std::string_view, kMaxTextTerms> needles{};
    std::array<NameTerm, kMaxTextTerms> terms{}; // pre-parsed NameTerms for ranked queries
    uint32_t count = 0;
    uint32_t allMask = 0;
};

constexpr bool hasTerm(uint32_t mask, uint32_t t) {
    return (mask & (1u << t)) != 0;
}

// Per-entry metadata predicate. Regular files only when active, matching the statistics counters.
struct EntryFilter {
    TypeFilter typeFilter;
    bool hasModifiedTime = false;
    bool matchesNothing = false;
    uint32_t minMinutes = 1;
    uint32_t maxMinutes = 0;

    static EntryFilter fromQuery(const FileQuery *query) {
        EntryFilter filter;
        if (query == nullptr) return filter;
        filter.typeFilter = query->typeFilter;
        if (query->modifiedTime.has_value()) {
            filter.hasModifiedTime = true;
            filter.minMinutes = std::max<uint32_t>(query->modifiedTime->minMinutes, 1u);
            filter.maxMinutes = query->modifiedTime->maxMinutes;
            filter.matchesNothing = filter.minMinutes > filter.maxMinutes;
        }
        return filter;
    }

    bool active() const { return typeFilter.active() || hasModifiedTime; }

    bool matches(const DirEntry &entry) const {
        if (!entry.isFile()) return false;
        if (hasModifiedTime) {
            const uint32_t minutes = entry.modifiedMinutes();
            if (minutes < minMinutes || minutes > maxMinutes) return false;
        }
        switch (typeFilter.kind) {
        case TypeFilter::Kind::None: return true;
        case TypeFilter::Kind::Category: return FileCategorizer::categoryForType(entry.fileType) == typeFilter.category;
        case TypeFilter::Kind::FileType: return entry.fileType == typeFilter.fileType;
        }
        return false;
    }
};

// Chunks cover consecutive directory or file ranges. Joining them in chunk order preserves preorder.
// Ranked queries also record name hits. The join counts folder-only matches from the remaining rows.
struct ChunkMatches {
    std::vector<uint32_t> rows;
    std::vector<uint32_t> nameHits;
    std::vector<uint8_t> nameHitTiers;
    std::array<uint32_t, kMatchTierCount> tierCount{};
};

struct FilterJob {
    const FileIndex &index;
    const DirEntryStore &entries;
    const NameStore &names;
    uint32_t rootDir = 0;
    TextNeedles text;
    EntryFilter entryFilter;
};

template<bool kCancellable>
bool appendMatchingEntries(const FileIndex &index,
                           const DirEntryStore &entries,
                           const EntryFilter &filter,
                           uint32_t begin,
                           uint32_t end,
                           std::vector<uint32_t> &out,
                           CancelPoll<kCancellable> &poll) {
    const std::span<const EntryRef> files = index.fileRefs();
    return forEachPolledSlice<kCancellable>(begin, end, poll, [&](uint32_t sliceBegin, uint32_t sliceEnd) {
        for (uint32_t f = sliceBegin; f < sliceEnd; ++f) {
            if (filter.matches(entries[files[f]])) out.push_back(f);
        }
    });
}

// Walks directories in preorder when text terms exist. Each child inherits the terms found in the parent
// path, so only newly appended bytes and matches crossing that boundary need a search.
template<bool kCancellable, bool kRank> class PathFilterWorker {
public:
    PathFilterWorker(const FilterJob &job, CancelTicket cancel)
        : job_(job),
          dirs_(job.index.dirRows()),
          poll_(cancel),
          filterEntries_(job.entryFilter.active()) {
        path_.resize(4096);
    }

    // Filters directories [dirBegin, dirEnd) into `matches`. Returns false when cancelled.
    bool filterChunk(uint32_t dirBegin, uint32_t dirEnd, ChunkMatches &matches) {
        // Reserve for a full chunk to avoid copying accumulated hits between cancellation checks.
        // Append locally so workers updating vector sizes never contend for the same cache line.
        const uint32_t chunkFiles = job_.index.fileBeginOf(dirEnd) - job_.index.fileBeginOf(dirBegin);
        out_ = ChunkMatches{};
        out_.rows.reserve(chunkFiles);
        if constexpr (kRank) {
            out_.nameHits.reserve(chunkFiles);
            out_.nameHitTiers.reserve(chunkFiles);
        }
        next_ = dirBegin;
        chunkEnd_ = dirEnd;
        if (!enterChunk() || !walk()) return false;
        matches = std::move(out_);
        return true;
    }

private:
    struct Frame {
        uint32_t dir;
        uint32_t pathLen; // path_[0, pathLen) is the folded path from the root to dir, "" for the root
        uint32_t mask;    // bit t: term t occurs in that path; children inherit every set bit
    };

    // A matching directory path qualifies every file below it for text. Ranking still needs each file's name.
    static constexpr bool kEmitWholeSubtrees = !kRank;

    // Scan the root's files or rebuild ancestors. A fully matched ancestor lets an unranked chunk emit its rows in bulk.
    // On success, next_ is chunkEnd_ or the first unprocessed directory, whose parent is on stack_.
    bool enterChunk() {
        stack_.assign(1, Frame{job_.rootDir, 0, 0});
        if (next_ == job_.rootDir) {
            const FileIndex::DirRow &root = dirs_[next_++];
            return scanFiles(stack_.back(), root.fileBegin, root.directFileEnd);
        }
        // Collect parents bottom-up, then rebuild their paths root-first.
        ancestors_.clear();
        for (uint32_t a = dirs_[next_].parentDir; a != job_.rootDir; a = dirs_[a].parentDir) {
            if (poll_.charge(1)) return false;
            ancestors_.push_back(a);
        }
        for (auto it = ancestors_.rbegin(); it != ancestors_.rend(); ++it) {
            if (poll_.charge(1)) return false;
            const Frame frame = enterDir(*it, stack_.back());
            // After skipping this ancestor's subtree, walk() only needs frames already on the stack.
            if (kEmitWholeSubtrees && frame.mask == job_.text.allMask) return emitSubtree(*it);
            stack_.push_back(frame);
        }
        return true;
    }

    // Visits directories [next_, chunkEnd_) in preorder. Returns false when cancelled.
    bool walk() {
        while (next_ < chunkEnd_) {
            if (poll_.charge(1)) return false;
            const FileIndex::DirRow &row = dirs_[next_];
            while (stack_.back().dir != row.parentDir)
                stack_.pop_back();
            const Frame frame = enterDir(next_, stack_.back());
            if (kEmitWholeSubtrees && frame.mask == job_.text.allMask) {
                if (!emitSubtree(next_)) return false;
                continue;
            }
            stack_.push_back(frame);
            if (!scanFiles(frame, row.fileBegin, row.directFileEnd)) return false;
            ++next_;
        }
        return true;
    }

    // Emit the part of dir's subtree still in this chunk. next_ may already be inside the subtree.
    bool emitSubtree(uint32_t dir) {
        const uint32_t stop = std::min(dirs_[dir].dirEnd, chunkEnd_);
        const uint32_t fileBegin = dirs_[next_].fileBegin;
        const uint32_t fileEnd = job_.index.fileBeginOf(stop);
        const bool ok =
            filterEntries_
                ? appendMatchingEntries(job_.index, job_.entries, job_.entryFilter, fileBegin, fileEnd, out_.rows, poll_)
                : appendRowRange(out_.rows, fileBegin, fileEnd, poll_);
        if (!ok) return false;
        next_ = stop;
        return true;
    }

    std::string_view nameOf(const DirEntry &entry) const { return job_.names.getUnlocked(entry.name); }

    // Writes "/" + fold(name) at pathLen ("/" is left out directly below the root). Returns the new length.
    __attribute__((always_inline)) uint32_t appendName(uint32_t pathLen, std::string_view name) {
        const size_t needed = size_t(pathLen) + 1 + name.size();
        if (needed > path_.size()) path_.resize(std::max(needed, path_.size() * 2));
        char *out = path_.data() + pathLen;
        if (pathLen != 0) *out++ = '/';
        for (const char c : name)
            *out++ = foldAscii(c);
        return static_cast<uint32_t>(out - path_.data());
    }

    // Whether term t, absent from path_[0, oldLen), occurs in path_[0, newLen). A new occurrence must
    // overlap the appended bytes, so it starts at most (needle length - 1) bytes before oldLen.
    __attribute__((always_inline)) bool foundInAppended(uint32_t t, uint32_t oldLen, uint32_t newLen) const {
        const std::string_view needle = job_.text.needles[t];
        const auto back = static_cast<uint32_t>(needle.size() - 1);
        const uint32_t start = oldLen > back ? oldLen - back : 0;
        return std::string_view(path_.data() + start, newLen - start).find(needle) != std::string_view::npos;
    }

    Frame enterDir(uint32_t dirIdx, const Frame &parent) {
        const uint32_t newLen = appendName(parent.pathLen, nameOf(job_.entries[job_.index.dirRef(dirIdx)]));
        uint32_t mask = parent.mask;
        for (uint32_t t = 0; t < job_.text.count; ++t) {
            if (!hasTerm(mask, t) && foundInAppended(t, parent.pathLen, newLen)) mask |= 1u << t;
        }
        return {dirIdx, newLen, mask};
    }

    __attribute__((always_inline)) bool fileMatches(const Frame &dir, uint32_t newLen) const {
        for (uint32_t t = 0; t < job_.text.count; ++t) {
            if (!hasTerm(dir.mask, t) && !foundInAppended(t, dir.pathLen, newLen)) return false;
        }
        return true;
    }

    bool scanFiles(const Frame &dir, uint32_t begin, uint32_t end) {
        const std::span<const EntryRef> files = job_.index.fileRefs();
        for (uint32_t f = begin; f < end;) {
            const uint32_t sliceEnd = (!kCancellable || end - f <= kCancelCheckInterval) ? end : f + kCancelCheckInterval;
            if (poll_.charge(sliceEnd - f)) return false;
            for (; f < sliceEnd; ++f) {
                const DirEntry &entry = job_.entries[files[f]];
                if (filterEntries_ && !job_.entryFilter.matches(entry)) continue;
                const uint32_t newLen = appendName(dir.pathLen, nameOf(entry));
                if constexpr (kRank)
                    classifyFile(dir, newLen, f);
                else if (fileMatches(dir, newLen))
                    out_.rows.push_back(f);
            }
        }
        return true;
    }

    // A term that misses the name must match the directory path or end at the slash before the name.
    void classifyFile(const Frame &dir, uint32_t newLen, uint32_t f) {
        const std::string_view path(path_.data(), newLen);
        const uint32_t nameStart = dir.pathLen == 0 ? 0 : dir.pathLen + 1;
        uint32_t inName = 0;
        uint32_t exact = 0;
        for (uint32_t t = 0; t < job_.text.count; ++t) {
            const NameTerm &term = job_.text.terms[t];
            const TermHit::Kind kind = nameHit(term, path, nameStart).kind;
            if (kind == TermHit::Kind::None) {
                if (!hasTerm(dir.mask, t) && !(term.trailingSlash() && foundInAppended(t, dir.pathLen, newLen))) return;
                continue;
            }
            inName |= 1u << t;
            if (kind == TermHit::Kind::Exact) exact |= 1u << t;
        }
        out_.rows.push_back(f);
        if (inName == 0) return;
        const MatchTier tier = tierOf(inName, exact, job_.text.allMask);
        out_.nameHits.push_back(f);
        out_.nameHitTiers.push_back(static_cast<uint8_t>(tier));
        ++out_.tierCount[static_cast<size_t>(tier)];
    }

    const FilterJob &job_;
    std::span<const FileIndex::DirRow> dirs_;
    CancelPoll<kCancellable> poll_;
    bool filterEntries_ = false;
    std::vector<char> path_;
    std::vector<Frame> stack_;
    std::vector<uint32_t> ancestors_;
    ChunkMatches out_;      // the current chunk's matches
    uint32_t next_ = 0;     // the next directory to visit
    uint32_t chunkEnd_ = 0; // end of the current chunk's directory range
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

// Reuse a single chunk's buffer if it is full enough to keep. Otherwise reserve for the actual hits
// and release each chunk's buffer as its contents are copied.
template<bool kCancellable, typename T>
bool concatChunks(std::vector<ChunkMatches> &chunks,
                  std::vector<T> ChunkMatches::*field,
                  std::vector<T> &out,
                  CancelPoll<kCancellable> &poll) {
    if (chunks.size() == 1 && (chunks[0].*field).size() >= (chunks[0].*field).capacity() / 2) {
        out = std::move(chunks[0].*field);
        return true;
    }
    size_t total = 0;
    for (const ChunkMatches &chunk : chunks)
        total += (chunk.*field).size();
    out.reserve(total);
    for (ChunkMatches &chunk : chunks) {
        if (!appendRows(out, chunk.*field, poll)) return false;
        std::vector<T>().swap(chunk.*field);
    }
    return true;
}

// Joins the chunks' matches into rows and, with kRank, ranking. Returns false when cancelled.
template<bool kCancellable, bool kRank>
bool joinChunks(std::vector<ChunkMatches> &chunks,
                std::vector<uint32_t> &rows,
                MatchRanking &ranking,
                CancelPoll<kCancellable> &poll) {
    if (!concatChunks(chunks, &ChunkMatches::rows, rows, poll)) return false;
    if constexpr (kRank) {
        for (const ChunkMatches &chunk : chunks)
            for (size_t tier = 0; tier < kMatchTierCount; ++tier)
                ranking.tierCount[tier] += chunk.tierCount[tier];
        if (!concatChunks(chunks, &ChunkMatches::nameHits, ranking.nameHits, poll)
            || !concatChunks(chunks, &ChunkMatches::nameHitTiers, ranking.nameHitTiers, poll))
            return false;
        ranking.tierCount[static_cast<size_t>(MatchTier::ViaFolders)] =
            static_cast<uint32_t>(rows.size() - ranking.nameHits.size());
    }
    return true;
}

// Flat parallel scan over [fileBegin, fileEnd) for metadata-only queries: skips directory walking and NameStore.
template<bool kCancellable>
bool filterEntriesOnly(const FilterJob &job,
                       int requestedThreads,
                       CancelTicket cancel,
                       std::vector<uint32_t> &rows,
                       CancelPoll<kCancellable> &poll) {
    const FileIndex::DirRow &root = job.index.dir(job.rootDir);
    const uint32_t fileBegin = root.fileBegin;
    const uint32_t totalFiles = root.fileEnd - fileBegin;
    if (totalFiles == 0) return true;

    const uint32_t threads = workerCount(requestedThreads, totalFiles);
    const auto chunkCount = static_cast<uint32_t>(std::min<uint64_t>(totalFiles, threads == 1 ? 1u : threads * kChunksPerThread));
    std::vector<ChunkMatches> chunks(chunkCount);
    const bool filtered = runTasks<kCancellable>(threads, chunkCount, cancel, [&](size_t c, uint32_t) {
        const uint32_t begin = fileBegin + static_cast<uint32_t>((uint64_t(totalFiles) * c) / chunkCount);
        const uint32_t end = fileBegin + static_cast<uint32_t>((uint64_t(totalFiles) * (c + 1)) / chunkCount);
        std::vector<uint32_t> localRows;
        localRows.reserve(end - begin);
        CancelPoll<kCancellable> workerPoll(cancel);
        if (!appendMatchingEntries(job.index, job.entries, job.entryFilter, begin, end, localRows, workerPoll)) return false;
        chunks[c].rows = std::move(localRows);
        return true;
    });
    return filtered && concatChunks(chunks, &ChunkMatches::rows, rows, poll);
}

TextNeedles textNeedlesOf(const FileQuery *query) {
    TextNeedles text;
    if (query == nullptr) return text;
    for (const QueryTerm &term : query->terms) {
        const uint32_t t = text.count++;
        text.needles[t] = term.text;
        text.terms[t] = NameTerm(term.text);
        text.allMask |= 1u << t;
    }
    return text;
}

// kRank: also fills ranking (a query with a text term only; the caller checks).
template<bool kCancellable, bool kRank>
bool runFilter(const QueryRequest &request, std::vector<uint32_t> &rows, MatchRanking &ranking) {
    const FileIndex &index = *request.index;
    const FileIndex::DirRow &root = index.dir(request.rootDir);
    CancelPoll<kCancellable> poll(request.cancel);

    const FilterJob job{index,
                        *request.entries,
                        *request.names,
                        request.rootDir,
                        textNeedlesOf(request.query),
                        EntryFilter::fromQuery(request.query)};
    if (job.entryFilter.matchesNothing) return !poll.cancelled();
    if (job.text.count == 0) {
        if (!job.entryFilter.active()) {
            rows.reserve(root.fileEnd - root.fileBegin);
            return appendRowRange(rows, root.fileBegin, root.fileEnd, poll);
        }
        return filterEntriesOnly<kCancellable>(job, request.threadCount, request.cancel, rows, poll);
    }

    const uint64_t work = uint64_t(root.dirEnd - request.rootDir) + (root.fileEnd - root.fileBegin);
    const uint32_t threads = workerCount(request.threadCount, work);
    const std::vector<uint32_t> bounds = chunkBounds(index, request.rootDir, threads == 1 ? 1 : threads * kChunksPerThread);
    std::vector<ChunkMatches> chunks(bounds.size() - 1);
    using Worker = PathFilterWorker<kCancellable, kRank>;
    const bool filtered = runTasks<kCancellable>(threads, chunks.size(), request.cancel, [&](uint32_t) {
        return Worker(job, request.cancel);
    }, [&](size_t c, Worker &worker) { return worker.filterChunk(bounds[c], bounds[c + 1], chunks[c]); });
    return filtered && joinChunks<kCancellable, kRank>(chunks, rows, ranking, poll);
}

} // namespace

bool filterRows(const QueryRequest &request, bool rank, std::vector<uint32_t> &rows, MatchRanking &ranking) {
    if (request.cancel.enabled())
        return rank ? runFilter<true, true>(request, rows, ranking) : runFilter<true, false>(request, rows, ranking);
    return rank ? runFilter<false, true>(request, rows, ranking) : runFilter<false, false>(request, rows, ranking);
}

} // namespace ldirstat::detail
