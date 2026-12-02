#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "filequeryrunner.h"

namespace ldirstat {

// Default number of rows in the "Best name matches" strip.
inline constexpr size_t kStripSize = 5;

// Select up to k name hits, best tier first. Within a tier, use the main list's sort order and row tie-break.
// Reads the index and stores through request. Returns an empty strip if a worker observes cancellation.
std::vector<uint32_t> selectStrip(const MatchRanking &ranking, const QueryRequest &request, size_t k = kStripSize);

// Display rule: at least two tiers are non-empty, and the strip does not repeat the head of the main list.
bool stripVisible(const MatchRanking &ranking, std::span<const uint32_t> mainRows, std::span<const uint32_t> strip);

} // namespace ldirstat
