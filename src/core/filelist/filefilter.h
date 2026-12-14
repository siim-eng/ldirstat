#pragma once

#include <cstdint>
#include <vector>

#include "filequeryrunner.h"

namespace ldirstat::detail {

// Start with a validated request and empty outputs. Discard both on cancellation.
bool filterRows(const QueryRequest &request, bool rank, std::vector<uint32_t> &rows, MatchRanking &ranking);

} // namespace ldirstat::detail
