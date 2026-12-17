#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "cancelticket.h"
#include "direntrystore.h"
#include "namestore.h"

namespace ldirstat {

enum class ListMode : uint8_t {
    Files,
    Directories,
};

// One immutable preorder for a finished scan. All windows use the same global file rows.
// Stores must not mutate while a job runs; any later store mutation makes the index stale.
class FileIndex {
public:
    static constexpr uint32_t kNoDir = std::numeric_limits<uint32_t>::max();

    // Directory d spans [d, dirEnd). Its direct files precede all descendants' files.
    struct DirRow {
        EntryRef ref;
        uint32_t parentDir = kNoDir;
        uint32_t fileBegin = 0;
        uint32_t directFileEnd = 0;
        uint32_t fileEnd = 0;
        uint32_t dirEnd = 0;
    };
    static_assert(sizeof(DirRow) == 24);

    struct RowRange {
        uint32_t begin = 0;
        uint32_t end = 0;

        uint32_t size() const { return end - begin; }
        bool empty() const { return begin == end; }
    };

    static std::unique_ptr<FileIndex> build(const DirEntryStore &entries,
                                            const NameStore &names,
                                            EntryRef scanRoot,
                                            uint64_t generation,
                                            CancelTicket cancel = {});
    FileIndex(const FileIndex &) = delete;
    FileIndex &operator=(const FileIndex &) = delete;

    uint64_t generation() const { return generation_; }
    uint32_t fileCount() const { return static_cast<uint32_t>(files_.size()); }
    uint32_t dirCount() const { return static_cast<uint32_t>(dirs_.size()); }
    size_t memoryBytes() const;

    const DirRow &dir(uint32_t d) const { return dirs_[d]; }
    EntryRef fileRef(uint32_t row) const { return files_[row]; }
    EntryRef dirRef(uint32_t d) const { return dirs_[d].ref; }
    std::span<const EntryRef> fileRefs() const { return files_; }
    std::span<const DirRow> dirRows() const { return dirs_; }

    uint32_t fileBeginOf(uint32_t d) const { return d == dirCount() ? fileCount() : dirs_[d].fileBegin; }
    uint32_t dirRank(uint32_t d) const { return ranks_[d]; }
    uint32_t dirOfFile(uint32_t row) const;
    std::optional<uint32_t> dirIndexOf(EntryRef ref) const;
    RowRange rowsUnder(uint32_t d, ListMode mode) const;

private:
    explicit FileIndex(uint64_t generation)
        : generation_(generation) {}

    template<bool kEnabled> bool collectRows(const DirEntryStore &entries, EntryRef scanRoot, CancelPoll<kEnabled> &poll);
    template<bool kEnabled> bool buildLookup(CancelTicket cancel, CancelPoll<kEnabled> &poll);
    template<bool kEnabled>
    bool buildRanks(const DirEntryStore &entries, const NameStore &names, CancelTicket cancel, CancelPoll<kEnabled> &poll);

    uint64_t generation_;
    std::vector<EntryRef> files_;
    std::vector<DirRow> dirs_;
    std::vector<uint64_t> lookup_; // High half is the entry ref, low half is the directory index.
    std::vector<uint32_t> ranks_;
};

} // namespace ldirstat
