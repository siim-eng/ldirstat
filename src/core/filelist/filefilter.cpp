#include "filefilter.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "filecategorizer.h"
#include "fileparallel.h"

namespace ldirstat::detail {
namespace {

using Rows = std::vector<uint32_t>;
using Range = FileIndex::RowRange;

struct Metadata {
    explicit Metadata(const FileQuery &query)
        : active(query.hasEntryFilter()),
          type(query.typeFilter) {
        if (query.modifiedTime) {
            // Zero is the unknown sentinel. [0,0] becomes an empty interval.
            first = std::max(1u, query.modifiedTime->minMinutes);
            last = query.modifiedTime->maxMinutes;
        }
    }

    bool accepts(const DirEntry &entry) const {
        if (!entry.isFile()) return false;
        if (first != 0) {
            const uint32_t minutes = entry.modifiedMinutes();
            if (minutes < first || minutes > last) return false;
        }
        switch (type.kind) {
        case TypeFilter::Kind::Category: return FileCategorizer::categoryForType(entry.fileType) == type.category;
        case TypeFilter::Kind::FileType: return entry.fileType == type.fileType;
        case TypeFilter::Kind::None: return true;
        }
        return false;
    }

    bool active;
    TypeFilter type;
    uint32_t first = 0;
    uint32_t last = UINT32_MAX;
};

template<bool kEnabled>
bool scanEntries(const QueryRequest &request, const Metadata &metadata, Range files, Rows &rows, CancelPoll<kEnabled> &poll) {
    const auto refs = request.index->fileRefs();
    const auto &entries = *request.entries;
    return forEachPolledSlice(files.begin, files.end, poll, [&](uint32_t begin, uint32_t end) {
        for (uint32_t row = begin; row < end; ++row) {
            if (metadata.accepts(entries[refs[row]])) rows.push_back(row);
        }
    });
}

struct Matches {
    Rows rows;
    MatchRanking ranking;

