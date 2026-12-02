#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

#include "direntry.h"
#include "filequeryrunner.h"

namespace ldirstat {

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

// Compares folded names whose 8-byte prefix keys are equal.
inline int compareFoldedTail(std::string_view a, std::string_view b) {
    const size_t common = std::min(a.size(), b.size());
    for (size_t i = std::min<size_t>(common, 8); i < common; ++i) {
        const auto ca = static_cast<uint8_t>(foldAscii(a[i]));
        const auto cb = static_cast<uint8_t>(foldAscii(b[i]));
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (a.size() == b.size()) return 0;
    return a.size() < b.size() ? -1 : 1;
}

} // namespace ldirstat
