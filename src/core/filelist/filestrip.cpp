#include "filestrip.h"

#include "filesortkeys.h"

#include <algorithm>
#include <atomic>
#include <thread>

namespace ldirstat {

namespace {

// Fewer hits than this per thread run on fewer threads (the runner's rule).
constexpr size_t kMinHitsPerThread = size_t(1) << 15u;

struct Candidate {
    uint8_t tier = 0;
    uint64_t key = 0; // the sort key, mapped so that ascending is the requested order
    uint32_t row = 0;
    EntryRef ref;
};

// (tier, sort key, row), with the key mapping of the row sort (filesortkeys.h).
class StripOrder {
public:
    explicit StripOrder(const QueryRequest &request)
        : request_(request),
          files_(request.index->fileRefs()) {}

    Candidate candidate(uint32_t row, uint8_t tier) const {
        const EntryRef ref = files_[row];
        return {tier, keyOf(row, ref), row, ref};
    }

    bool operator()(const Candidate &a, const Candidate &b) const {
        if (a.tier != b.tier) return a.tier < b.tier;
        if (a.key != b.key) return a.key < b.key;
        const SortKey key = request_.sort.key;
        if (key == SortKey::Name || key == SortKey::Folder) {
            const int c =
                compareFoldedTail(nameOf(a.ref), nameOf(b.ref), key == SortKey::Folder ? kFolderTailFrom : kNameTailFrom);
            if (c != 0) return request_.sort.descending ? c > 0 : c < 0;
        }
        return a.row < b.row;
    }

private:
    std::string_view nameOf(EntryRef ref) const { return request_.names->getUnlocked((*request_.entries)[ref].name); }

    // Folder: a plain O(log D) directory lookup. The strip sees name hits only, and this order is shared
    // by every worker, so there is no cursor.
    uint64_t keyOf(uint32_t row, EntryRef ref) const {
        const DirEntry &entry = (*request_.entries)[ref];
        const bool descending = request_.sort.descending;
        switch (request_.sort.key) {
        case SortKey::None: return 0;
        case SortKey::Name: {
            const uint64_t key = foldedPrefixKey(nameOf(ref));
            return descending ? ~key : key;
        }
        case SortKey::Size: return descending ? numericKey<SortKey::Size, true>(entry) : numericKey<SortKey::Size, false>(entry);
        case SortKey::Modified:
            return descending ? numericKey<SortKey::Modified, true>(entry) : numericKey<SortKey::Modified, false>(entry);
        case SortKey::Links:
            return descending ? numericKey<SortKey::Links, true>(entry) : numericKey<SortKey::Links, false>(entry);
        case SortKey::Owner:
            return descending ? numericKey<SortKey::Owner, true>(entry) : numericKey<SortKey::Owner, false>(entry);
        case SortKey::Group:
            return descending ? numericKey<SortKey::Group, true>(entry) : numericKey<SortKey::Group, false>(entry);
        case SortKey::Permissions:
            return descending ? numericKey<SortKey::Permissions, true>(entry) : numericKey<SortKey::Permissions, false>(entry);
        case SortKey::Folder: {
            const uint32_t rank = request_.index->dirRank(request_.index->dirOfFile(row));
            return descending ? folderKey<true>(rank, nameOf(ref)) : folderKey<false>(rank, nameOf(ref));
        }
        }
        return 0;
    }

    const QueryRequest &request_;
    std::span<const EntryRef> files_;
};

// Keeps the best k candidates of hits [begin, end) in `best`, sorted. `best` must have room for k + 1, so
// nothing here allocates. Returns false when cancelled.
bool collectBest(const MatchRanking &ranking,
                 size_t begin,
                 size_t end,
                 const StripOrder &less,
                 size_t k,
                 CancelTicket cancel,
                 std::vector<Candidate> &best) {
    CancelPoll<true> poll(cancel);
    for (size_t i = begin; i < end; ++i) {
        if (poll.charge(1)) return false;
        const uint8_t tier = ranking.nameHitTiers[i];
        // Most hits lose on the tier alone, before their entry is read.
        if (best.size() == k && tier > best.back().tier) continue;
        const Candidate candidate = less.candidate(ranking.nameHits[i], tier);
        if (best.size() == k && !less(candidate, best.back())) continue;
        best.insert(std::upper_bound(best.begin(), best.end(), candidate, less), candidate);
        if (best.size() > k) best.pop_back();
    }
    return true;
}

} // namespace

std::vector<uint32_t> selectStrip(const MatchRanking &ranking, const QueryRequest &request, size_t k) {
    if (k == 0 || ranking.nameHits.empty() || request.index == nullptr || request.entries == nullptr || request.names == nullptr)
        return {};
    // Each thread keeps the top k of one range of hits; the best k of those are the strip.
    const size_t n = ranking.nameHits.size();
    const size_t threads = std::clamp<size_t>(n / kMinHitsPerThread, 1, static_cast<size_t>(std::max(request.threadCount, 1)));
    const StripOrder less(request);
    std::vector<std::vector<Candidate>> best(threads);
    for (std::vector<Candidate> &part : best)
        part.reserve(k + 1);
    std::atomic<bool> cancelled{false};
    auto collect = [&](size_t part) {
        if (!collectBest(ranking, n * part / threads, n * (part + 1) / threads, less, k, request.cancel, best[part]))
            cancelled.store(true, std::memory_order_relaxed);
    };
    {
        std::vector<std::jthread> workers;
        workers.reserve(threads - 1);
        for (size_t part = 1; part < threads; ++part)
            workers.emplace_back(collect, part);
        collect(0);
    }
    if (cancelled.load(std::memory_order_relaxed)) return {};

    std::vector<Candidate> merged;
    merged.reserve(threads * k);
    for (const std::vector<Candidate> &part : best)
        merged.insert(merged.end(), part.begin(), part.end());
    std::sort(merged.begin(), merged.end(), less);
    std::vector<uint32_t> rows(std::min(k, merged.size()));
    std::transform(merged.begin(),
                   merged.begin() + static_cast<std::ptrdiff_t>(rows.size()),
                   rows.begin(),
                   [](const Candidate &c) { return c.row; });
    return rows;
}

bool stripVisible(const MatchRanking &ranking, std::span<const uint32_t> mainRows, std::span<const uint32_t> strip) {
    const auto tiers = std::count_if(ranking.tierCount.begin(), ranking.tierCount.end(), [](uint32_t n) { return n != 0; });
    if (tiers < 2 || strip.empty()) return false;
    const bool repeatsHead = mainRows.size() >= strip.size() && std::equal(strip.begin(), strip.end(), mainRows.begin());
    return !repeatsHead;
}

} // namespace ldirstat
