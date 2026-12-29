#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string_view>
#include <vector>

#include "savedscan.h"

namespace ldirstat::detail {

// One entry as the file describes it. Fields that the file leaves out keep their defaults.
struct ScanItem {
    enum class Excluded : uint8_t {
        No,
        OtherFilesystem,
        Other, // by a pattern, for example
    };

    std::string_view name; // any bytes, valid during the call
    uint64_t apparentSize = 0;
    uint64_t allocatedSize = 0;     // of the whole file, not a share. A directory's own size.
    std::optional<uint64_t> device; // of the parent directory if missing
    uint64_t inode = 0;
    uint32_t modifiedMinutes = 0;
    uint32_t hardLinks = 0; // 0 if unknown
    uint16_t mode = 0;
    uint16_t scanErrno = 0;
    bool isHardLink = false; // the file has other links, even if `hardLinks` is unknown
    bool notRegular = false;
    bool readError = false;
    bool continuedMount = false;
    Excluded excluded = Excluded::No;
    ScanProblem problem = ScanProblem::None; // the reason for `readError`, None if unknown
    std::optional<EntryType> typeHint;       // for a leaf whose stat failed
};

// Builds the tree of a loaded scan from its entries in document order: every directory is followed by its children
// and then closed. Rejects entries that no scan can have.
class TreeBuilder {
public:
    using Kind = SavedScanError::Kind;

    static constexpr size_t kMaxDepth = 4096;
    static constexpr size_t kMaxNameSize = 4096;

    // `scan` must be new. `memoryLimit` applies to its stores. A small compressed file can hold billions of entries.
    // `progress` must outlive the builder.
    TreeBuilder(LoadedScan &scan, uint64_t memoryLimit, LoadProgress &progress);

    // The first entry is the root and must be a directory. Children follow a directory until closeDirectory().
    // Returns Kind::None, Damaged or TooLarge. Can also throw std::bad_alloc.
    Kind add(const ScanItem &item, bool isDirectory);
    void closeDirectory();
    // Number of open directories. 0 before the root is added and after it is closed.
    size_t depth() const { return open_.size(); }

    // Call it once, after the root is closed. Returns Kind::None or Cancelled.
    Kind finish(int workers, const std::stop_token &stop);

    // True if a link count was missing, so that sizes can differ from the program that wrote the file.
    bool hasEstimatedLinks() const { return hasEstimatedLinks_; }
    bool hasDirectorySizes() const { return hasDirectorySizes_; }

private:
    struct OpenDirectory {
        EntryRef ref;
        DirEntry *entry = nullptr;
        DirEntry *lastChild = nullptr;
        uint64_t device = 0;
        uint64_t lastChildSize = UINT64_MAX;
        bool canHaveChildren = true;
        bool sorted = true;
    };
    // A link to a file whose link count is not in the scan file.
    struct UncountedLink {
        uint64_t device = 0;
        uint64_t inode = 0;
        EntryRef ref;
        uint32_t countedLinks = 0; // links of the same file in `countedLinks_`, set only in the first of its links here
    };
    // Consecutive elements of `countedLinks_` on the same device.
    struct DeviceRun {
        uint64_t device = 0;
        size_t firstLink = 0;
    };

    bool exceedsMemoryLimit() const;
    void addLink(EntryRef ref, uint64_t device, const ScanItem &item);
    void addToParent(const DirEntry &child);
    bool shareUncountedLinks(const std::stop_token &stop);

    LoadedScan &scan_;
    uint64_t memoryLimit_;
    LoadProgress &progress_;
    DirEntryStore::AppendCursor entryCursor_;
    NameStore::AppendCursor nameCursor_;
    uint32_t entryCount_ = 0;
    std::vector<OpenDirectory> open_;
    std::vector<UncountedLink> uncountedLinks_;
    std::vector<EntryRef> countedLinks_; // needed only if there are uncounted links too
    std::vector<DeviceRun> countedLinkDevices_;
    std::vector<EntryRef> unsorted_; // directories whose children are not in order of size
    uint64_t allocatedSum_ = 0;      // over all entries, so no directory total can be larger
    uint64_t apparentSum_ = 0;
    bool hasEstimatedLinks_ = false;
    bool hasDirectorySizes_ = false;
};

} // namespace ldirstat::detail
