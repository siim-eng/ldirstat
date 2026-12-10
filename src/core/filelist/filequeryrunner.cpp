#include "filequeryrunner.h"

#include "filecategorizer.h"
#include "filefilter.h"
#include "filesort.h"

#include <algorithm>

namespace ldirstat {

namespace {

bool validTextTerms(const FileQuery &query) {
    if (query.terms.size() > kMaxTextTerms) return false;
    return std::all_of(query.terms.begin(), query.terms.end(), [](const QueryTerm &term) {
        return term.kind == QueryTerm::Kind::Text && !term.text.empty();
    });
}

bool validTypeFilter(const TypeFilter &filter) {
    switch (filter.kind) {
    case TypeFilter::Kind::None: return true;
    case TypeFilter::Kind::Category: return FileCategorizer::categoryIndex(filter.category) < FileCategorizer::kCategoryCount;
    case TypeFilter::Kind::FileType: return FileCategorizer::typeIndex(filter.fileType) < FileCategorizer::kTypeCount;
    }
    return false;
}

bool validModifiedTime(const std::optional<ModifiedTimeRange> &range) {
    return !range.has_value() || range->minMinutes <= range->maxMinutes;
}

bool validRequest(const QueryRequest &request) {
    if (request.index == nullptr || request.entries == nullptr || request.names == nullptr) return false;
    if (request.rootDir >= request.index->dirCount() || request.mode != ListMode::Files) return false;
    if (request.query == nullptr) return true;
    return validTextTerms(*request.query) && validTypeFilter(request.query->typeFilter)
           && validModifiedTime(request.query->modifiedTime);
}

QueryResult cancelledResult(uint64_t generation) {
    QueryResult result;
    result.generation = generation;
    result.cancelled = true;
    return result;
}

QueryResult runQuery(const QueryRequest &request) {
    const uint64_t generation = request.index->generation();
    // Small jobs finish before their first periodic poll: check on entry and again before publishing.
    if (request.cancel.cancelled()) return cancelledResult(generation);

    std::vector<uint32_t> rows;
    MatchRanking ranking;
    const bool rank = request.rankMatches && request.query != nullptr && request.query->needsNames();
    if (!detail::filterRows(request, rank, rows, ranking)) return cancelledResult(generation);

    if (request.sort.key != SortKey::None && rows.size() > 1) {
        std::vector<uint32_t> sorted;
        if (!detail::sortRows(request, rows, sorted)) return cancelledResult(generation);
        rows.swap(sorted);
    }
    if (request.cancel.cancelled()) return cancelledResult(generation);

    QueryResult result;
    result.rows = std::move(rows);
    result.ranking = std::move(ranking);
    result.generation = generation;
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
