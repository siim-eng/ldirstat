#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "cancelticket.h"
#include "fileindex.h"
#include "filematch.h"
#include "filequery.h"

namespace ldirstat {

// Unknown values (Modified 0; Owner, Group, or Permissions with mode 0) sort last in both directions.
// Ties always break by ascending row.
enum class SortKey : uint8_t {
    None,
    Name,
    Size,
    Modified,
    Links,
    Owner,
    Group,
    Permissions,
    Folder,
};

struct SortSpec {
    SortKey key = SortKey::Size;
    bool descending = true;
};

// All pointers, including the ticket counter, are borrowed until the synchronous call returns.
// Stores must stay unchanged while the job runs (workers call NameStore::getUnlocked()).
struct QueryRequest {
    const FileIndex *index = nullptr;
    const DirEntryStore *entries = nullptr;
    const NameStore *names = nullptr;
    uint32_t rootDir = 0;
    ListMode mode = ListMode::Files;
    const FileQuery *query = nullptr;
    SortSpec sort;
    int threadCount = 1;
    CancelTicket cancel;
    bool rankMatches = false;
};

struct MatchRanking {
    // Row IDs and corresponding tier bytes stay in preorder across sorts.
    std::vector<uint32_t> nameHits;
    std::vector<uint8_t> nameHitTiers;
    std::array<uint32_t, kMatchTierCount> tierCount{}; // Includes folder-only matches.

    bool empty() const { return nameHits.empty(); }
};

struct QueryResult {
    std::vector<uint32_t> rows{};
    MatchRanking ranking{};
    uint64_t generation = 0;
    bool cancelled = false;
    bool invalid = false;
};

struct SortResult {
    bool cancelled = false;
};

// Invalid and cancelled jobs retain the index generation and publish no rows or ranking.
QueryResult runFileQuery(const QueryRequest &request);

// Reorder an existing subset. None restores preorder. Cancellation leaves rows unchanged.
SortResult sortFileRows(std::vector<uint32_t> &rows, const QueryRequest &request);

} // namespace ldirstat
