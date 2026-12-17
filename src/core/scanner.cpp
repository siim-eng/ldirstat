#include "scanner.h"

#include "filecategorizer.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <linux/stat.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <thread>
#include <unistd.h>

namespace ldirstat {

namespace {

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
};

constexpr size_t kGetdentsBufSize = 32768;
constexpr size_t kInitialPathBufSize = 4096;

bool isDotOrDotdot(const char *name) {
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

bool isExecutableByMode(mode_t mode) {
    return S_ISREG(mode) && (mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
}

// Metadata the scanner needs per entry, filled by a single statx() call where available.
struct EntryStat {
    uint64_t size;
    uint64_t blocks;
    dev_t dev;
    mode_t mode;
    nlink_t nlink;
    uid_t uid;
    gid_t gid;
    int64_t mtimeSeconds;
    int64_t btimeSeconds; // 0 when the filesystem doesn't report birth time
};

bool statEntryFallback(int dirFd, const char *name, EntryStat &out) {
    struct stat st{};
    if (fstatat(dirFd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return false;
    out.size = static_cast<uint64_t>(st.st_size);
    out.blocks = static_cast<uint64_t>(st.st_blocks);
    out.dev = st.st_dev;
    out.mode = st.st_mode;
    out.nlink = st.st_nlink;
    out.uid = st.st_uid;
    out.gid = st.st_gid;
    out.mtimeSeconds = static_cast<int64_t>(st.st_mtim.tv_sec);
    out.btimeSeconds = 0;
    return true;
}

bool statEntry(int dirFd, const char *name, EntryStat &out) {
#ifdef SYS_statx
    // AT_NO_AUTOMOUNT matches fstatat(), which the kernel always runs without triggering automounts.
    struct statx stx{};
    if (syscall(SYS_statx, dirFd, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, STATX_BASIC_STATS | STATX_BTIME, &stx) == 0) {
        out.size = stx.stx_size;
        out.blocks = stx.stx_blocks;
        out.dev = makedev(stx.stx_dev_major, stx.stx_dev_minor);
        out.mode = stx.stx_mode;
        out.nlink = stx.stx_nlink;
        out.uid = stx.stx_uid;
        out.gid = stx.stx_gid;
        out.mtimeSeconds = stx.stx_mtime.tv_sec;
        out.btimeSeconds = (stx.stx_mask & STATX_BTIME) != 0 ? stx.stx_btime.tv_sec : 0;
        return true;
    }
    // statx missing (kernel < 4.11) or blocked by a seccomp filter: use the classic call.
    if (errno != ENOSYS && errno != EPERM) return false;
#endif
    return statEntryFallback(dirFd, name, out);
}

// Own attributes of a scan root (the scan root or a continued mount point).
void fillRootEntry(DirEntry &entry, const struct stat &st) {
    entry.type = EntryType::Directory;
    entry.allocatedSize = static_cast<uint64_t>(st.st_blocks) * 512;
    entry.apparentSize = static_cast<uint64_t>(st.st_size);
    entry.mode = static_cast<uint16_t>(st.st_mode);
    entry.uid = st.st_uid;
    entry.gid = st.st_gid;
}

// Stable descending sort by size. Ties keep chain order (getdents order before the first sort).
// Insertion sort for small directories avoids std::stable_sort's temporary buffer per call.
template<typename T> void stableSortBySizeDescending(std::vector<T> &items) {
    constexpr size_t kInsertionSortLimit = 24;
    if (items.size() <= kInsertionSortLimit) {
        for (size_t i = 1; i < items.size(); ++i) {
            const T item = items[i];
            size_t j = i;
            for (; j > 0 && items[j - 1].size < item.size; --j)
                items[j] = items[j - 1];
            items[j] = item;
        }
        return;
    }
    std::stable_sort(items.begin(), items.end(), [](const T &a, const T &b) { return a.size > b.size; });
}

bool isCachePathComponent(const char *component, size_t len) {
    return (len == 5 && std::memcmp(component, "cache", 5) == 0) || (len == 6 && std::memcmp(component, ".cache", 6) == 0);
}

bool pathContainsCacheComponent(const char *path) {
    const char *component = path;
    while (*component != '\0') {
        while (*component == '/')
            ++component;
        if (*component == '\0') break;

        const char *end = component;
        while (*end != '\0' && *end != '/')
            ++end;

        if (isCachePathComponent(component, static_cast<size_t>(end - component))) return true;
        component = end;
    }

    return false;
}

uint32_t packModifiedMinutes(const EntryStat &st) {
    int64_t seconds = st.mtimeSeconds;
    if (st.btimeSeconds > seconds) seconds = st.btimeSeconds;

    if (seconds <= 0) return 0;

    const uint64_t minutes = static_cast<uint64_t>(seconds / 60);
    if (minutes > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
        return std::numeric_limits<uint32_t>::max();
    }
    return static_cast<uint32_t>(minutes);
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

Scanner::Scanner(DirEntryStore &entryStore, NameStore &nameStore)
    : entryStore_(entryStore),
      nameStore_(nameStore) {}

// Worker threads never outlive the scan(), continueScan() or sortBySize() call
// that started them, so there is nothing to join here. Destroying a Scanner
// while another thread is still inside one of those calls is not supported;
// MainWindow waits for its scan thread before its members are destroyed.
Scanner::~Scanner() = default;

Scanner::WorkerCtx::WorkerCtx(DirEntryStore::AppendCursor entries, NameStore::AppendCursor names)
    : getdentsBuf(kGetdentsBufSize),
      pathBuf(kInitialPathBufSize),
      entryCursor(entries),
      nameCursor(names) {}

EntryRef Scanner::scan(const std::string &rootPath, int workerCount) {
    assert(workerCount > 0);
    resetRuntimeState();

    // Stat root to get its device.
    struct stat rootSt{};
    if (stat(rootPath.c_str(), &rootSt) != 0) return kNoEntry;
    // A root the workers can't open (no read permission, or not a directory) would come back as a valid,
    // empty tree, indistinguishable from an empty directory. Fail the scan instead, like continueScan().
    const int rootFd = open(rootPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rootFd < 0) return kNoEntry;
    close(rootFd);
    rootDev_ = rootSt.st_dev;

    // Create root entry.
    DirEntryStore::AppendCursor entryCursor = entryStore_.allocateAppendCursor();
    NameStore::AppendCursor nameCursor = nameStore_.allocateAppendCursor();
    EntryRef rootRef = entryStore_.add(entryCursor);
    if (!rootRef.valid()) {
        truncated_.store(true, std::memory_order_relaxed);
        return kNoEntry;
    }
    DirEntry &root = entryStore_[rootRef];
    fillRootEntry(root, rootSt);
    root.name = nameStore_.add(nameCursor, rootPath);
    root.setCacheSubtree(pathContainsCacheComponent(rootPath.c_str()));
    scanRoot_ = rootRef;

    // The first worker keeps appending to the pages that hold the root entry.
    runScanWorkers(rootRef, workerCount, {entryCursor}, {nameCursor});

    return rootRef;
}

bool Scanner::continueScan(EntryRef root, int workerCount) {
    assert(workerCount > 0);
    if (!root.valid()) return false;

    const DirEntry &existing = entryStore_[root];
    if (!existing.isMountPoint()) return false;

    resetRuntimeState();

    std::vector<char> pathBuf(kInitialPathBufSize);
    buildPath(root, pathBuf);

    struct stat rootSt{};
    if (stat(pathBuf.data(), &rootSt) != 0 || !S_ISDIR(rootSt.st_mode)) return false;

    int fd = open(pathBuf.data(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    close(fd);

    rootDev_ = rootSt.st_dev;

    DirEntry &rootEntry = entryStore_[root];
    fillRootEntry(rootEntry, rootSt);
    rootEntry.fileCount = 0;
    rootEntry.dirCount = 0;
    rootEntry.firstChild = kNoEntry;
    rootEntry.childCount = 0;
    rootEntry.setCacheSubtree(pathContainsCacheComponent(pathBuf.data()));

    scanRoot_ = root;

    // Fill partly used pages from earlier scans before allocating new ones.
    runScanWorkers(root,
                   workerCount,
                   entryStore_.reusableAppendCursors(static_cast<size_t>(workerCount)),
                   nameStore_.reusableAppendCursors(static_cast<size_t>(workerCount)));
    // A stopped continuation is reverted by the caller, so skip the tree walks.
    if (stopped()) return false;
    propagate(root, false);
    sortBySize(workerCount);
    return !stopped();
}

void Scanner::commitContinueScan(EntryRef root) {
    if (!root.valid()) return;

    DirEntry &rootEntry = entryStore_[root];
    rootEntry.type = EntryType::Directory;

    EntryRef ancestor = rootEntry.parent;
    while (ancestor.valid()) {
        DirEntry &entry = entryStore_[ancestor];
        entry.allocatedSize += rootEntry.allocatedSize;
        entry.apparentSize += rootEntry.apparentSize;
        entry.fileCount += rootEntry.fileCount;
        entry.dirCount += rootEntry.dirCount;
        ancestor = entry.parent;
    }

    std::vector<SortEntry> scratch;
    for (EntryRef dir = rootEntry.parent; dir.valid(); dir = entryStore_[dir].parent)
        sortDirectoryChildren(dir, scratch);
}

void Scanner::revertContinueScan(EntryRef root) {
    if (!root.valid()) return;

    DirEntry &rootEntry = entryStore_[root];
    rootEntry.type = EntryType::MountPoint;
    rootEntry.allocatedSize = 0;
    rootEntry.apparentSize = 0;
    rootEntry.fileCount = 0;
    rootEntry.dirCount = 0;
    rootEntry.firstChild = kNoEntry;
    rootEntry.childCount = 0;
}

void Scanner::stop() {
    // Workers poll stop_ between directories (DirWorkQueue::take()), between
    // getdents batches (scanDir()) and between directories in sortBySize().
    stopRequested_.store(true);
    stop_.store(true);
    queue_.wakeAll();
}

void Scanner::stopTruncated() {
    truncated_.store(true, std::memory_order_relaxed);
    stop_.store(true, std::memory_order_relaxed);
    queue_.wakeAll();
}

void Scanner::propagate(EntryRef root, bool includeAncestors) {
    if (!root.valid()) return;

    std::vector<EntryRef> stack;
    stack.push_back(root);
    EntryRef child = entryStore_[root].firstChild;
    bool dirPopped = false;
    while (!stack.empty() && child.valid()) {
        DirEntry &entry = entryStore_[child];
        if (entry.isDir() && entry.dirCount > 0 && !dirPopped) {
            // scanDir() already counted the directory's direct files and direct child
            // directories. Only descend when there are child directories whose
            // subtree totals still need to be folded into this entry first.
            stack.push_back(child);
            child = entry.firstChild;
            continue;
        }

        if (entry.isDir() && entry.parent.valid()) {
            DirEntry &parent = entryStore_[entry.parent];
            // Parents already include this directory in their direct dirCount from
            // scanDir(); propagate() only adds descendant directories and subtree
            // file/size totals.
            parent.fileCount += entry.fileCount;
            parent.dirCount += entry.dirCount;
            parent.allocatedSize += entry.allocatedSize;
            parent.apparentSize += entry.apparentSize;
        }
        dirPopped = false;
        child = entry.nextSibling;
        if (!child.valid()) {
            child = stack.back();
            stack.pop_back();
            dirPopped = true;
        }
    }

    if (!includeAncestors) return;

    const DirEntry &rootEntry = entryStore_[root];
    EntryRef ancestor = rootEntry.parent;
    while (ancestor.valid()) {
        DirEntry &entry = entryStore_[ancestor];
        entry.fileCount += rootEntry.fileCount;
        entry.dirCount += rootEntry.dirCount;
        entry.allocatedSize += rootEntry.allocatedSize;
        entry.apparentSize += rootEntry.apparentSize;
        ancestor = entry.parent;
    }
}

void Scanner::buildPath(EntryRef ref, std::vector<char> &pathBuf) {
    // avoid memory allocation per directory path creation, use scratch buffer
    // kind of useless optimization, but still worth around 2%-5%

    // Walk parent chain, collecting refs.
    EntryRef chain[256];
    int depth = 0;

    EntryRef cur = ref;
    while (cur.valid() && depth < 256) {
        chain[depth++] = cur;
        cur = entryStore_.at(cur).parent;
    }

    // Build path from root (chain[depth-1]) to target (chain[0]).
    // Root's name is the full root path; children are just filenames.
    size_t pos = 0;

    for (int i = depth - 1; i >= 0; --i) {
        std::string_view name = nameStore_.get(entryStore_.at(chain[i]).name);

        size_t needed = pos + 1 + name.size() + 1;
        if (needed > pathBuf.size()) pathBuf.resize(needed * 2);

        if (i < depth - 1) pathBuf[pos++] = '/';

        std::memcpy(pathBuf.data() + pos, name.data(), name.size());
        pos += name.size();
    }

    pathBuf[pos] = '\0';
}

void Scanner::resetRuntimeState() {
    stop_.store(false, std::memory_order_relaxed);
    stopRequested_.store(false, std::memory_order_relaxed);
    truncated_.store(false, std::memory_order_relaxed);
    filesScanned_.store(0, std::memory_order_relaxed);
    dirsScanned_.store(0, std::memory_order_relaxed);
    scanRoot_ = kNoEntry;
}

void Scanner::runScanWorkers(EntryRef root,
                             int workerCount,
                             std::vector<DirEntryStore::AppendCursor> entryCursors,
                             std::vector<NameStore::AppendCursor> nameCursors) {
    while (entryCursors.size() < static_cast<size_t>(workerCount))
        entryCursors.push_back(entryStore_.allocateAppendCursor());
    // A worker without a page could stop the scan while another worker still has room.
    std::erase_if(entryCursors, [](const DirEntryStore::AppendCursor &c) { return !c.valid(); });
    // Keep one worker so an empty directory can finish even without an entry page.
    const size_t count = std::max<size_t>(entryCursors.size(), 1);
    entryCursors.resize(count);
    while (nameCursors.size() < count)
        nameCursors.push_back(nameStore_.allocateAppendCursor());

    queue_.reset(root);

    {
        std::vector<std::jthread> workers;
        workers.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            workers.emplace_back([this, entryCursor = entryCursors[i], nameCursor = nameCursors[i]] {
                WorkerCtx ctx(entryCursor, nameCursor);
                workerLoop(ctx);
            });
        }
        // Each std::jthread joins when `workers` goes out of scope.
    }

    // Clear the worker stop flag so the partial tree can be sorted.
    // Check for user cancellation after clearing it so a racing stop() still takes effect.
    if (truncated_.load()) {
        stop_.store(false);
        if (stopRequested_.load()) stop_.store(true);
    }
}

void Scanner::workerLoop(WorkerCtx &ctx) {
    while (const std::optional<EntryRef> dir = queue_.take()) {
        scanDir(*dir, ctx);
        queue_.finish(ctx.subdirBatch);
        ctx.subdirBatch.clear();
    }
}

void Scanner::scanDir(EntryRef dirRef, WorkerCtx &ctx) {
    buildPath(dirRef, ctx.pathBuf);
    int fd = open(ctx.pathBuf.data(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;

    DirEntry &parent = entryStore_.at(dirRef);
    const bool cacheSubtree = parent.inCacheSubtree();
    EntryRef prevChild;
    uint32_t files = 0;
    uint32_t dirs = 0;
    uint64_t totalAllocatedBytes = 0;
    uint64_t totalApparentBytes = 0;
    bool outOfEntries = false;

    while (!outOfEntries) {
        if (stop_.load(std::memory_order_relaxed)) break;

        // using syscall instead of readdir allows us to reuse buffer, readdir does malloc internally
        long nread = syscall(SYS_getdents64, fd, ctx.getdentsBuf.data(), ctx.getdentsBuf.size());
        if (nread <= 0) break;

        for (long pos = 0; pos < nread;) {
            auto *d = reinterpret_cast<linux_dirent64 *>(ctx.getdentsBuf.data() + pos);
            pos += d->d_reclen;

            if (isDotOrDotdot(d->d_name)) continue;

            // Create entry. Without free entry pages the scan stops; the entries added so far keep
            // consistent totals because this directory is still finished below.
            EntryRef ref = entryStore_.add(ctx.entryCursor);
            if (!ref.valid()) {
                outOfEntries = true;
                stopTruncated();
                break;
            }
            DirEntry &entry = entryStore_.at(ref);
            const std::string_view nameView{d->d_name};
            entry.name = nameStore_.add(ctx.nameCursor, nameView);
            entry.parent = dirRef;

            // Stat for size, and same-filesystem filtering.
            EntryStat st{};
            bool haveStat = statEntry(fd, d->d_name, st);

            uint64_t allocatedBytes = 0;
            if (haveStat) {
                entry.apparentSize = st.size;
                entry.mode = static_cast<uint16_t>(st.mode);
                entry.uid = st.uid;
                entry.gid = st.gid;

                allocatedBytes = st.blocks * 512;
                if (S_ISREG(st.mode)) {
                    const uint64_t linkCount = static_cast<uint64_t>(st.nlink);
                    if (linkCount > 1) allocatedBytes /= linkCount;
                }
            }

            // Determine type: prefer d_type, fall back to stat.
            switch (d->d_type) {
            case DT_DIR: entry.type = EntryType::Directory; break;
            case DT_REG: entry.type = EntryType::File; break;
            case DT_LNK: entry.type = EntryType::Symlink; break;
            default:
                if (!haveStat) {
                    entry.type = EntryType::Other;
                } else if (S_ISDIR(st.mode)) {
                    entry.type = EntryType::Directory;
                } else if (S_ISREG(st.mode)) {
                    entry.type = EntryType::File;
                } else if (S_ISLNK(st.mode)) {
                    entry.type = EntryType::Symlink;
                } else {
                    entry.type = EntryType::Other;
                }
                break;
            }

            if (entry.type == EntryType::Directory && haveStat && st.dev != rootDev_) {
                entry.type = EntryType::MountPoint;
                entry.apparentSize = 0;
                allocatedBytes = 0;
            }

            if (entry.isDir()) entry.setCacheSubtree(cacheSubtree || isCachePathComponent(nameView.data(), nameView.size()));

            if (entry.isFile()) {
                FileType fileType = FileCategorizer::categorize(nameView);
                if (fileType == FileType::Unknown && haveStat && isExecutableByMode(st.mode)) fileType = FileType::Executable;
                if (fileType == FileType::Unknown && cacheSubtree) fileType = FileType::Cache;
                entry.fileType = fileType;
                entry.hardLinks = haveStat ? static_cast<uint32_t>(st.nlink) : 0;
                entry.setModifiedMinutes(haveStat ? packModifiedMinutes(st) : 0);
            }

            // Accumulate counts and totals.
            if (entry.isFile()) {
                ++files;
            } else if (entry.isDir()) {
                ++dirs;
            }
            entry.allocatedSize = allocatedBytes;
            // propagate() adds a directory's own bytes to the parent with its subtree total.
            if (entry.type != EntryType::Directory) {
                totalAllocatedBytes += allocatedBytes;
                totalApparentBytes += apparentContribution(entry);
            }

            // Chain child into parent's child list.
            if (prevChild.valid())
                entryStore_.at(prevChild).nextSibling = ref;
            else
                parent.firstChild = ref;
            prevChild = ref;
            ++parent.childCount;

            // Queue subdirectories (same filesystem only).
            if (entry.type == EntryType::Directory && haveStat && st.dev == rootDev_) {
                ctx.subdirBatch.push_back(ref);
            }
        }
    }

    parent.fileCount = files;
    parent.dirCount = dirs;
    parent.allocatedSize += totalAllocatedBytes;
    parent.apparentSize += totalApparentBytes;

    filesScanned_.fetch_add(files, std::memory_order_relaxed);
    dirsScanned_.fetch_add(1, std::memory_order_relaxed);

    close(fd);
}

void Scanner::sortDirectoryChildren(EntryRef dirRef, std::vector<SortEntry> &scratch) {
    DirEntry &dir = entryStore_[dirRef];
    if (dir.childCount < 2) return;

    scratch.clear();
    EntryRef child = dir.firstChild;
    while (child.valid()) {
        scratch.push_back({entryStore_[child].allocatedSize, child});
        child = entryStore_[child].nextSibling;
    }

    stableSortBySizeDescending(scratch);

    dir.firstChild = scratch[0].ref;
    for (size_t i = 0; i + 1 < scratch.size(); ++i)
        entryStore_[scratch[i].ref].nextSibling = scratch[i + 1].ref;
    entryStore_[scratch.back().ref].nextSibling = kNoEntry;
}

void Scanner::sortBySize(int workerCount) {
    const EntryRef sortRoot = scanRoot_;
    if (!sortRoot.valid()) return;

    std::vector<EntryRef> sortTargets;
    sortTargets.reserve(static_cast<size_t>(entryStore_[sortRoot].dirCount) + 1);
    traverseDirectoryTree(entryStore_, sortRoot, [&sortTargets](EntryRef dirRef) { sortTargets.push_back(dirRef); });
    if (sortTargets.empty()) return;

    // Static slices: thread i sorts sortTargets[n * i / threadCount, n * (i + 1) / threadCount).
    const size_t threadCount = std::min(static_cast<size_t>(workerCount), sortTargets.size());

    auto sortSlice = [this, &sortTargets](size_t begin, size_t end) {
        std::vector<SortEntry> scratch;
        for (size_t i = begin; i < end; ++i) {
            if (stop_.load(std::memory_order_relaxed)) return;
            sortDirectoryChildren(sortTargets[i], scratch);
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

} // namespace ldirstat
