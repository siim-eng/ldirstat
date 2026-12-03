#include "filequeryrunner.h"

#include "filefilter.h"
#include "filesort.h"

#include <algorithm>

namespace ldirstat {

namespace {

bool validRequest(const QueryRequest &request) {
    if (request.index == nullptr || request.entries == nullptr || request.names == nullptr) return false;
    if (request.rootDir >= request.index->dirCount() || request.mode != ListMode::Files) return false;
    if (request.query == nullptr) return true;
    if (request.query->terms.size() > kMaxTextTerms) return false;
    return std::all_of(request.query->terms.begin(), request.query->terms.end(), [](const QueryTerm &term) {
        return term.kind == QueryTerm::Kind::Text && !term.text.empty();
    });
}

QueryResult runQuery(const QueryRequest &request) {
    QueryResult result;
    result.generation = request.index->generation();
    // Small jobs finish before their first periodic poll: check on entry and again before publishing.
    if (request.cancel.cancelled()) {
        result.cancelled = true;
        return result;
    }
    std::vector<uint32_t> rows;
    MatchRanking ranking;
    const bool rank = request.rankMatches && request.query != nullptr && request.query->needsNames();
    if (!detail::filterRows(request, rank, rows, ranking)) {
        result.cancelled = true;
        return result;
    }
    if (request.sort.key != SortKey::None && rows.size() > 1) {
        std::vector<uint32_t> sorted;
        if (!detail::sortRows(request, rows, sorted)) {
            result.cancelled = true;
            return result;
        }
        rows.swap(sorted);
    }
    if (request.cancel.cancelled()) {
        result.cancelled = true;
        return result;
    }
    result.rows = std::move(rows);
    result.ranking = std::move(ranking);
    return result;
}

} // namespace

QueryResult runFileQuery(const QueryRequest &request) {
    if (!validRequest(request)) {
        QueryResult result;
        result.invalid = true;
        if (request.index != nullptr) result.generation = request.index->generation();
        return result;
    }
    return runQuery(request);
}

SortResult sortFileRows(std::vector<uint32_t> &rows, const QueryRequest &request) {
    // A stale request reports cancelled even when there is nothing to sort, like runFileQuery.
    if (request.cancel.cancelled()) return {true};
    if (rows.size() <= 1 || request.index == nullptr || request.entries == nullptr || request.names == nullptr) return {};
    std::vector<uint32_t> sorted;
    if (!detail::sortRows(request, rows, sorted) || request.cancel.cancelled()) return {true};
    rows.swap(sorted);
    return {};
}

} // namespace ldirstat
