#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

#include "direntry.h"
#include "filequeryrunner.h"

namespace ldirstat {

// A uid or gid; unknown (mode 0: not stat'ed) last in both directions. (uint32_t)-1 is never an owner,
// so known ids stay below UINT32_MAX and the key fits 32 bits.
template<bool kDescending> uint64_t idKey(const DirEntry &entry, uint32_t id) {
    if (entry.mode == 0) return UINT32_MAX;
    return kDescending ? UINT32_MAX - 1 - id : id;
}

// Sort keys of the File List, shared by the row sort and the strip selection so both order ties alike.
// Numeric keys are mapped so that ascending (key, row) order is the requested order.
template<SortKey kKey, bool kDescending> uint64_t numericKey(const DirEntry &entry) {
    if constexpr (kKey == SortKey::Size) {
        return kDescending ? ~entry.allocatedSize : entry.allocatedSize;
    } else if constexpr (kKey == SortKey::Modified) {
        const uint32_t minutes = entry.modifiedMinutes();
        if (minutes == 0) return UINT32_MAX; // unknown: last in both directions
        return kDescending ? uint32_t(~minutes) : minutes - 1;
    } else if constexpr (kKey == SortKey::Links) {
        return kDescending ? uint32_t(~entry.hardLinks) : entry.hardLinks;
    } else if constexpr (kKey == SortKey::Owner) {
        return idKey<kDescending>(entry, entry.uid);
    } else if constexpr (kKey == SortKey::Group) {
        return idKey<kDescending>(entry, entry.gid);
    } else if constexpr (kKey == SortKey::Permissions) {
        constexpr uint32_t kBits = 07777;
        if (entry.mode == 0) return kBits + 1; // unknown: last in both directions
        const uint32_t bits = entry.mode & kBits;
        return kDescending ? kBits - bits : bits;
    } else {
        (void)entry;
        return 0;
    }
}

// The first 8 folded bytes of a name, big-endian, zero padded.
inline uint64_t foldedPrefixKey(std::string_view name) {
    uint64_t key = 0;
    for (size_t i = 0; i < 8; ++i)
        key = key << 8u | (i < name.size() ? static_cast<uint8_t>(foldAscii(name[i])) : 0u);
    return key;
}

// The first 4 folded bytes of a name, big-endian, zero padded.
inline uint32_t foldedPrefix4(std::string_view name) {
    uint32_t key = 0;
    for (size_t i = 0; i < 4; ++i)
        key = key << 8u | (i < name.size() ? static_cast<uint8_t>(foldAscii(name[i])) : 0u);
    return key;
}

// Where the name compare continues after a key tie: the Name key holds 8 name bytes, the Folder key 4.
inline constexpr size_t kNameTailFrom = 8;
inline constexpr size_t kFolderTailFrom = 4;

// Folder key: the folder rank of the file's directory, then the first 4 folded bytes of its name.
template<bool kDescending> uint64_t folderKey(uint32_t rank, std::string_view name) {
    const uint64_t key = uint64_t(rank) << 32u | foldedPrefix4(name);
    return kDescending ? ~key : key;
}

// Compares folded names whose prefix keys of `from` bytes are equal.
inline int compareFoldedTail(std::string_view a, std::string_view b, size_t from) {
    const size_t common = std::min(a.size(), b.size());
    for (size_t i = std::min(common, from); i < common; ++i) {
        const auto ca = static_cast<uint8_t>(foldAscii(a[i]));
        const auto cb = static_cast<uint8_t>(foldAscii(b[i]));
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (a.size() == b.size()) return 0;
    return a.size() < b.size() ? -1 : 1;
}

} // namespace ldirstat
