#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "cancelticket.h"
#include "direntrystore.h"

namespace ldirstat {

// Files: every non-directory entry (File, Symlink, Other). Directories: not implemented by the runner yet.
enum class ListMode : uint8_t {
    Files,
    Directories
};

// Flat preorder index over a finished scan, shared by every File List window and every root.
//
// One DFS from the scan root stores the directories (Directory and MountPoint) in preorder. On entering a
// directory its direct non-directory children are appended to the file rows, so:
//   - the directories of a subtree are [dirIdx, dir.dirEnd),
//   - the files of a subtree are [dir.fileBegin, dir.fileEnd),
//   - the direct files of a directory are [dir.fileBegin, dir.directFileEnd), and directFileEnd is the
//     fileBegin of the next directory in preorder.
// Rows hold EntryRefs only (4 B per file, 24 + 8 B per directory). Size, mtime, links and names are read
// through them from the DirEntryStore and NameStore.
//
// Lifetime: build only after a scan or continued scan has finished, never while a scanner writes to the
// stores. Any later mutation (DirEntryStore::remove(), Scanner::continueScan(), clear(), a rescan) makes
// the index stale: the owner bumps its generation, rebuilds, and drops results that carry an older one.
// After build() the index is immutable and may be read from many threads.
class FileIndex {
public:
    static constexpr uint32_t kNoDir = UINT32_MAX;

    struct DirRow {
        EntryRef ref;
        uint32_t parentDir = kNoDir; // kNoDir for the index root
        uint32_t fileBegin = 0;
        uint32_t directFileEnd = 0;
        uint32_t fileEnd = 0;
        uint32_t dirEnd = 0;
    };

    struct RowRange {
        uint32_t begin = 0;
        uint32_t end = 0;

        uint32_t size() const { return end - begin; }
        bool empty() const { return begin == end; }
    };

    // One DFS from scanRoot, O(D + F), single-threaded. Reads only type and child links of entries.
    // Returns null when scanRoot is not a directory or when `cancel` fires partway.
    static std::unique_ptr<FileIndex> build(const DirEntryStore &entries,
                                            EntryRef scanRoot,
                                            uint64_t generation,
                                            CancelTicket cancel = {});

    uint64_t generation() const { return generation_; }
    uint32_t fileCount() const { return static_cast<uint32_t>(files_.size()); }
    uint32_t dirCount() const { return static_cast<uint32_t>(dirs_.size()); }

    const DirRow &dir(uint32_t dirIdx) const { return dirs_[dirIdx]; }
    EntryRef fileRef(uint32_t fileRow) const { return files_[fileRow]; }
    EntryRef dirRef(uint32_t dirIdx) const { return dirs_[dirIdx].ref; }
    std::span<const EntryRef> fileRefs() const { return files_; }
    std::span<const DirRow> dirRows() const { return dirs_; }

    // First file row of directory dirIdx, or fileCount() for dirIdx == dirCount().
    // The files of the directory range [a, b) are [fileBeginOf(a), fileBeginOf(b)).
    uint32_t fileBeginOf(uint32_t dirIdx) const { return dirIdx < dirs_.size() ? dirs_[dirIdx].fileBegin : fileCount(); }

    // O(log D). Accepts Directory and MountPoint refs inside the indexed tree.
    std::optional<uint32_t> dirIndexOf(EntryRef dir) const;

    // Files: the subtree's file rows. Directories: the subtree's directory indices, root excluded.
    RowRange rowsUnder(uint32_t rootDir, ListMode mode) const;

    size_t memoryBytes() const;

private:
    FileIndex() = default;

    template<bool kCancellable>
    static std::unique_ptr<FileIndex> buildImpl(const DirEntryStore &entries,
                                                EntryRef scanRoot,
                                                uint64_t generation,
                                                CancelTicket cancel);

    std::vector<EntryRef> files_;
    std::vector<DirRow> dirs_;
    std::vector<uint64_t> dirLookup_; // dir ref << 32 | dir index, sorted
    uint64_t generation_ = 0;
};

static_assert(sizeof(FileIndex::DirRow) == 24);

} // namespace ldirstat
