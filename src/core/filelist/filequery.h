#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ldirstat {

// Fold ASCII capitals only. Byte offsets in the folded text still refer to the original path.
constexpr char foldAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

enum class FileCategory : uint16_t;
enum class FileType : uint16_t;

// Optional classification constraint: at most one FileCategory or one FileType per query.
// Matches regular files only (DirEntry::isFile()), matching FileCategoryCounter totals.
struct TypeFilter {
    enum class Kind : uint8_t {
        None,
        Category,
        FileType,
    };

    Kind kind = Kind::None;
    FileCategory category{};
    FileType fileType{};

    static constexpr TypeFilter none() { return {}; }
    static constexpr TypeFilter byCategory(FileCategory cat) { return {Kind::Category, cat, {}}; }
    static constexpr TypeFilter byType(FileType type) { return {Kind::FileType, {}, type}; }

    constexpr bool active() const { return kind != Kind::None; }
    bool operator==(const TypeFilter &other) const = default;
};

// Closed inclusive range [minMinutes, maxMinutes] in Unix epoch minutes (DirEntry::modifiedMinutes()).
// Matches regular files only; entries with unknown modified time (0) never match.
struct ModifiedTimeRange {
    uint32_t minMinutes = 0;
    uint32_t maxMinutes = 0;

    bool operator==(const ModifiedTimeRange &other) const = default;
};

// One ANDed path-text term of a query. Structured metadata constraints live directly on FileQuery.
struct QueryTerm {
    enum class Kind : uint8_t {
        Text, // `text` is a substring of the folded path relative to the root, file name included
    };

    Kind kind = Kind::Text;
    std::string text;   // Text: ASCII-folded needle, never empty
    uint32_t begin = 0; // byte span of the token in the query text
    uint32_t end = 0;
};

struct QueryDiagnostic {
    enum class Severity : uint8_t {
        Error,
        Warning
    };

    Severity severity = Severity::Error;
    uint32_t begin = 0; // byte span in the query text
    uint32_t end = 0;
    std::string message; // English; the UI may map it to tr() later
};

// The runner matches at most this many text terms in one pass (one bit each).
inline constexpr size_t kMaxTextTerms = 8;

struct FileQuery {
    std::vector<QueryTerm> terms;                  // all text terms must match
    TypeFilter typeFilter;                         // optional category or file-type constraint
    std::optional<ModifiedTimeRange> modifiedTime; // optional inclusive [minMinutes, maxMinutes] constraint

    bool hasText() const { return !terms.empty(); }
    bool hasEntryFilter() const { return typeFilter.active() || modifiedTime.has_value(); }
    bool empty() const { return !hasText() && !hasEntryFilter(); }
    // False: the runner can skip NameStore and directory path construction entirely.
    bool needsNames() const;
};

struct ParsedQuery {
    FileQuery query;
    std::vector<QueryDiagnostic> diagnostics;

    bool ok() const;
};

// Splits on ASCII whitespace; every token is a Text term. No quotes, negation or field tokens yet:
// "size:>1G" and "-foo" are plain text. Exact duplicate tokens are dropped. Tokens past kMaxTextTerms
// are dropped with an Error diagnostic. An empty query matches every file under the root.
ParsedQuery parseFileQuery(std::string_view text);

} // namespace ldirstat
