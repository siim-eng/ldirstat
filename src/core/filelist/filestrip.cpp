#include "filestrip.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "fileparallel.h"
#include "filesortkeys.h"

namespace ldirstat {
namespace {

struct Candidate {
    uint64_t key;
    uint32_t row;
    uint8_t tier;
};

using Winners = std::vector<Candidate>;

struct StripOrder {
    const QueryRequest &request;
    std::span<const EntryRef> files;
    size_t k = 0;

    std::string_view name(uint32_t row) const { return request.names->getUnlocked((*request.entries)[files[row]].name); }

    bool operator()(const Candidate &a, const Candidate &b) const {
        if (a.tier != b.tier) return a.tier < b.tier;
        if (a.key != b.key) return a.key < b.key;
        const SortSpec sort = request.sort;
        if (sort.key == SortKey::Name || sort.key == SortKey::Folder) {
            const size_t from = sort.key == SortKey::Name ? kNameTailFrom : kFolderTailFrom;
            const int tail = compareFoldedTail(name(a.row), name(b.row), from);
            if (tail) return sort.descending ? tail > 0 : tail < 0;
        }
        return a.row < b.row;
    }

    bool insert(Winners &best, const Candidate &hit) const {
        if (best.size() == k && !(*this)(hit, best.back())) return false;
        const auto pos = std::lower_bound(best.begin(), best.end(), hit, *this);
        best.insert(pos, hit);
        if (best.size() > k) best.pop_back();
        return true;
    }
};

template<SortKey column, bool descending>
uint64_t readKey([[maybe_unused]] const FileIndex &index,
                 [[maybe_unused]] std::span<const EntryRef> files,
                 [[maybe_unused]] const DirEntryStore &entries,
                 [[maybe_unused]] const NameStore &names,
                 [[maybe_unused]] uint32_t row) {
    if constexpr (column == SortKey::None) {
        return 0;
    } else {
        const DirEntry &entry = entries[files[row]];
        if constexpr (column == SortKey::Name) {
            const uint64_t prefix = foldedPrefixKey(names.getUnlocked(entry.name));
            return descending ? ~prefix : prefix;
        } else if constexpr (column == SortKey::Folder) {
            return folderKey<descending>(index.dirRank(index.dirOfFile(row)), names.getUnlocked(entry.name));
        } else {
            return numericKey<column, descending>(entry);
        }
    }
}

template<bool kEnabled, SortKey column, bool descending>
Winners scanColumn(const MatchRanking &ranking, const StripOrder &order, uint32_t begin, uint32_t end) {
    Winners best;
    // The first worker's list also holds the final result after the join.
    best.reserve((begin == 0 ? order.k : std::min<size_t>(order.k, end - begin)) + 1);
    const auto &index = *order.request.index;
    const auto files = order.files;
    const auto &entries = *order.request.entries;
    const auto &names = *order.request.names;
    const uint8_t *tiers = ranking.nameHitTiers.data();
    const uint32_t *rows = ranking.nameHits.data();
    const size_t k = order.k;

    CancelPoll<kEnabled> poll(order.request.cancel);
    const bool complete = detail::forEachPolledSlice(begin, end, poll, [&](uint32_t first, uint32_t last) {
        for (uint32_t i = first; i < last; ++i) {
            const uint8_t tier = tiers[i];
            const bool full = best.size() == k;
            // Only a strictly worse tier can be rejected without a column lookup.
            if (full && tier > best.back().tier) continue;
            const uint32_t row = rows[i];
            const uint64_t key = readKey<column, descending>(index, files, entries, names, row);
            if (full && tier == best.back().tier && key > best.back().key) continue;
            order.insert(best, {key, row, tier});
        }
    });
    if (!complete) return {};
    return best;
}

template<bool kEnabled, bool descending>
Winners scanHits(const MatchRanking &ranking, const StripOrder &order, uint32_t begin, uint32_t end) {
    switch (order.request.sort.key) {
    case SortKey::Name: return scanColumn<kEnabled, SortKey::Name, descending>(ranking, order, begin, end);
    case SortKey::Size: return scanColumn<kEnabled, SortKey::Size, descending>(ranking, order, begin, end);
    case SortKey::Modified: return scanColumn<kEnabled, SortKey::Modified, descending>(ranking, order, begin, end);
    case SortKey::Links: return scanColumn<kEnabled, SortKey::Links, descending>(ranking, order, begin, end);
    case SortKey::Owner: return scanColumn<kEnabled, SortKey::Owner, descending>(ranking, order, begin, end);
    case SortKey::Group: return scanColumn<kEnabled, SortKey::Group, descending>(ranking, order, begin, end);
    case SortKey::Permissions: return scanColumn<kEnabled, SortKey::Permissions, descending>(ranking, order, begin, end);
    case SortKey::Folder: return scanColumn<kEnabled, SortKey::Folder, descending>(ranking, order, begin, end);
    default: return scanColumn<kEnabled, SortKey::None, false>(ranking, order, begin, end);
    }
}

template<bool kEnabled> std::vector<uint32_t> select(const MatchRanking &ranking, const StripOrder &order) {
    const uint64_t count = ranking.nameHits.size();
    const auto groups = static_cast<uint32_t>(count / detail::kMinWorkPerThread);
    const auto limit = static_cast<uint32_t>(std::max(1, order.request.threadCount));
    const uint32_t workers = std::clamp(groups, 1u, limit);
    std::vector<Winners> local(workers);
    const bool descending = order.request.sort.descending;
    detail::runWorkers(workers, [&](uint32_t worker) {
        const auto begin = static_cast<uint32_t>(count * worker / workers);
        const auto end = static_cast<uint32_t>(count * (worker + 1) / workers);
        local[worker] = descending ? scanHits<kEnabled, true>(ranking, order, begin, end)
                                   : scanHits<kEnabled, false>(ranking, order, begin, end);
    });

    // Every partition has hits and k is positive, so an empty result means cancellation.
    // A hit outside its local top k already has k better hits in that partition alone.
    if (std::ranges::any_of(local, [](const Winners &hits) { return hits.empty(); })) return {};
    CancelPoll<kEnabled> poll(order.request.cancel);
    auto &best = local.front();
    for (uint32_t worker = 1; worker < workers; ++worker) {
        for (const auto &hit : local[worker]) {
            if (poll.charge(1)) return {};
            if (!order.insert(best, hit)) break; // The rest of this sorted list is no better.
        }
    }

    std::vector<uint32_t> rows;
    rows.reserve(best.size());
    for (const auto &hit : best) {
        if (poll.charge(1)) return {};
        rows.push_back(hit.row);
    }
    return rows;
}

} // namespace

std::vector<uint32_t> selectStrip(const MatchRanking &ranking, const QueryRequest &request, size_t k) {
    if (!request.index || !request.entries || !request.names || !k || ranking.empty()) return {};
    const StripOrder order{request, request.index->fileRefs(), std::min(k, ranking.nameHits.size())};
    return request.cancel.enabled() ? select<true>(ranking, order) : select<false>(ranking, order);
}

bool stripVisible(const MatchRanking &ranking, std::span<const uint32_t> mainRows, std::span<const uint32_t> strip) {
    if (strip.empty()) return false;
    const auto tiers = std::ranges::count_if(ranking.tierCount, [](uint32_t count) { return count != 0; });
    if (tiers < 2) return false;
    return mainRows.size() < strip.size() || !std::equal(strip.begin(), strip.end(), mainRows.begin());
}

} // namespace ldirstat
