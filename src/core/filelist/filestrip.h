#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "filequeryrunner.h"

namespace ldirstat {

// The "Best name matches" strip above a ranked File List (docs/research/file-filter-ranking.md §c.3).
inline constexpr size_t kStripSize = 5;

// The first k name hits ordered by (tier, request.sort, row): a linear top-k pass over
// ranking.nameHits. Ties within a tier follow the main list's order exactly. Reads index, entries, names,
// sort, threadCount and cancel of request. Returns no rows once the ticket fires; the caller drops that
// result.
std::vector<uint32_t> selectStrip(const MatchRanking &ranking, const QueryRequest &request, size_t k = kStripSize);

// Display rule: at least two tiers are non-empty, and the strip does not repeat the head of the main list.
bool stripVisible(const MatchRanking &ranking, std::span<const uint32_t> mainRows, std::span<const uint32_t> strip);

} // namespace ldirstat
