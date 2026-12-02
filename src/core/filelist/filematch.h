#pragma once

#include <cstdint>
#include <span>
#include <string_view>

#include "filequery.h"

namespace ldirstat {

// For files matching every term in the folded relative path, name hits determine the tier.
enum class MatchTier : uint8_t {
    NameIs,       // T0: every term has an Exact name hit (see NameTerm)
    NameContains, // T1: every term is in the name (Exact or Contains)
    SomeInName,   // T2: some, not all, terms are in the name
    ViaFolders,   // T3: no term is in the name
};

inline constexpr size_t kMatchTierCount = 4;

// [begin, end) in bytes of the path relative to the root: folder + "/" + name, or the name alone directly
// below the root. Folding keeps byte offsets, so a span applies to the folded and the original path alike.
struct ByteSpan {
    uint32_t begin = 0;
    uint32_t end = 0;

    bool empty() const { return begin == end; }
};

struct TermHit {
    enum class Kind : uint8_t {
        None,     // the term does not occur in the path
        Folder,   // F: in the folder part only, or a term ending in '/'
        Contains, // C: in the name (a term with '/' starts in the folder and ends in the name)
        Exact,    // E: is the name, see NameTerm
    };

    Kind kind = Kind::None;
    ByteSpan name;   // Contains / Exact: the occurrence that reaches into the name
    ByteSpan folder; // the first occurrence in folder + "/", if any (only classifyFileRow fills it)

    bool inName() const { return kind == Kind::Contains || kind == Kind::Exact; }
};

// Exact name hits depend on the form of the folded term.
//   Plain terms match the whole name, optionally after a leading dot ("bashrc" matches ".bashrc").
//   Dot-prefixed terms without '/' match a suffix, optionally followed by numeric extensions (".so" in "lib.so.6.1").
//   Terms containing '/' must end at the end of the path. A trailing '/' can only match the folder.
struct NameTerm {
    static constexpr uint32_t kNoSlash = UINT32_MAX;

    std::string_view text;         // folded, never empty
    uint32_t lastSlash = kNoSlash; // index of the last '/'
    bool dotTerm = false;          // starts with '.' and has no '/'

    NameTerm() = default;
    explicit NameTerm(std::string_view folded);

    bool trailingSlash() const { return lastSlash + 1 == text.size(); }
};

namespace matchdetail {

// rest matches (\.[0-9]+)* : empty, or numeric suffixes only.
inline bool numericSuffixes(std::string_view rest) {
    size_t i = 0;
    while (i < rest.size()) {
        if (rest[i] != '.') return false;
        const size_t digits = ++i;
        while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9')
            ++i;
        if (i == digits) return false;
    }
    return true;
}

inline TermHit spanHit(TermHit::Kind kind, size_t begin, size_t length) {
    TermHit hit;
    hit.kind = kind;
    hit.name = {static_cast<uint32_t>(begin), static_cast<uint32_t>(begin + length)};
    return hit;
}

// A name holds no '/', so an occurrence that reaches into the name has its last '/' on the separator:
// there is exactly one candidate position.
inline TermHit slashHit(const NameTerm &term, std::string_view path, size_t nameStart) {
    const size_t lead = size_t(term.lastSlash) + 1;
    if (term.trailingSlash() || nameStart == 0 || nameStart < lead) return {};
    const size_t begin = nameStart - lead;
    if (path.substr(begin, term.text.size()) != term.text) return {};
    const bool exact = begin + term.text.size() == path.size();
    return spanHit(exact ? TermHit::Kind::Exact : TermHit::Kind::Contains, begin, term.text.size());
}

inline TermHit dotHit(const NameTerm &term, std::string_view name, size_t nameStart) {
    const size_t first = name.find(term.text);
    if (first == std::string_view::npos) return {};
    for (size_t pos = first; pos != std::string_view::npos; pos = name.find(term.text, pos + 1))
        if (numericSuffixes(name.substr(pos + term.text.size())))
            return spanHit(TermHit::Kind::Exact, nameStart + pos, term.text.size());
    return spanHit(TermHit::Kind::Contains, nameStart + first, term.text.size());
}

inline TermHit plainHit(const NameTerm &term, std::string_view name, size_t nameStart) {
    const size_t pos = name.find(term.text);
    if (pos == std::string_view::npos) return {};
    // The term has no '.' in front, so a dotfile ".term" can only match at 1.
    const size_t k = term.text.size();
    const bool exact = name.size() == k || (name.size() == k + 1 && pos == 1 && name[0] == '.');
    return spanHit(exact ? TermHit::Kind::Exact : TermHit::Kind::Contains, nameStart + pos, k);
}

} // namespace matchdetail

// Exact or Contains with the name span, or None when the term does not reach into the name. `path` is
// the folded path relative to the root and the name is path[nameStart, end). Inline: the filter calls it
// for every file of a ranked query.
inline TermHit nameHit(const NameTerm &term, std::string_view path, size_t nameStart) {
    if (term.lastSlash != NameTerm::kNoSlash) return matchdetail::slashHit(term, path, nameStart);
    const std::string_view name = path.substr(nameStart);
    return term.dotTerm ? matchdetail::dotHit(term, name, nameStart) : matchdetail::plainHit(term, name, nameStart);
}

// The row tier from bit masks over the terms (bit t: term t).
constexpr MatchTier tierOf(uint32_t inNameMask, uint32_t exactMask, uint32_t allMask) {
    if (inNameMask == 0) return MatchTier::ViaFolders;
    if (exactMask == allMask) return MatchTier::NameIs;
    return inNameMask == allMask ? MatchTier::NameContains : MatchTier::SomeInName;
}

// Takes the stored folder and name. relFolder is relative to the query root and empty for its direct files.
// Classifies up to min(hits.size(), kMaxTextTerms) query terms using the filter's nameHit() rules.
// For a matching file, the returned tier describes the terms classified.
MatchTier classifyFileRow(const FileQuery &query, std::string_view relFolder, std::string_view name, std::span<TermHit> hits);

} // namespace ldirstat
