#include "treebuilder.h"

#include "fileparallel.h"
#include "treeops.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <functional>
#include <map>
#include <tuple>

#include <sys/stat.h>

namespace ldirstat::detail {
namespace {

using Excluded = ScanItem::Excluded;

constexpr uint32_t kCheckInterval = 4096; // entries
constexpr int kMaxSortWorkers = 8;

bool isValidName(std::string_view name, bool isRoot) {
    if (name.empty() || name.size() > TreeBuilder::kMaxNameSize || name == "." || name == "..") return false;
    // The name of the root is a path.
    return name.find('\0') == std::string_view::npos && (isRoot || name.find('/') == std::string_view::npos);
}

EntryType typeOf(const ScanItem &item, bool isDirectory) {
    const mode_t format = item.mode & S_IFMT;
    // ncdu also leaves out single files that are mounted from another filesystem.
    if (item.excluded == Excluded::OtherFilesystem && (isDirectory || format == 0)) return EntryType::MountPoint;
    if (isDirectory) return EntryType::Directory;
    if (item.excluded != Excluded::No) return EntryType::Other;
    if (format == S_IFLNK) return EntryType::Symlink;
    const bool statFailed = item.readError && item.problem == ScanProblem::StatFailed;
    if (statFailed && item.mode == 0 && item.typeHint) return *item.typeHint;
    return item.notRegular || (format != 0 && format != S_IFREG) ? EntryType::Other : EntryType::File;
}

ScanProblem problemOf(const ScanItem &item, const DirEntry &entry) {
    if (item.excluded != Excluded::No && !entry.isMountPoint()) return ScanProblem::Excluded;
    if (!item.readError) return ScanProblem::None;
    if (item.problem != ScanProblem::None) return item.problem;
    return entry.isDir() ? ScanProblem::ReadFailed : ScanProblem::ImportedError;
}

} // namespace

TreeBuilder::TreeBuilder(LoadedScan &scan, uint64_t memoryLimit, LoadProgress &progress)
    : scan_(scan),
      memoryLimit_(memoryLimit),
      progress_(progress),
      nameCursor_(scan.names.allocateAppendCursor()) {
    assert(scan.entries.pageCount() == 0);
}

TreeBuilder::Kind TreeBuilder::add(const ScanItem &item, bool isDirectory) {
    const bool isRoot = open_.empty();
    assert(!isRoot || (isDirectory && !scan_.root.valid()));
    if (!isValidName(item.name, isRoot)) return Kind::Damaged;
    if (isRoot ? item.excluded != Excluded::No : !open_.back().canHaveChildren) return Kind::Damaged;
    if (isDirectory ? open_.size() >= kMaxDepth : S_ISDIR(item.mode)) return Kind::Damaged;

    if (++entryCount_ % kCheckInterval == 0) {
        progress_.entries.store(entryCount_, std::memory_order_relaxed);
        if (exceedsMemoryLimit()) return Kind::TooLarge;
    }
    const EntryRef ref = scan_.entries.add(entryCursor_);
    if (!ref.valid()) return Kind::TooLarge;

    DirEntry &entry = scan_.entries[ref];
    entry.type = typeOf(item, isDirectory);
    entry.mode = item.mode;
    entry.uid = entry.gid = DirEntry::kUnknownOwner;
    // An excluded leaf is always EntryType::Other, also if its mode is that of a regular file.
    if ((item.excluded == Excluded::No || entry.isDir()) && !modeMatchesType(entry)) return Kind::Damaged;
    entry.name = scan_.names.add(nameCursor_, item.name);

    uint64_t device = item.device.value_or(0);
    bool inCacheSubtree = false;
    if (isRoot) {
        scan_.root = ref;
        inCacheSubtree = pathContainsCacheComponent(item.name);
    } else {
        OpenDirectory &parent = open_.back();
        entry.parent = parent.ref;
        (parent.lastChild != nullptr ? parent.lastChild->nextSibling : parent.entry->firstChild) = ref;
        parent.lastChild = &entry;
        ++parent.entry->childCount;
        if (!item.device) device = parent.device;
        inCacheSubtree = parent.entry->inCacheSubtree();
    }

    if (item.excluded == Excluded::No) {
        entry.allocatedSize = item.allocatedSize;
        entry.apparentSize = item.apparentSize;
    }
    if (entry.isDir()) {
        entry.setCacheSubtree(inCacheSubtree || (!isRoot && isCachePathComponent(item.name)));
        hasDirectorySizes_ |= (entry.allocatedSize | entry.apparentSize) != 0;
        if (!isRoot && item.excluded == Excluded::No && (item.continuedMount || device != open_.back().device))
            entry.flags |= DirEntry::kContinuedMountFlag;
    } else if (entry.isFile()) {
        entry.fileType = classifyFile(item.name, item.mode, inCacheSubtree);
        entry.setModifiedMinutes(item.modifiedMinutes);
        entry.setInode(item.inode);
        // A live scan also has no link count after a failed stat.
        entry.hardLinks = item.hardLinks == 0 && !item.readError ? 1 : item.hardLinks;
        if (item.hardLinks > 1) entry.allocatedSize /= item.hardLinks;
        if (item.isHardLink || item.hardLinks > 1) {
            hasEstimatedLinks_ |= item.hardLinks == 0;
            if (item.inode != 0) addLink(ref, device, item);
        }
    }
    if (const ScanProblem problem = problemOf(item, entry); problem != ScanProblem::None)
        scan_.problems.record(entry, ref, problem, problem == item.problem ? item.scanErrno : 0);

    if (__builtin_add_overflow(allocatedSum_, entry.allocatedSize, &allocatedSum_)
        || __builtin_add_overflow(apparentSum_, apparentContribution(entry), &apparentSum_))
        return Kind::Damaged;

    if (isDirectory)
        open_.push_back({.ref = ref, .entry = &entry, .device = device, .canHaveChildren = item.excluded == Excluded::No});
    else
        addToParent(entry);
    return Kind::None;
}

void TreeBuilder::closeDirectory() {
    const OpenDirectory closed = open_.back();
    open_.pop_back();
    if (!closed.sorted) unsorted_.push_back(closed.ref);
    if (!open_.empty()) addToParent(*closed.entry);
}

// Adds the finished totals of a child to the innermost open directory.
void TreeBuilder::addToParent(const DirEntry &child) {
    OpenDirectory &parent = open_.back();
    DirEntry &dir = *parent.entry;
    if (child.hasIncompleteTotal()) dir.flags |= DirEntry::kIncompleteSubtreeFlag;
    dir.allocatedSize += child.allocatedSize;
    dir.apparentSize += apparentContribution(child);
    if (child.isDir()) {
        dir.fileCount += child.fileCount;
        dir.dirCount += child.dirCount + 1;
    } else if (child.isFile()) {
        ++dir.fileCount;
    }
    if (child.allocatedSize > parent.lastChildSize) parent.sorted = false;
    parent.lastChildSize = child.allocatedSize;
}

void TreeBuilder::addLink(EntryRef ref, uint64_t device, const ScanItem &item) {
    if (item.hardLinks == 0) {
        uncountedLinks_.push_back({.device = device, .inode = item.inode, .ref = ref});
        return;
    }
    if (countedLinkDevices_.empty() || countedLinkDevices_.back().device != device)
        countedLinkDevices_.push_back({.device = device, .firstLink = countedLinks_.size()});
    countedLinks_.push_back(ref);
}

bool TreeBuilder::exceedsMemoryLimit() const {
    const uint64_t used = uint64_t{scan_.entries.pageCount()} * sizeof(DirEntryStore::PageHandle)
                          + uint64_t{scan_.names.pageCount()} * sizeof(NameStore::PageHandle)
                          + uint64_t{uncountedLinks_.capacity()} * sizeof(UncountedLink)
                          + uint64_t{countedLinks_.capacity()} * sizeof(EntryRef)
                          + uint64_t{countedLinkDevices_.capacity()} * sizeof(DeviceRun);
    return used > memoryLimit_;
}

// Divides the size of a file by the number of its links in the scan, for the links without a link count of their own.
// Returns false after a stop request.
bool TreeBuilder::shareUncountedLinks(const std::stop_token &stop) {
    progress_.begin(LoadProgress::Phase::Links, countedLinks_.size() + uncountedLinks_.size());
    const auto fileOf = [](const UncountedLink &link) {
        return std::pair(link.device, link.inode);
    };
    std::ranges::sort(uncountedLinks_, {}, [](const UncountedLink &link) {
        return std::tuple(link.device, link.inode, link.ref.value);
    });

    // Links with a link count keep their share, but they are links of the same file.
    for (size_t run = 0; run < countedLinkDevices_.size(); ++run) {
        const auto [device, firstLink] = countedLinkDevices_[run];
        const size_t endLink =
            run + 1 < countedLinkDevices_.size() ? countedLinkDevices_[run + 1].firstLink : countedLinks_.size();
        for (size_t i = firstLink; i < endLink; ++i) {
            if (stop.stop_requested()) return false;
            const std::pair file(device, scan_.entries[countedLinks_[i]].inode());
            const auto first = std::ranges::lower_bound(uncountedLinks_, file, {}, fileOf);
            if (first != uncountedLinks_.end() && fileOf(*first) == file) ++first->countedLinks;
            progress_.done.fetch_add(1, std::memory_order_relaxed);
        }
    }

    struct Sizes {
        uint64_t allocated = 0;
        uint64_t apparent = 0;
    };
    // What to subtract from each directory. The stores were filled in document order, so a directory has a smaller
    // reference than everything in it. Going from the largest to the smallest visits every directory once.
    std::map<uint32_t, Sizes, std::greater<>> excess;
    for (size_t first = 0, end = 0; first < uncountedLinks_.size(); first = end) {
        while (end < uncountedLinks_.size() && fileOf(uncountedLinks_[end]) == fileOf(uncountedLinks_[first]))
            ++end;
        const uint32_t count = static_cast<uint32_t>(end - first) + uncountedLinks_[first].countedLinks;
        progress_.done.fetch_add(end - first, std::memory_order_relaxed);
        if (count == 1) continue; // the other links are outside of the scan
        for (size_t i = first; i < end; ++i) {
            if (stop.stop_requested()) return false;
            DirEntry &entry = scan_.entries[uncountedLinks_[i].ref];
            Sizes &parent = excess[entry.parent.value];
            parent.allocated += entry.allocatedSize - entry.allocatedSize / count;
            parent.apparent += entry.apparentSize - entry.apparentSize / count;
            entry.allocatedSize /= count;
            entry.hardLinks = count;
        }
    }
    progress_.begin(LoadProgress::Phase::Totals, 0); // the number of directories is not known
    while (!excess.empty()) {
        if (stop.stop_requested()) return false;
        const auto [value, sizes] = *excess.begin();
        excess.erase(excess.begin());
        DirEntry &dir = scan_.entries[EntryRef{value}];
        dir.allocatedSize -= sizes.allocated;
        dir.apparentSize -= sizes.apparent;
        unsorted_.push_back(EntryRef{value});
        if (dir.parent.valid()) {
            Sizes &parent = excess[dir.parent.value];
            parent.allocated += sizes.allocated;
            parent.apparent += sizes.apparent;
        }
    }
    return true;
}

TreeBuilder::Kind TreeBuilder::finish(int workers, const std::stop_token &stop) {
    assert(scan_.root.valid() && open_.empty());
    progress_.entries = entryCount_;
    if (!uncountedLinks_.empty()) {
        if (!shareUncountedLinks(stop)) return Kind::Cancelled;
        // Two workers must not sort the same directory.
        std::ranges::sort(unsorted_, {}, &EntryRef::value);
        const auto duplicates = std::ranges::unique(unsorted_);
        unsorted_.erase(duplicates.begin(), duplicates.end());
    }

    progress_.begin(LoadProgress::Phase::Sorting, unsorted_.size());
    std::atomic<size_t> next{0};
    const size_t threads = std::min(static_cast<size_t>(std::clamp(workers, 1, kMaxSortWorkers)), unsorted_.size());
    runWorkers(static_cast<uint32_t>(threads), [&](uint32_t) {
        std::vector<SortEntry> scratch;
        while (!stop.stop_requested()) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= unsorted_.size()) return;
            sortDirectoryChildren(scan_.entries, unsorted_[i], scratch);
            progress_.done.fetch_add(1, std::memory_order_relaxed);
        }
    });
    return stop.stop_requested() ? Kind::Cancelled : Kind::None;
}

} // namespace ldirstat::detail
