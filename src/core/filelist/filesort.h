#pragma once

// The sort step of runFileQuery and sortFileRows. Internal to src/core/filelist: the UI does not include
// this header.

#include <cstdint>
#include <vector>

#include "filequeryrunner.h"

namespace ldirstat::detail {

// Writes rows (file rows of request.index) ordered by request.sort into `sorted` (empty on entry).
// Uses index, entries, names, sort, threadCount and cancel. Returns false when cancelled; `sorted` is
// then incomplete.
bool sortRows(const QueryRequest &request, const std::vector<uint32_t> &rows, std::vector<uint32_t> &sorted);

} // namespace ldirstat::detail
