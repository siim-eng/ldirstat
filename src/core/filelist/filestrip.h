#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "filequeryrunner.h"

namespace ldirstat {

inline constexpr size_t kStripSize = 5;

// Reuse the preorder name hits even when re-sorting without a query. Cancellation
// observed during selection discards the strip. Short scans can finish before polling.
std::vector<uint32_t> selectStrip(const MatchRanking &ranking, const QueryRequest &request, size_t k = kStripSize);

// Strip rows also remain in the main list. Hide a strip that repeats its prefix.
bool stripVisible(const MatchRanking &ranking, std::span<const uint32_t> mainRows, std::span<const uint32_t> strip);

} // namespace ldirstat
