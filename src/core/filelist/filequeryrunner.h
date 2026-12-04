#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "cancelticket.h"
#include "direntrystore.h"
#include "fileindex.h"
#include "filematch.h"
#include "filequery.h"
#include "namestore.h"

namespace ldirstat {

enum class SortKey : uint8_t {
    None,     // preorder (row order), the filter's own output order
    Name,     // ASCII-folded file name
    Size,     // allocatedSize
    Modified, // modifiedMinutes(); unknown (0) sorts last in both directions
    Links,    // hardLinks
    // The next three are unknown when mode is 0 (the entry could not be stat'ed); unknown sorts last in
    // both directions.
    Owner,       // uid, by number
    Group,       // gid, by number
    Permissions, // mode & 07777 (permission, setuid/setgid and sticky bits)
    // Folder rank of the file's directory (FileIndex::dirRank: folder tree order, siblings by folded name),
    // then the folded file name like Name. Files directly in the listed folder come first ascending.
    Folder,
};

// Ties are always broken by ascending row (preorder), so every order is deterministic. Descending reverses
// the key (for Folder: the rank and the name) but never the row tie-break.
struct SortSpec {
    SortKey key = SortKey::Size;
    bool descending = true;
};

// The stores and the index must not change while a job runs: names are read with NameStore::getUnlocked().
struct QueryRequest {
    const FileIndex *index = nullptr;
    const DirEntryStore *entries = nullptr;
    const NameStore *names = nullptr;
    uint32_t rootDir = 0; // directory index in `index`
    ListMode mode = ListMode::Files;
    const FileQuery *query = nullptr; // null: the empty query
    SortSpec sort;
    int threadCount = 1; // the calling thread is one of them
    CancelTicket cancel;
    // Collect name-hit tiers for the same result rows. Ranking requires reading each matching file's name.
    bool rankMatches = false;
};

// Populated only for ranked queries with text terms. Folder-only matches contribute to tierCount alone.
struct MatchRanking {
    std::vector<uint32_t> nameHits;                    // file rows with a name hit, in preorder
    std::vector<uint8_t> nameHitTiers;                 // MatchTier of the corresponding nameHits row
    std::array<uint32_t, kMatchTierCount> tierCount{}; // total result rows per MatchTier

    bool empty() const { return nameHits.empty(); }
};

struct QueryResult {
    std::vector<uint32_t> rows; // file rows of the index; empty unless the job completed
    MatchRanking ranking;       // unaffected by the sort: nameHits stay in preorder
    uint64_t generation = 0;    // index generation the rows refer to
    bool cancelled = false;
    bool invalid = false; // missing stores, root out of range, Directories mode, or an unsupported query
};

struct SortResult {
    bool cancelled = false; // the rows are then unchanged
};

// Filter and sort. Blocking: call it from a worker thread. Extra workers are std::jthreads joined before
// return, also when cancelled. A cancelled job returns empty rows and frees its scratch. A request whose
// ticket has already fired, on entry or before the result is published, always returns cancelled.
QueryResult runFileQuery(const QueryRequest &request);

// Re-sorts rows (file rows of request.index) by request.sort without filtering again. Uses index, entries,
// names, sort, threadCount and cancel. When cancelled, rows are left exactly as they were. A stale ticket
// reports cancelled also for zero or one row.
SortResult sortFileRows(std::vector<uint32_t> &rows, const QueryRequest &request);

} // namespace ldirstat
