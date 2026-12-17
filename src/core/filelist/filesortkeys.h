#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "filequeryrunner.h"

namespace ldirstat {

// UINT32_MAX is reserved on Linux. Keep that sentinel last even for descending IDs.
template<bool descending> uint64_t idKey(const DirEntry &entry, uint32_t id) {
    if (!entry.mode) return UINT32_MAX;
    return descending ? UINT32_MAX - 1 - id : id;
}

template<SortKey key, bool descending> uint64_t numericKey(const DirEntry &entry) {
    if constexpr (key == SortKey::Size) {
        return descending ? ~entry.allocatedSize : entry.allocatedSize;
    } else if constexpr (key == SortKey::Links) {
        return descending ? ~entry.hardLinks : entry.hardLinks;
    } else if constexpr (key == SortKey::Modified) {
        // Zero wraps to UINT32_MAX in either mapping. Every known minute maps below it.
        const uint32_t minutes = entry.modifiedMinutes();
        return descending ? ~minutes : minutes - 1u;
    } else if constexpr (key == SortKey::Owner) {
        return idKey<descending>(entry, entry.uid);
    } else if constexpr (key == SortKey::Group) {
        return idKey<descending>(entry, entry.gid);
    } else if constexpr (key == SortKey::Permissions) {
        if (!entry.mode) return 010000u;
        const uint32_t bits = entry.mode & 07777u;
        return descending ? 07777u - bits : bits;
    } else {
        static_assert(key == SortKey::None);
        return 0;
    }
}

inline constexpr size_t kNameTailFrom = 8;
inline constexpr size_t kFolderTailFrom = 4;

namespace detail {

template<class Word> Word foldedPrefix(std::string_view name) {
    Word prefix = 0;
    for (size_t i = 0; i < sizeof(Word); ++i) {
        prefix <<= 8;
        if (i < name.size()) prefix |= static_cast<uint8_t>(name[i]);
    }

    // Test 'A' <= byte < 'Z' + 1 in parallel. Clearing the high bits prevents
    // carries between bytes. Only originally ASCII bytes may acquire bit 5.
    constexpr Word ones = ~Word{0} / 255;
    constexpr Word high = ones * 128;
    const Word ascii = prefix & ~high;
    const Word atLeastA = ascii + ones * (128 - 'A');
    const Word pastZ = ascii + ones * (128 - 'Z' - 1);
    const Word upper = high & ~prefix & atLeastA & ~pastZ;
    return prefix | (upper >> 2);
}

} // namespace detail

inline uint64_t foldedPrefixKey(std::string_view name) {
    return detail::foldedPrefix<uint64_t>(name);
}
inline uint32_t foldedPrefix4(std::string_view name) {
    return detail::foldedPrefix<uint32_t>(name);
}

template<bool descending> uint64_t folderKey(uint32_t rank, std::string_view name) {
    const uint64_t key = (uint64_t{rank} << 32) | foldedPrefix4(name);
    return descending ? ~key : key;
}

inline int compareFoldedTail(std::string_view a, std::string_view b, size_t from) {
    const size_t common = std::min(a.size(), b.size());
    for (size_t i = from; i < common; ++i) {
        const auto x = static_cast<uint8_t>(foldAscii(a[i]));
        const auto y = static_cast<uint8_t>(foldAscii(b[i]));
        if (x != y) return x - y;
    }
    return (a.size() > b.size()) - (a.size() < b.size());
}

} // namespace ldirstat
