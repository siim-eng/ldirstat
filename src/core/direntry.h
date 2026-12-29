#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "namestore.h"

// Arena-friendly directory entry. Fixed-size, no heap allocations.
// Names live in a NameStore; entries live in a page-based DirEntryStore.

namespace ldirstat {

enum class FileCategory : uint16_t;
enum class FileType : uint16_t;

enum class EntryType : uint8_t {
    File,
    Directory,
    MountPoint,
    Symlink,
    Other,
};

enum class ScanProblem : uint8_t {
    None = 0,
    StatFailed = 1,
    OpenFailed = 2,
    ReadFailed = 3,
    Truncated = 4,
    NotScanned = 5,
    ImportedError = 6, // a loaded scan file reported an error without a reason
    Excluded = 7,      // a loaded scan file left this entry out
};

// Reference to a DirEntry in the DirEntryStore, packed as pageId << kIndexBits | index.
// UINT32_MAX is the invalid ref, so page id kMaxPageId + 1 is never handed out.
struct EntryRef {
    static constexpr uint32_t kIndexBits = 15; // DirEntryStore::kEntriesPerPage == 1 << kIndexBits
    static constexpr uint32_t kIndexMask = (1u << kIndexBits) - 1;
    static constexpr uint32_t kMaxPageId = (UINT32_MAX >> kIndexBits) - 1;

    uint32_t value = UINT32_MAX;

    static constexpr EntryRef make(uint32_t pageId, uint32_t index) { return EntryRef{pageId << kIndexBits | index}; }

    constexpr uint32_t pageId() const { return value >> kIndexBits; }
    constexpr uint32_t index() const { return value & kIndexMask; }
    constexpr bool valid() const { return value != UINT32_MAX; }

    bool operator==(const EntryRef &other) const = default;
};

inline constexpr EntryRef kNoEntry{};

// One 64-byte tree node. Graphs, sorting and the size column use allocatedSize.
// Files store their allocated share of stx_blocks * 512 and their full apparent size (stx_size).
// A directory adds each child's allocatedSize to its own allocation and
// apparentContribution(child) to its own apparent size.
// An unscanned mount point contributes zero to both totals.
struct DirEntry {
    static constexpr uint8_t kCacheSubtreeFlag = 0x01;
    static constexpr uint8_t kIncompleteSubtreeFlag = 0x02; // Strict descendants only.
    static constexpr uint8_t kVanishedFlag = 0x04;          // Temporary, unlinked before propagation.
    static constexpr uint8_t kContinuedMountFlag = 0x40;    // Scanned as a directory, still a mount boundary.
    static constexpr uint8_t kScanProblemShift = 3;
    static constexpr uint8_t kScanProblemMask = 0x07u << kScanProblemShift; // 3-bit ScanProblem value.
    static constexpr uint32_t kUnknownOwner = UINT32_MAX;                   // Never a real user or group.

    uint64_t allocatedSize = 0; // layout + sort key
    EntryRef firstChild;        // directories only; regular files keep half of inode() here, so check isDir() first
    uint32_t childCount = 0;    // number of direct children; directories only, like firstChild
    EntryRef nextSibling;
    EntryType type = EntryType::File;
    uint8_t flags = 0;
    uint16_t mode = 0; // full stx_mode (type bits + permission bits)
    uint64_t apparentSize = 0;
    EntryRef parent;

    // Directories count regular files in their subtree. Files store Unix epoch minutes.
    union {
        uint32_t fileCount = 0;
        uint32_t packedModifiedMinutes;
    };

    // Directories count descendant directories, including mount points. Files store stx_nlink.
    union {
        uint32_t dirCount = 0;
        uint32_t hardLinks;
    };

    FileType fileType{}; // FileType::Unknown for everything but regular files
    uint16_t scanErrno = 0;

    // Name (page_id + offset + length into NameStore).
    NameRef name;

    uint32_t uid = 0; // stx_uid, kUnknownOwner in a loaded scan
    uint32_t gid = 0; // stx_gid, like uid

