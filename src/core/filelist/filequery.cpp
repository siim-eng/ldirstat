#include "filequery.h"

#include <algorithm>
#include <utility>

namespace ldirstat {

bool ParsedQuery::ok() const {
    return std::ranges::find(diagnostics, QueryDiagnostic::Severity::Error, &QueryDiagnostic::severity) == diagnostics.end();
}

namespace {

constexpr bool isSpace(char c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

} // namespace

ParsedQuery parseFileQuery(std::string_view input) {
    ParsedQuery parsed;
    auto &terms = parsed.query.terms;
    size_t pos = 0;
    while (pos < input.size()) {
        if (isSpace(input[pos])) {
            ++pos;
            continue;
        }

        const size_t start = pos;
        while (pos < input.size() && !isSpace(input[pos]))
            ++pos;

        const std::string_view token = input.substr(start, pos - start);
        std::string word;
        word.reserve(token.size());
        for (char c : token)
            word.push_back(foldAscii(c));

        // Only retained terms count as duplicates. Repeating a dropped word extends the error span.
        if (std::ranges::find(terms, word, &QueryTerm::text) != terms.end()) continue;
        const auto begin = static_cast<uint32_t>(start);
        const auto end = static_cast<uint32_t>(pos);
        if (terms.size() < kMaxTextTerms) {
            terms.push_back({QueryTerm::Kind::Text, std::move(word), begin, end});
        } else if (parsed.diagnostics.empty()) {
            parsed.diagnostics.push_back({QueryDiagnostic::Severity::Error,
                                          begin,
                                          end,
                                          "At most " + std::to_string(kMaxTextTerms) + " search words are supported."});
        } else {
            parsed.diagnostics.front().end = end;
        }
    }
    return parsed;
}

} // namespace ldirstat
