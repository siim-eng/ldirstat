#include "filequery.h"

#include <algorithm>

namespace ldirstat {

namespace {

bool isAsciiSpace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

} // namespace

bool FileQuery::needsNames() const {
    return std::any_of(terms.begin(), terms.end(), [](const QueryTerm &term) { return term.kind == QueryTerm::Kind::Text; });
}

bool ParsedQuery::ok() const {
    return std::none_of(diagnostics.begin(), diagnostics.end(), [](const QueryDiagnostic &diagnostic) {
        return diagnostic.severity == QueryDiagnostic::Severity::Error;
    });
}

ParsedQuery parseFileQuery(std::string_view text) {
    ParsedQuery parsed;
    size_t textTerms = 0;
    uint32_t droppedBegin = 0;
    uint32_t droppedEnd = 0;
    bool dropped = false;

    size_t pos = 0;
    while (pos < text.size()) {
        if (isAsciiSpace(text[pos])) {
            ++pos;
            continue;
        }
        const size_t begin = pos;
        while (pos < text.size() && !isAsciiSpace(text[pos]))
            ++pos;

        QueryTerm term;
        term.kind = QueryTerm::Kind::Text;
        term.begin = static_cast<uint32_t>(begin);
        term.end = static_cast<uint32_t>(pos);
        term.text.resize(pos - begin);
        std::transform(text.begin() + static_cast<std::ptrdiff_t>(begin),
                       text.begin() + static_cast<std::ptrdiff_t>(pos),
                       term.text.begin(),
                       foldAscii);

        const bool duplicate = std::any_of(parsed.query.terms.begin(), parsed.query.terms.end(), [&](const QueryTerm &other) {
            return other.kind == term.kind && other.text == term.text;
        });
        if (duplicate) continue;
        if (textTerms == kMaxTextTerms) {
            if (!dropped) droppedBegin = term.begin;
            droppedEnd = term.end;
            dropped = true;
            continue;
        }
        ++textTerms;
        parsed.query.terms.push_back(std::move(term));
    }

    if (dropped) {
        parsed.diagnostics.push_back({QueryDiagnostic::Severity::Error,
                                      droppedBegin,
                                      droppedEnd,
                                      "At most " + std::to_string(kMaxTextTerms) + " search words are supported."});
    }
    return parsed;
}

} // namespace ldirstat