    // At most one match and one name hit per row. Reserve address space up front so
    // dense queries never have to relocate a large prefix in the middle of a scan.
    Matches(uint32_t count, bool rank) {
        rows.reserve(count);
        if (rank) {
            ranking.nameHits.reserve(count);
            ranking.nameHitTiers.reserve(count);
        }
    }
};

struct Chunk {
    Range files;
    Range dirs;
    Matches matches{0, false};
};

// A directory and its direct rows stay together. The cumulative cost increases
// strictly even across runs of empty directories.
uint32_t directoryBoundary(const FileIndex &index, uint32_t root, uint64_t target) {
    uint32_t low = root;
    uint32_t high = index.dir(root).dirEnd;
    const uint32_t first = index.dir(root).fileBegin;
    while (low < high) {
        const uint32_t mid = std::midpoint(low, high);
        const uint64_t work = uint64_t{mid - root} + (index.fileBeginOf(mid) - first);
        if (work < target)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

template<bool kEnabled>
bool splitWork(const QueryRequest &request,
               bool path,
               std::vector<Chunk> &chunks,
               uint32_t &threads,
               CancelPoll<kEnabled> &poll) {
    const auto &index = *request.index;
    const auto &root = index.dir(request.rootDir);
    const uint64_t files = root.fileEnd - root.fileBegin;
    const uint64_t work = files + (path ? root.dirEnd - request.rootDir : 0);
    threads = workerCount(request.threadCount, work);
    const uint32_t count = threads == 1 ? 1 : threads * 4;
    chunks.reserve(count);

    uint32_t dir = request.rootDir;
    uint32_t row = root.fileBegin;
    for (uint32_t i = 1; i <= count; ++i) {
        if (poll.charge(1)) return false;
        const uint64_t target = work * i / count;
        if (path) {
            const uint32_t end = directoryBoundary(index, request.rootDir, target);
            if (dir == end) continue; // Multiple targets landed in one large directory.
            const uint32_t nextRow = index.fileBeginOf(end);
            chunks.push_back({{row, nextRow}, {dir, end}});
            dir = end;
            row = nextRow;
        } else {
            const auto nextRow = root.fileBegin + static_cast<uint32_t>(target);
            chunks.push_back({{row, nextRow}, {}});
            row = nextRow;
        }
    }
    return true;
}

struct Terms {
    explicit Terms(const FileQuery &query)
        : count(static_cast<uint32_t>(query.terms.size())),
          all((1u << count) - 1) {
        for (uint32_t i = 0; i < count; ++i)
            words[i] = NameTerm(query.terms[i].text);
    }

    uint32_t count;
    uint32_t all;
    std::array<NameTerm, kMaxTextTerms> words;

    uint32_t matchingTerms(std::string_view path, size_t previous, uint32_t mask, bool isFile) const {
        for (uint32_t i = 0; i < count; ++i) {
            if (mask & (1u << i)) continue;
            const auto &word = words[i];
            // An absent term must reach the append. Only terms containing '/'
            // can cross the preceding separator.
            const size_t overlap = word.lastSlash == NameTerm::kNoSlash ? 0 : std::min(previous, word.text.size() - 1);
            if (path.find(word.text, previous - overlap) != std::string_view::npos)
                mask |= 1u << i;
            else if (isFile)
                break; // A folder still needs the remaining bits for its descendants.
        }
        return mask;
    }

    std::optional<MatchTier> classify(std::string_view path, size_t nameStart, uint32_t folders) const {
        uint32_t inName = 0;
        uint32_t exact = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const TermHit hit = nameHit(words[i], path, nameStart);
            const uint32_t bit = 1u << i;
            if (hit.inName()) {
                inName |= bit;
                if (hit.kind == TermHit::Kind::Exact) exact |= bit;
            } else if (!(folders & bit)) {
                return std::nullopt;
            }
        }
        return tierOf(inName, exact, all);
    }
};

template<bool kEnabled, bool kRank> class PathWorker {
public:
    PathWorker(const QueryRequest &request, const Terms &terms, const Metadata &metadata)
        : request_(request),
          terms_(terms),
          metadata_(metadata),
          poll_(request.cancel) {}

    bool scan(Chunk &chunk) {
        Matches matches(chunk.files.size(), kRank);
        const auto &index = *request_.index;
        stack_.clear();
        // Queue the chain backwards, then visit it in the same loop as new directories.
        for (uint32_t d = chunk.dirs.begin; d != request_.rootDir;) {
            if (poll_.charge(1)) return false;
            d = index.dir(d).parentDir;
            ancestors_.push_back(d);
        }

        uint32_t next = chunk.dirs.begin;
        while (next < chunk.dirs.end) {
            if (poll_.charge(1)) return false;
            const bool recovering = !ancestors_.empty();
            const uint32_t d = recovering ? ancestors_.back() : next++;
            if (recovering) ancestors_.pop_back();
            const auto &dir = index.dir(d);
            if (!enter(d, dir)) return false;
            const Frame &folder = stack_.back();
            if (!kRank && folder.mask == terms_.all) {
                // A recovered ancestor can start before this chunk and end after it.
                const Range overlap{std::max(dir.fileBegin, chunk.files.begin), std::min(dir.fileEnd, chunk.files.end)};
                if (metadata_.active) {
                    if (!scanEntries(request_, metadata_, overlap, matches.rows, poll_)) return false;
                } else if (!appendRowRange(matches.rows, overlap.begin, overlap.end, poll_)) {
                    return false;
                }
                ancestors_.clear();
                next = dir.dirEnd;
            } else if (!recovering) {
                if (!scanFiles(dir, folder, matches)) return false;
            }
        }
        chunk.matches = std::move(matches);
        return true;
    }

private:
    struct Frame {
        uint32_t dir;
        uint32_t mask;
        size_t length;
    };

    // Frames keep offsets, never views into this buffer. Only the live prefix
    // survives a growth, and each file overwrites the preceding file's suffix.
    bool grow(size_t prefix, size_t required) {
        const size_t capacity = std::max(required, capacity_ * 2);
        auto bytes = std::make_unique_for_overwrite<char[]>(capacity);
        for (size_t pos = 0; pos < prefix;) {
            if (poll_.cancelled()) return false;
            const size_t count = kEnabled ? std::min<size_t>(prefix - pos, 4096) : prefix - pos;
            std::copy_n(path_.get() + pos, count, bytes.get() + pos);
            pos += count;
        }
        path_ = std::move(bytes);
        capacity_ = capacity;
        return true;
    }

    bool enter(uint32_t d, const FileIndex::DirRow &dir) {
        if (d == request_.rootDir) {
            stack_.push_back({d, 0, 0});
            return true;
        }
        while (stack_.back().dir != dir.parentDir) {
            if (poll_.charge(1)) return false;
            stack_.pop_back();
        }
        const Frame parent = stack_.back();
        const auto name = request_.names->getUnlocked((*request_.entries)[dir.ref].name);
        const size_t length = parent.length + name.size() + 1;
        if (length > capacity_ && !grow(parent.length, length)) return false;
        std::transform(name.begin(), name.end(), path_.get() + parent.length, foldAscii);
        // Every non-root directory owns its separator. A term ending in '/'
        // therefore qualifies here even for files directly in this folder.
        path_[length - 1] = '/';
        const uint32_t mask = terms_.matchingTerms({path_.get(), length}, parent.length, parent.mask, false);
        stack_.push_back({d, mask, length});
        return true;
    }

    bool scanFiles(const FileIndex::DirRow &dir, const Frame &folder, Matches &matches) {
        const auto refs = request_.index->fileRefs();
        const auto &entries = *request_.entries;
        const auto &names = *request_.names;
        for (uint32_t slice = dir.fileBegin; slice < dir.directFileEnd;) {
            const uint32_t count =
                kEnabled ? std::min(kCancelCheckInterval, dir.directFileEnd - slice) : dir.directFileEnd - slice;
            if (poll_.charge(count)) return false;
            const uint32_t end = slice + count;
            for (uint32_t row = slice; row < end; ++row) {
                const DirEntry &entry = entries[refs[row]];
                if (metadata_.active && !metadata_.accepts(entry)) continue;
                const auto name = names.getUnlocked(entry.name);
                const size_t length = folder.length + name.size();
                if (length > capacity_ && !grow(folder.length, length)) return false;
                std::transform(name.begin(), name.end(), path_.get() + folder.length, foldAscii);
                const std::string_view path(path_.get(), length);
                if constexpr (kRank) {
                    const auto tier = terms_.classify(path, folder.length, folder.mask);
                    if (!tier) continue;
                    if (*tier != MatchTier::ViaFolders) {
                        const auto byte = static_cast<uint8_t>(*tier);
                        matches.ranking.nameHits.push_back(row);
                        matches.ranking.nameHitTiers.push_back(byte);
                        ++matches.ranking.tierCount[byte];
                    }
                } else {
                    if (terms_.matchingTerms(path, folder.length, folder.mask, true) != terms_.all) continue;
                }
                matches.rows.push_back(row);
            }
            slice = end;
        }
        return true;
    }

    const QueryRequest &request_;
    const Terms &terms_;
    const Metadata &metadata_;
    CancelPoll<kEnabled> poll_;
    std::deque<uint32_t> ancestors_;
    std::deque<Frame> stack_;
    size_t capacity_ = 512;
    std::unique_ptr<char[]> path_ = std::make_unique_for_overwrite<char[]>(capacity_);
};

// Keep classification and subtree skipping out of each other's inner loops.
template<bool kEnabled, bool kRank>
bool scanPaths(const QueryRequest &request,
               const Terms &terms,
               const Metadata &metadata,
               uint32_t threads,
               std::vector<Chunk> &chunks) {
    auto makeWorker = [&](uint32_t) {
        return PathWorker<kEnabled, kRank>(request, terms, metadata);
    };
    auto scan = [&](size_t i, auto &worker) {
        return worker.scan(chunks[i]);
    };
    return runTasks<kEnabled>(threads, chunks.size(), request.cancel, makeWorker, scan);
}

template<bool kEnabled, bool kRank>
bool scanFileNames(const QueryRequest &request,
                   const Terms &terms,
                   const Metadata &metadata,
                   uint32_t threads,
                   std::vector<Chunk> &chunks) {
    struct Worker {
        explicit Worker(CancelTicket cancel)
            : poll(cancel) {}
        CancelPoll<kEnabled> poll;
        std::string folded;
    };

    const auto refs = request.index->fileRefs();
    const auto &entries = *request.entries;
    const auto &names = *request.names;
    auto makeWorker = [&](uint32_t) {
        return Worker(request.cancel);
    };
    auto scan = [&](size_t i, Worker &worker) {
        auto &chunk = chunks[i];
        Matches matches(chunk.files.size(), kRank);
        const bool ok = forEachPolledSlice(chunk.files.begin, chunk.files.end, worker.poll, [&](uint32_t begin, uint32_t end) {
            for (uint32_t row = begin; row < end; ++row) {
                const DirEntry &entry = entries[refs[row]];
                if (metadata.active && !metadata.accepts(entry)) continue;
                const auto name = names.getUnlocked(entry.name);
                if (worker.folded.size() < name.size()) worker.folded.resize(name.size());
                std::transform(name.begin(), name.end(), worker.folded.begin(), foldAscii);
                const std::string_view folded(worker.folded.data(), name.size());
                if constexpr (kRank) {
                    const auto tier = terms.classify(folded, 0, 0);
                    if (!tier) continue;
                    const auto byte = static_cast<uint8_t>(*tier);
                    matches.ranking.nameHits.push_back(row);
                    matches.ranking.nameHitTiers.push_back(byte);
                    ++matches.ranking.tierCount[byte];
                } else {
                    if (terms.matchingTerms(folded, 0, 0, true) != terms.all) continue;
                }
                matches.rows.push_back(row);
            }
        });
        if (!ok) return false;
        chunk.matches = std::move(matches);
        return true;
    };
    return runTasks<kEnabled>(threads, chunks.size(), request.cancel, makeWorker, scan);
}

template<bool kEnabled>
bool scanMetadata(const QueryRequest &request, const Metadata &metadata, uint32_t threads, std::vector<Chunk> &chunks) {
    auto scan = [&](size_t i, uint32_t) {
        CancelPoll<kEnabled> poll(request.cancel);
        auto &chunk = chunks[i];
        Matches matches(chunk.files.size(), false);
        if (!scanEntries(request, metadata, chunk.files, matches.rows, poll)) return false;
        chunk.matches = std::move(matches);
        return true;
    };
    return runTasks<kEnabled>(threads, chunks.size(), request.cancel, scan);
}

template<bool kEnabled>
bool joinChunks(std::vector<Chunk> &chunks, bool rank, Rows &rows, MatchRanking &ranking, CancelPoll<kEnabled> &poll) {
    size_t count = 0;
    size_t hits = 0;
    for (const auto &chunk : chunks) {
        if (poll.charge(1)) return false;
        count += chunk.matches.rows.size();
        hits += chunk.matches.ranking.nameHits.size();
    }

    // Move dense single buffers independently: a broad folder match can have very few name hits.
    if (chunks.size() == 1) {
        auto &part = chunks.front().matches;
        if (count * 2 >= part.rows.capacity()) rows.swap(part.rows);
        if (hits * 2 >= part.ranking.nameHits.capacity()) {
            ranking.nameHits.swap(part.ranking.nameHits);
            ranking.nameHitTiers.swap(part.ranking.nameHitTiers);
        }
    }
    rows.reserve(count);
    ranking.nameHits.reserve(hits);
    ranking.nameHitTiers.reserve(hits);
    for (auto &chunk : chunks) {
        if (poll.charge(1)) return false;
        auto &part = chunk.matches;
        if (!appendRows(rows, part.rows, poll)) return false;
        if (rank) {
            if (!appendRows(ranking.nameHits, part.ranking.nameHits, poll)) return false;
            if (!appendRows(ranking.nameHitTiers, part.ranking.nameHitTiers, poll)) return false;
            for (size_t i = 0; i < kMatchTierCount; ++i)
                ranking.tierCount[i] += part.ranking.tierCount[i];
        }
        part = Matches(0, false);
    }
    if (rank) ranking.tierCount[static_cast<size_t>(MatchTier::ViaFolders)] = static_cast<uint32_t>(count - hits);
    return !poll.cancelled();
}

} // namespace

bool filterRows(const QueryRequest &request, bool rank, std::vector<uint32_t> &rows, MatchRanking &ranking) {
    auto filter = [&]<bool kEnabled>(CancelPoll<kEnabled> poll) {
        const auto &root = request.index->dir(request.rootDir);
        if (!request.query || request.query->empty()) {
            rows.reserve(root.fileEnd - root.fileBegin);
            return appendRowRange(rows, root.fileBegin, root.fileEnd, poll);
        }

        const Metadata metadata(*request.query);
        const bool hasText = request.query->hasText();
        const bool fileName = hasText && request.query->scope == TextScope::FileName;
        const bool path = hasText && !fileName;
        const Terms terms(*request.query);
        if (fileName) {
            for (uint32_t i = 0; i < terms.count; ++i) {
                if (terms.words[i].lastSlash != NameTerm::kNoSlash) return !poll.cancelled();
            }
        }

        std::vector<Chunk> chunks;
        uint32_t threads = 0;
        if (!splitWork(request, path, chunks, threads, poll)) return false;
        bool ok = false;
        if (!hasText) {
            ok = scanMetadata<kEnabled>(request, metadata, threads, chunks);
        } else if (fileName) {
            ok = rank ? scanFileNames<kEnabled, true>(request, terms, metadata, threads, chunks)
                      : scanFileNames<kEnabled, false>(request, terms, metadata, threads, chunks);
        } else {
            ok = rank ? scanPaths<kEnabled, true>(request, terms, metadata, threads, chunks)
                      : scanPaths<kEnabled, false>(request, terms, metadata, threads, chunks);
        }
        return ok && joinChunks(chunks, rank, rows, ranking, poll);
    };
    return request.cancel.enabled() ? filter(CancelPoll<true>(request.cancel)) : filter(CancelPoll<false>(request.cancel));
}

} // namespace ldirstat::detail