    bool isDir() const { return type == EntryType::Directory || type == EntryType::MountPoint; }
    bool isMountPoint() const { return type == EntryType::MountPoint; }
    bool isMountBoundary() const { return isMountPoint() || (flags & kContinuedMountFlag) != 0; }
    bool isFile() const { return type == EntryType::File; }
    bool hasChildren() const { return isDir() && firstChild.valid(); }
    // Regular files only: stx_ino, split over the two child fields. 0 when it is unknown. The low half is
    // inverted so that 0 is also the default state, with an invalid firstChild.
    uint64_t inode() const {
        assert(isFile());
        return uint64_t{childCount} << 32 | static_cast<uint32_t>(~firstChild.value);
    }
    void setInode(uint64_t ino) {
        assert(isFile());
        firstChild.value = ~static_cast<uint32_t>(ino);
        childCount = static_cast<uint32_t>(ino >> 32);
    }
    ScanProblem scanProblem() const { return static_cast<ScanProblem>((flags & kScanProblemMask) >> kScanProblemShift); }
    void setScanProblem(ScanProblem problem) {
        flags = static_cast<uint8_t>((flags & ~kScanProblemMask) | (static_cast<uint8_t>(problem) << kScanProblemShift));
    }
    bool hasDirectProblem() const { return scanProblem() != ScanProblem::None; }
    bool hasIncompleteTotal() const { return hasDirectProblem() || (flags & kIncompleteSubtreeFlag) != 0; }
    bool hasUnknownSize() const { return hasDirectProblem() && (!isDir() || childCount == 0); }
    bool inCacheSubtree() const { return (flags & kCacheSubtreeFlag) != 0; }
    uint32_t modifiedMinutes() const { return packedModifiedMinutes; }
    void setCacheSubtree(bool enabled) {
        if (enabled) {
            flags |= kCacheSubtreeFlag;
            return;
        }
        flags &= static_cast<uint8_t>(~kCacheSubtreeFlag);
    }
    void setModifiedMinutes(uint32_t minutes) { packedModifiedMinutes = minutes; }
};

// Layout size == sort key: siblings are sorted by it, so graph builders can stop at the first
// child that is too small.
inline uint64_t layoutSizeOf(const DirEntry &entry) {
    return entry.allocatedSize;
}

// Use the same hard-link share when adding to or subtracting from a directory's apparent total.
inline uint64_t apparentContribution(const DirEntry &entry) {
    if (entry.isFile() && entry.hardLinks > 1) return entry.apparentSize / entry.hardLinks;
    return entry.apparentSize;
}

static_assert(sizeof(EntryRef) == 4 && alignof(EntryRef) == 4);
static_assert(sizeof(DirEntry) == 64 && alignof(DirEntry) == 8);
static_assert(std::is_standard_layout_v<DirEntry> && std::is_trivially_copyable_v<DirEntry>);
static_assert(offsetof(DirEntry, allocatedSize) == 0);
static_assert(offsetof(DirEntry, firstChild) == 8);
static_assert(offsetof(DirEntry, childCount) == 12);
static_assert(offsetof(DirEntry, nextSibling) == 16);
static_assert(offsetof(DirEntry, type) == 20);
static_assert(offsetof(DirEntry, flags) == 21);
static_assert(offsetof(DirEntry, mode) == 22);
static_assert(offsetof(DirEntry, apparentSize) == 24);
static_assert(offsetof(DirEntry, parent) == 32);
static_assert(offsetof(DirEntry, fileCount) == 36 && offsetof(DirEntry, packedModifiedMinutes) == 36);
static_assert(offsetof(DirEntry, dirCount) == 40 && offsetof(DirEntry, hardLinks) == 40);
static_assert(offsetof(DirEntry, fileType) == 44);
static_assert(offsetof(DirEntry, scanErrno) == 46);
static_assert(offsetof(DirEntry, name) == 48);
static_assert(offsetof(DirEntry, uid) == 56);
static_assert(offsetof(DirEntry, gid) == 60);

} // namespace ldirstat
