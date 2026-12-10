#include "filematch.h"

#include <algorithm>
#include <string>

namespace ldirstat {

NameTerm::NameTerm(std::string_view folded)
    : text(folded) {
    const size_t slash = folded.rfind('/');
    if (slash != std::string_view::npos)
        lastSlash = static_cast<uint32_t>(slash);
    else
        dotTerm = !folded.empty() && folded.front() == '.';
}

MatchTier classifyFileRow(const FileQuery &query, std::string_view relFolder, std::string_view name, std::span<TermHit> hits) {
    if (query.terms.empty()) return MatchTier::ViaFolders;

    std::string path;
    path.reserve(relFolder.size() + 1 + name.size());
    path += relFolder;
    if (!relFolder.empty()) path += '/';
    path += name;
    std::transform(path.begin(), path.end(), path.begin(), foldAscii);
    const size_t nameStart = path.size() - name.size();
    const std::string_view folderPart = std::string_view(path).substr(0, nameStart);

    const size_t count = std::min({hits.size(), query.terms.size(), kMaxTextTerms});
    uint32_t inName = 0;
    uint32_t exact = 0;
    for (size_t t = 0; t < count; ++t) {
        const NameTerm term(query.terms[t].text);
        TermHit hit = nameHit(term, path, nameStart);
        // In the folder part, including the separator, so "core/" highlights "core".
        const size_t pos = folderPart.find(term.text);
        if (pos != std::string_view::npos) {
            hit.folder = {static_cast<uint32_t>(pos), static_cast<uint32_t>(pos + term.text.size())};
            if (hit.kind == TermHit::Kind::None) hit.kind = TermHit::Kind::Folder;
        }
        if (hit.inName()) inName |= 1u << t;
        if (hit.kind == TermHit::Kind::Exact) exact |= 1u << t;
        hits[t] = hit;
    }
    return tierOf(inName, exact, (1u << count) - 1);
}

} // namespace ldirstat
