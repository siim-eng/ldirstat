#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "filelist/filequery.h"
#include "filelist/filequeryrunner.h"

namespace ldirstat {

struct FileListSize {
    uint64_t bytes = 0;
    uint32_t unknown = 0;

    void add(const DirEntry &entry) {
        if (entry.hasUnknownSize())
            ++unknown;
        else
            bytes += entry.allocatedSize;
    }

    FileListSize operator-(FileListSize other) const { return {bytes - other.bytes, unknown - other.unknown}; }
};

// Publish rows, strip, query and sort order together so headers and highlights agree with the displayed rows.
// A re-sort publishes a new snapshot that shares the original query and ranking.
struct FileListSnapshot {
    std::shared_ptr<const std::vector<uint32_t>> rows; // the main list in `sort` order, never null
    std::shared_ptr<const MatchRanking> ranking;       // null unless the filter found name hits
    std::shared_ptr<const FileQuery> query;            // the query of the rows, for highlights; never null
    std::vector<uint32_t> strip;                       // shown "Best name matches" rows; empty: no strip
    std::vector<uint32_t> stripPositions;              // position in rows of each strip copy
    SortSpec sort;
    FileListSize size;

    // No rows, the empty query, the default order.
    static std::shared_ptr<const FileListSnapshot> empty();

    // Picks the strip for request.sort, which must be the order of `rows`: empty unless it is visible
    // (filestrip.h). Runs on a worker; reads the stores through request.
    void pickStrip(const QueryRequest &request);
};

} // namespace ldirstat
