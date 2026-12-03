#pragma once

// The filter step of runFileQuery. Internal to src/core/filelist: the UI does not include this header.

#include <cstdint>
#include <vector>

#include "filequeryrunner.h"

namespace ldirstat::detail {

// Appends the file rows below request.rootDir that match request.query to `rows` (empty on entry), in
// preorder. With rank, also fills ranking; the caller passes rank only for a query with a text term.
// Expects a request that runFileQuery has validated. Returns false when cancelled.
bool filterRows(const QueryRequest &request, bool rank, std::vector<uint32_t> &rows, MatchRanking &ranking);

} // namespace ldirstat::detail
