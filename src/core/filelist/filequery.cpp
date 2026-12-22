#include "filequery.h"

#include <algorithm>
#include <utility>

namespace ldirstat {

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

        if (std::ranges::find(terms, word) != terms.end()) continue;
        if (terms.size() == kMaxTextTerms) {
            parsed.error = "At most " + std::to_string(kMaxTextTerms) + " search words are supported.";
            break;
        }
        terms.push_back(std::move(word));
    }
    return parsed;
}

} // namespace ldirstat
