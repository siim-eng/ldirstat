#include "filequeryrunner.h"

#include <algorithm>
#include <string>

#include "filecategorizer.h"
#include "filefilter.h"
#include "filesort.h"

namespace ldirstat {
namespace {

bool validRequest(const QueryRequest &request) {
    if (!request.index || !request.entries || !request.names) return false;
    if (request.rootDir >= request.index->dirCount()) return false;
    if (!request.query) return true;

    const FileQuery &query = *request.query;
    if (query.terms.size() > kMaxTextTerms) return false;
    if (std::ranges::any_of(query.terms, &std::string::empty)) return false;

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
    if (!validRequest(request)) return {.invalid = true};
    if (request.cancel.cancelled()) return {.cancelled = true};

    QueryResult result;
    const bool rank = request.rankMatches && request.query && request.query->hasText();
    if (!detail::filterRows(request, rank, result.rows, result.ranking)) return {.cancelled = true};

    // Filtering already produces preorder, so only an explicit sort can change it.
    if (result.rows.size() > 1 && request.sort.key != SortKey::None) {
        std::vector<uint32_t> sorted;
        if (!detail::sortRows(request, result.rows, sorted)) return {.cancelled = true};
        result.rows.swap(sorted);
    }

    if (request.cancel.cancelled()) return {.cancelled = true};
    return result;
}

bool sortFileRows(std::vector<uint32_t> &rows, const QueryRequest &request) {
    if (request.cancel.cancelled()) return false;
    if (rows.size() < 2 || !request.index || !request.entries || !request.names) return true;

    std::vector<uint32_t> sorted;
    if (!detail::sortRows(request, rows, sorted) || request.cancel.cancelled()) return false;
    rows.swap(sorted);
    return true;
}

} // namespace ldirstat
