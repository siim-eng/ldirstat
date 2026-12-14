#include "filematch.h"

#include <algorithm>
#include <string>

namespace ldirstat {

MatchTier classifyFileRow(const FileQuery &query, std::string_view relFolder, std::string_view name, std::span<TermHit> hits) {
    const size_t count = std::min({query.terms.size(), hits.size(), kMaxTextTerms});
    if (count == 0) return MatchTier::ViaFolders;

    std::string path;
    path.reserve(relFolder.size() + (relFolder.empty() ? 0 : 1) + name.size());
    for (char c : relFolder)
        path.push_back(foldAscii(c));
    if (!relFolder.empty()) path.push_back('/');
    const size_t nameStart = path.size();
    for (char c : name)
        path.push_back(foldAscii(c));

    // Include the separator so a term ending in '/' has a folder highlight.
    const std::string_view folder(path.data(), nameStart);
    uint32_t inName = 0;
    uint32_t exact = 0;
    for (size_t i = 0; i < count; ++i) {
        const NameTerm term(query.terms[i].text);
        TermHit &hit = hits[i];
        hit = nameHit(term, path, nameStart);
        if (hit.inName()) inName |= 1u << i;
        if (hit.kind == TermHit::Kind::Exact) exact |= 1u << i;

        const size_t pos = folder.find(term.text);
        if (pos == std::string_view::npos) continue;
        hit.folder = {static_cast<uint32_t>(pos), static_cast<uint32_t>(pos + term.text.size())};
        if (hit.kind == TermHit::Kind::None) hit.kind = TermHit::Kind::Folder;
    }

    return tierOf(inName, exact, (1u << count) - 1);
}

} // namespace ldirstat
