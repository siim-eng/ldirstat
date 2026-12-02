#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "filelist/filequery.h"
#include "filelist/filequeryrunner.h"

namespace ldirstat {

// One published File List result (docs/research/file-filter-ranking.md §c.4). The window shows exactly one
// snapshot: its rows, strip, highlight query and sort order are published together, so a late job can
// never put its rows under a newer header or highlight. Immutable once published; a re-sort publishes a
// new snapshot that shares the query and the ranking.
struct FileListSnapshot {
    std::shared_ptr<const std::vector<uint32_t>> rows; // the main list in `sort` order, never null
    std::shared_ptr<const MatchRanking> ranking;       // null unless the filter found name hits
    std::shared_ptr<const FileQuery> query;            // the query of the rows, for highlights; never null
    std::vector<uint32_t> strip;                       // shown "Best name matches" rows; empty: no strip
    SortSpec sort;
    uint64_t bytes = 0; // allocated size of the rows

    // No rows, the empty query, the default order.
    static std::shared_ptr<const FileListSnapshot> empty();

    // Picks the strip for request.sort, which must be the order of `rows`: empty unless it is visible
    // (filestrip.h). Runs on a worker; reads the stores through request.
    void pickStrip(const QueryRequest &request);
};

} // namespace ldirstat
