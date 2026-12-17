#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ldirstat {

enum class FileCategory : uint16_t;
enum class FileType : uint16_t;

inline constexpr size_t kMaxTextTerms = 8;

constexpr char foldAscii(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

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
    static constexpr TypeFilter byCategory(FileCategory category) { return {.kind = Kind::Category, .category = category}; }
    static constexpr TypeFilter byType(FileType type) { return {.kind = Kind::FileType, .fileType = type}; }
    constexpr bool active() const { return kind != Kind::None; }
    bool operator==(const TypeFilter &) const = default;
};

// Inclusive bounds in minutes since the Unix epoch.
struct ModifiedTimeRange {
    uint32_t minMinutes = 0;
    uint32_t maxMinutes = 0;

    bool operator==(const ModifiedTimeRange &) const = default;
};

// Term and diagnostic offsets are half-open byte ranges in the original input.
struct QueryTerm {
    enum class Kind : uint8_t {
        Text,
    };

    Kind kind = Kind::Text;
    std::string text;
    uint32_t begin = 0;
    uint32_t end = 0;
};

struct QueryDiagnostic {
    enum class Severity : uint8_t {
        Error,
        Warning,
    };

    Severity severity = Severity::Error;
    uint32_t begin = 0;
    uint32_t end = 0;
    std::string message;
};

enum class TextScope : uint8_t {
    RelativePath,
    FileName,
};

struct FileQuery {
    std::vector<QueryTerm> terms;
    TypeFilter typeFilter;
    std::optional<ModifiedTimeRange> modifiedTime;
    TextScope scope = TextScope::RelativePath;

    bool hasText() const { return !terms.empty(); }
    bool hasEntryFilter() const { return typeFilter.active() || modifiedTime.has_value(); }
    bool empty() const { return !hasText() && !hasEntryFilter(); }
    bool needsNames() const { return hasText(); }
};

struct ParsedQuery {
    FileQuery query;
    std::vector<QueryDiagnostic> diagnostics;

    bool ok() const;
};

ParsedQuery parseFileQuery(std::string_view input);

} // namespace ldirstat
