#pragma once

// The sort step of runFileQuery and sortFileRows. Internal to src/core/filelist: the UI does not include
// this header.

#include <cstdint>
#include <span>
#include <vector>

#include "filequeryrunner.h"

namespace ldirstat::detail {

// Writes rows (file rows of request.index) ordered by request.sort into `sorted` (empty on entry).
// Uses index, entries, names, sort, threadCount and cancel. Returns false when cancelled; `sorted` is
// then incomplete.
bool sortRows(const QueryRequest &request, const std::vector<uint32_t> &rows, std::vector<uint32_t> &sorted);

// Writes the directory indices 1 .. dirs.size() - 1 (every directory but the root) ordered by ASCII-folded
// name, folded-equal names by index, into `sorted` (empty on entry). Runs on the calling thread in bounded
// blocks with a polled merge. Returns false when cancelled; `sorted` is then incomplete.
bool sortDirsByName(const DirEntryStore &entries,
                    const NameStore &names,
                    std::span<const FileIndex::DirRow> dirs,
                    std::vector<uint32_t> &sorted,
                    CancelTicket cancel);

} // namespace ldirstat::detail
