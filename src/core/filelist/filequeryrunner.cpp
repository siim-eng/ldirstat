#include "filequeryrunner.h"

#include "filecategorizer.h"
#include "filefilter.h"
#include "filesort.h"

namespace ldirstat {
namespace {

bool validRequest(const QueryRequest &request) {
    if (!request.index || !request.entries || !request.names) return false;
    if (request.rootDir >= request.index->dirCount() || request.mode != ListMode::Files) return false;
    if (!request.query) return true;

    const FileQuery &query = *request.query;
    if (query.terms.size() > kMaxTextTerms) return false;
    for (const QueryTerm &term : query.terms) {
        if (term.kind != QueryTerm::Kind::Text || term.text.empty()) return false;
    }

    if (query.scope != TextScope::RelativePath && query.scope != TextScope::FileName) return false;
    if (query.modifiedTime && query.modifiedTime->minMinutes > query.modifiedTime->maxMinutes) return false;
    const TypeFilter &filter = query.typeFilter;
    switch (filter.kind) {
    case TypeFilter::Kind::None: return true;
    case TypeFilter::Kind::Category: return FileCategorizer::categoryIndex(filter.category) < FileCategorizer::kCategoryCount;
    case TypeFilter::Kind::FileType: return FileCategorizer::typeIndex(filter.fileType) < FileCategorizer::kTypeCount;
    }
    return false;
}

} // namespace

QueryResult runFileQuery(const QueryRequest &request) {
    const uint64_t generation = request.index ? request.index->generation() : 0;
    if (!validRequest(request)) return {.generation = generation, .invalid = true};
    if (request.cancel.cancelled()) return {.generation = generation, .cancelled = true};

    QueryResult result{.generation = generation};
    const bool rank = request.rankMatches && request.query && request.query->hasText();
    if (!detail::filterRows(request, rank, result.rows, result.ranking)) return {.generation = generation, .cancelled = true};

    // Filtering already produces preorder, so only an explicit sort can change it.
    if (result.rows.size() > 1 && request.sort.key != SortKey::None) {
        std::vector<uint32_t> sorted;
        if (!detail::sortRows(request, result.rows, sorted)) return {.generation = generation, .cancelled = true};
        result.rows.swap(sorted);
    }

    if (request.cancel.cancelled()) return {.generation = generation, .cancelled = true};
    return result;
}

SortResult sortFileRows(std::vector<uint32_t> &rows, const QueryRequest &request) {
    if (request.cancel.cancelled()) return {.cancelled = true};
    if (rows.size() < 2 || !request.index || !request.entries || !request.names) return {};

    std::vector<uint32_t> sorted;
    if (!detail::sortRows(request, rows, sorted) || request.cancel.cancelled()) return {.cancelled = true};
    rows.swap(sorted);
    return {};
}

} // namespace ldirstat
