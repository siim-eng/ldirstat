#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

#include "filequery.h"

namespace ldirstat {

enum class MatchTier : uint8_t {
    NameIs,
    NameContains,
    SomeInName,
    ViaFolders,
};

inline constexpr size_t kMatchTierCount = 4;

// Half-open offsets in the relative path. A name hit can start in the folder.
struct ByteSpan {
    uint32_t begin = 0;
    uint32_t end = 0;

    bool empty() const { return begin == end; }
};

struct TermHit {
    enum class Kind : uint8_t {
        None,
        Folder,
        Contains,
        Exact,
    };

    Kind kind = Kind::None;
    ByteSpan name;
    ByteSpan folder;

    bool inName() const { return kind == Kind::Contains || kind == Kind::Exact; }
};

// Borrows the folded query word so the filter can prepare its shape once per query.
struct NameTerm {
    static constexpr uint32_t kNoSlash = std::numeric_limits<uint32_t>::max();

    std::string_view text;
    uint32_t lastSlash = kNoSlash;
    bool dotTerm = false;

    NameTerm() = default;
    explicit NameTerm(std::string_view word)
        : text(word) {
        const size_t slash = text.rfind('/');
        if (slash != std::string_view::npos) lastSlash = static_cast<uint32_t>(slash);
        dotTerm = lastSlash == kNoSlash && text.starts_with('.');
    }

    bool trailingSlash() const { return text.ends_with('/'); }
};

namespace detail {

// A version may be absent. Each dot that is present needs at least one decimal digit.
inline bool hasOnlyVersionSuffixes(std::string_view tail) {
    size_t pos = 0;
    while (pos < tail.size()) {
        if (tail[pos++] != '.') return false;
        const size_t digits = pos;
        while (pos < tail.size() && tail[pos] >= '0' && tail[pos] <= '9')
            ++pos;
        if (pos == digits) return false;
    }
    return true;
}

} // namespace detail

// Only hits reaching the name affect ranking. Folder highlights are collected separately for visible rows.
inline TermHit nameHit(const NameTerm &term, std::string_view foldedPath, size_t nameStart) {
    const std::string_view word = term.text;
    auto hit = [&](size_t begin, bool exact) -> TermHit {
        return {exact ? TermHit::Kind::Exact : TermHit::Kind::Contains,
                {static_cast<uint32_t>(begin), static_cast<uint32_t>(begin + word.size())},
                {}};
    };

    if (term.lastSlash != NameTerm::kNoSlash) {
        // The name contains no slash, so there is only one possible alignment.
        if (term.trailingSlash() || term.lastSlash >= nameStart) return {};
        const size_t begin = nameStart - 1 - term.lastSlash;
        if (!foldedPath.substr(begin).starts_with(word)) return {};
        return hit(begin, begin + word.size() == foldedPath.size());
    }

    const size_t first = foldedPath.find(word, nameStart);
    if (first == std::string_view::npos) return {};

    if (term.dotTerm) {
        // A later occurrence can qualify even if the first is partial, as in a.so.so.6.
        for (size_t pos = first; pos != std::string_view::npos; pos = foldedPath.find(word, pos + 1)) {
            if (detail::hasOnlyVersionSuffixes(foldedPath.substr(pos + word.size()))) return hit(pos, true);
        }
        return hit(first, false);
    }

    const bool atNameStart = first == nameStart || (first == nameStart + 1 && foldedPath[nameStart] == '.');
    return hit(first, atNameStart && first + word.size() == foldedPath.size());
}

constexpr MatchTier tierOf(uint32_t inName, uint32_t exact, uint32_t all) {
    if (inName == 0) return MatchTier::ViaFolders;
    if (inName != all) return MatchTier::SomeInName;
    return exact == all ? MatchTier::NameIs : MatchTier::NameContains;
}

// Classifies up to hits.size() terms; FileName scope searches only name, leaves folder spans empty, and keeps relative-path offsets.
MatchTier classifyFileRow(const FileQuery &query, std::string_view relFolder, std::string_view name, std::span<TermHit> hits);

} // namespace ldirstat
