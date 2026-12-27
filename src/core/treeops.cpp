#include "treeops.h"

#include "filecategorizer.h"

#include <algorithm>
#include <cstddef>
#include <sys/stat.h>
#include <thread>

namespace ldirstat {

namespace {

bool isExecutableByMode(mode_t mode) {
    return S_ISREG(mode) && (mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
}

// Stable descending sort by size. Ties keep chain order (getdents order before the first sort).
// Insertion sort for small directories avoids std::stable_sort's temporary buffer per call.
void stableSortBySizeDescending(std::vector<SortEntry> &items) {
    constexpr size_t kInsertionSortLimit = 24;
    if (items.size() <= kInsertionSortLimit) {
        for (size_t i = 1; i < items.size(); ++i) {
            const SortEntry item = items[i];
            size_t j = i;
            for (; j > 0 && items[j - 1].size < item.size; --j)
                items[j] = items[j - 1];
            items[j] = item;
        }
        return;
    }
    std::stable_sort(items.begin(), items.end(), [](const SortEntry &a, const SortEntry &b) { return a.size > b.size; });
}

template<typename Visitor> void traverseDirectoryTree(const DirEntryStore &entryStore, EntryRef rootRef, Visitor &&visit) {
    if (!rootRef.valid()) return;

    std::vector<EntryRef> stack;
    stack.push_back(rootRef);

    while (!stack.empty()) {
        const EntryRef dirRef = stack.back();
        stack.pop_back();

        const DirEntry &dir = entryStore[dirRef];
        if (!dir.isDir()) continue;

        visit(dirRef);

        for (EntryRef child = dir.firstChild; child.valid(); child = entryStore[child].nextSibling) {
            if (entryStore[child].isDir()) stack.push_back(child);
        }
    }
}

} // namespace

void sortDirectoryChildren(DirEntryStore &entryStore, EntryRef dirRef, std::vector<SortEntry> &scratch) {
    DirEntry &dir = entryStore[dirRef];
    if (dir.childCount < 2) return;

    scratch.clear();
    EntryRef child = dir.firstChild;
    while (child.valid()) {
        scratch.push_back({entryStore[child].allocatedSize, child});
        child = entryStore[child].nextSibling;
    }

    stableSortBySizeDescending(scratch);

    dir.firstChild = scratch[0].ref;
    for (size_t i = 0; i + 1 < scratch.size(); ++i)
        entryStore[scratch[i].ref].nextSibling = scratch[i + 1].ref;
    entryStore[scratch.back().ref].nextSibling = kNoEntry;
}

void sortTreeBySize(DirEntryStore &entryStore, EntryRef root, int workerCount, const std::atomic<bool> &stop) {
    if (!root.valid()) return;

    std::vector<EntryRef> sortTargets;
    sortTargets.reserve(static_cast<size_t>(entryStore[root].dirCount) + 1);
    traverseDirectoryTree(entryStore, root, [&sortTargets](EntryRef dirRef) { sortTargets.push_back(dirRef); });
    if (sortTargets.empty()) return;

    // Static slices: thread i sorts sortTargets[n * i / threadCount, n * (i + 1) / threadCount).
    const size_t threadCount = std::min(static_cast<size_t>(workerCount), sortTargets.size());

    auto sortSlice = [&entryStore, &stop, &sortTargets](size_t begin, size_t end) {
        std::vector<SortEntry> scratch;
        for (size_t i = begin; i < end; ++i) {
            if (stop.load(std::memory_order_relaxed)) return;
            sortDirectoryChildren(entryStore, sortTargets[i], scratch);
        }
    };

    std::vector<std::jthread> workers;
    workers.reserve(threadCount);
    for (size_t i = 0; i < threadCount; ++i) {
        const size_t begin = sortTargets.size() * i / threadCount;
        const size_t end = sortTargets.size() * (i + 1) / threadCount;
        workers.emplace_back(sortSlice, begin, end);
    }
    // Each std::jthread joins when `workers` goes out of scope.
}

bool isCachePathComponent(std::string_view component) {
    return component == "cache" || component == ".cache";
}

bool pathContainsCacheComponent(std::string_view path) {
    while (!path.empty()) {
        const size_t end = std::min(path.find('/'), path.size());
        if (isCachePathComponent(path.substr(0, end))) return true;
        path.remove_prefix(std::min(end + 1, path.size()));
    }
    return false;
}

FileType classifyFile(std::string_view name, mode_t mode, bool inCacheSubtree) {
    const FileType type = FileCategorizer::categorize(name);
    if (type != FileType::Unknown) return type;
    if (isExecutableByMode(mode)) return FileType::Executable;
    return inCacheSubtree ? FileType::Cache : FileType::Unknown;
}

bool modeMatchesType(const DirEntry &entry) {
    switch (entry.mode & S_IFMT) {
    case S_IFDIR: return entry.isDir();
    case S_IFREG: return entry.isFile();
    case S_IFLNK: return entry.type == EntryType::Symlink;
    case S_IFIFO:
    case S_IFCHR:
    case S_IFBLK:
    case S_IFSOCK: return entry.type == EntryType::Other;
    default: return true;
    }
}

} // namespace ldirstat
