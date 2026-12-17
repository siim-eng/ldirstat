#include "filematch.h"

#include <algorithm>
#include <string>

namespace ldirstat {

MatchTier classifyFileRow(const FileQuery &query, std::string_view relFolder, std::string_view name, std::span<TermHit> hits) {
    const size_t count = std::min({query.terms.size(), hits.size(), kMaxTextTerms});
    if (count == 0) return MatchTier::ViaFolders;

    const bool fileName = query.scope == TextScope::FileName;
    const uint32_t shift = fileName && !relFolder.empty() ? static_cast<uint32_t>(relFolder.size() + 1) : 0;
    const std::string_view searchFolder = fileName ? std::string_view{} : relFolder;

    std::string path;
    path.reserve(searchFolder.size() + (searchFolder.empty() ? 0 : 1) + name.size());
    for (char c : searchFolder)
        path.push_back(foldAscii(c));
    if (!searchFolder.empty()) path.push_back('/');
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
        if (shift != 0 && !hit.name.empty()) {
            hit.name.begin += shift;
            hit.name.end += shift;
        }
        if (folder.empty()) continue;

        const size_t pos = folder.find(term.text);
        if (pos == std::string_view::npos) continue;
        hit.folder = {static_cast<uint32_t>(pos), static_cast<uint32_t>(pos + term.text.size())};
        if (hit.kind == TermHit::Kind::None) hit.kind = TermHit::Kind::Folder;
    }

    return tierOf(inName, exact, (1u << count) - 1);
}

} // namespace ldirstat
