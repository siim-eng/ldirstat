#include "scanner.h"

#include "filecategorizer.h"
#include "scanio.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <dirent.h>
#include <limits>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace ldirstat {

namespace {

using scanio::EntryStat;

constexpr size_t kGetdentsBufSize = 32768;
constexpr size_t kInitialPathBufSize = 4096;

bool isDotOrDotdot(const char *name) {
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

bool isExecutableByMode(mode_t mode) {
    return S_ISREG(mode) && (mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
}

template<typename Operation> auto retryInterrupted(Operation operation) {
    int retries = 2;
    auto result = operation();
    while (result < 0 && errno == EINTR && retries > 0) {
        --retries;
        result = operation();
    }
    return result;
}

int lookupChild(int fd, const char *name, EntryStat &st) {
    // A blocked or unsupported statx switches to fstatat once. Interruption
    // retries share one budget across both calls.
    bool fallback = false;
    const int result = retryInterrupted([&] {
        int rc = scanio::statEntry(fd, name, st, fallback);
        if (rc < 0 && !fallback && (errno == ENOSYS || errno == EPERM)) {
            fallback = true;
            rc = scanio::statEntry(fd, name, st, true);
        }
        return rc;
    });
    return result < 0 ? errno : 0;
}

int checkRoot(const char *path, struct stat &st) {
    const int fd = retryInterrupted([&] { return scanio::openDirectory(path); });
    if (fd < 0) return errno;
    // Opening can trigger an automount, so take the device from the open directory.
    const int error = retryInterrupted([&] { return scanio::statDirectory(fd, st); }) < 0 ? errno : 0;
    close(fd);
    return error;
}

void markMountPoint(DirEntry &entry) {
    entry.type = EntryType::MountPoint;
    entry.allocatedSize = 0;
    entry.apparentSize = 0;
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

// Parents already include the child directory in their direct dirCount from scanDir().
void addDirectoryTotals(DirEntry &parent, const DirEntry &child) {
    if (child.hasIncompleteTotal()) parent.flags |= DirEntry::kIncompleteSubtreeFlag;
    parent.fileCount += child.fileCount;
    parent.dirCount += child.dirCount;
    parent.allocatedSize += child.allocatedSize;
    parent.apparentSize += child.apparentSize;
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

Scanner::WorkerCtx::WorkerCtx(DirEntryStore::AppendCursor entries, NameStore::AppendCursor names, WorkerProblems &workerProblems)
    : problems(workerProblems),
      getdentsBuf(kGetdentsBufSize),
      pathBuf(kInitialPathBufSize),
      entryCursor(entries),
      nameCursor(names) {}

EntryRef Scanner::scan(const std::string &rootPath, int workerCount) {
    assert(workerCount > 0);
    resetRuntimeState();

    clearResults();
    const int64_t startedAt =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    struct stat rootSt{};
    rootError_ = checkRoot(rootPath.c_str(), rootSt);
    if (rootError_ != 0) return kNoEntry;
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

    if (rootError_ != 0) return kNoEntry;
    if (!stopped()) {
        publishedProblems_ = std::move(pendingProblems_);
        devices_.emplace_back(rootRef, rootDev_);
        startedAt_ = startedAt;
    } else {
        pendingProblems_ = {};
    }
    return rootRef;
}

void Scanner::clearResults() {
    publishedProblems_ = {};
    devices_.clear();
    startedAt_ = 0;
}

bool Scanner::continueScan(EntryRef root, int workerCount) {
    assert(workerCount > 0);
    if (!root.valid()) return false;

    const DirEntry &existing = entryStore_[root];
    if (!existing.isMountPoint()) return false;

    resetRuntimeState();
    savedMount_ = existing;

    std::vector<EntryRef> pathChain;
    std::vector<char> pathBuf(kInitialPathBufSize);
    buildPath(root, pathChain, pathBuf);
    struct stat rootSt{};
    rootError_ = checkRoot(pathBuf.data(), rootSt);
    if (rootError_ != 0) return false;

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
    if (stopped() || rootError_ != 0) return false;
    propagate(root);
    sortBySize(workerCount);
    return !stopped();
}

void Scanner::commitContinueScan(EntryRef root) {
    if (!root.valid()) return;

    DirEntry &rootEntry = entryStore_[root];
    rootEntry.type = EntryType::Directory;
    rootEntry.flags |= DirEntry::kContinuedMountFlag;
    publishedProblems_.merge(std::move(pendingProblems_));
    devices_.emplace_back(root, rootDev_);

    EntryRef ancestor = rootEntry.parent;
    while (ancestor.valid()) {
        DirEntry &entry = entryStore_[ancestor];
        addDirectoryTotals(entry, rootEntry);
        ancestor = entry.parent;
    }

    std::vector<SortEntry> scratch;
    for (EntryRef dir = rootEntry.parent; dir.valid(); dir = entryStore_[dir].parent)
        sortDirectoryChildren(dir, scratch);
}

void Scanner::revertContinueScan(EntryRef root) {
    if (!root.valid()) return;

    entryStore_[root] = savedMount_;
    pendingProblems_ = {};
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
    stop_.store(true, std::memory_order_release);
    queue_.wakeAll();
}

void Scanner::propagate(EntryRef root) {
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

        if (entry.isDir() && entry.parent.valid()) addDirectoryTotals(entryStore_[entry.parent], entry);
        dirPopped = false;
        child = entry.nextSibling;
        if (!child.valid()) {
            child = stack.back();
            stack.pop_back();
            dirPopped = true;
        }
    }
}

void Scanner::buildPath(EntryRef ref, std::vector<EntryRef> &chain, std::vector<char> &pathBuf) {
    // Walk parent chain to root using reusable scratch storage.
    chain.clear();
    for (EntryRef cur = ref; cur.valid(); cur = entryStore_.at(cur).parent)
        chain.push_back(cur);

    // Build path from root (chain.back()) to target (chain.front()).
    // Root's name is the full root path; children are just filenames.
    size_t pos = 0;

    for (size_t i = chain.size(); i-- > 0;) {
        std::string_view name = nameStore_.get(entryStore_.at(chain[i]).name);

        const size_t needed = pos + 1 + name.size() + 1;
        if (needed > pathBuf.size()) pathBuf.resize(needed * 2);

        if (i + 1 < chain.size()) pathBuf[pos++] = '/';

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
    pendingProblems_ = {};
    rootError_ = 0;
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
    std::vector<WorkerProblems> workerProblems(count);

    {
        std::vector<std::jthread> workers;
        workers.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            workers.emplace_back(
                [this, entryCursor = entryCursors[i], nameCursor = nameCursors[i], &problems = workerProblems[i]] {
                WorkerCtx ctx(entryCursor, nameCursor, problems);
                workerLoop(ctx);
            });
        }
        // Each std::jthread joins when `workers` goes out of scope.
    }

    finalizeScan(root, workerProblems);
}

void Scanner::finalizeScan(EntryRef root, std::vector<WorkerProblems> &workerProblems) {
    // Root can fail to reopen if it vanishes or loses permission after checkRoot().
    if (entryStore_[root].scanProblem() == ScanProblem::OpenFailed) {
        rootError_ = entryStore_[root].scanErrno;
        return;
    }

    std::vector<EntryRef> vanishedParents;
    for (auto &worker : workerProblems) {
        pendingProblems_.merge(std::move(worker.direct));
        vanishedParents.insert(vanishedParents.end(), worker.vanishedParents.begin(), worker.vanishedParents.end());
    }
    unlinkVanished(entryStore_, vanishedParents);

    // Clear the worker stop flag so the partial tree can be sorted.
    // Check for user cancellation after clearing it so a racing stop() still takes effect.
    if (truncated_.load()) {
        for (EntryRef ref : queue_.drainPending())
            pendingProblems_.record(entryStore_[ref], ref, ScanProblem::NotScanned);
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

namespace {

EntryType childType(uint8_t hint, mode_t mode) {
    switch (hint) {
    case DT_DIR: return EntryType::Directory;
    case DT_REG: return EntryType::File;
    case DT_LNK: return EntryType::Symlink;
    default:
        if (S_ISDIR(mode)) return EntryType::Directory;
        if (S_ISREG(mode)) return EntryType::File;
        if (S_ISLNK(mode)) return EntryType::Symlink;
        return EntryType::Other;
    }
}

// A failed lookup leaves st zero-initialized; keep the name and type hint.
void fillChild(DirEntry &entry, const scanio::linux_dirent64 &item, const EntryStat &st, bool cacheSubtree) {
    entry.type = childType(item.d_type, st.mode);
    entry.mode = static_cast<uint16_t>(st.mode);
    entry.uid = st.uid;
    entry.gid = st.gid;
    entry.apparentSize = st.size;
    entry.allocatedSize = st.blocks * 512;

    if (entry.isDir()) {
        entry.setCacheSubtree(cacheSubtree || isCachePathComponent(item.d_name, entry.name.length));
    } else if (entry.isFile()) {
        entry.setInode(st.ino);
        if (st.nlink > 1) entry.allocatedSize /= st.nlink;
        FileType type = FileCategorizer::categorize(std::string_view(item.d_name, entry.name.length));
        if (type == FileType::Unknown && isExecutableByMode(st.mode)) type = FileType::Executable;
        if (type == FileType::Unknown && cacheSubtree) type = FileType::Cache;
        entry.fileType = type;
        entry.hardLinks = static_cast<uint32_t>(st.nlink);
        entry.setModifiedMinutes(packModifiedMinutes(st));
    }
}

} // namespace

void Scanner::scanDir(EntryRef dirRef, WorkerCtx &ctx) {
    buildPath(dirRef, ctx.pathChain, ctx.pathBuf);
    DirEntry &dir = entryStore_.at(dirRef);
    const int fd = retryInterrupted([&] { return scanio::openDirectory(ctx.pathBuf.data()); });
    if (fd < 0) {
        const int error = errno;
        if (error == ENOENT && dirRef != scanRoot_) {
            dir.flags |= DirEntry::kVanishedFlag;
            ctx.problems.vanishedParents.push_back(dir.parent);
        } else {
            ctx.problems.direct.record(dir, dirRef, ScanProblem::OpenFailed, error);
        }
        return;
    }

    if (stop_.load(std::memory_order_acquire)) {
        if (truncated()) ctx.problems.direct.record(dir, dirRef, ScanProblem::NotScanned);
        close(fd);
        return;
    }

    // Opening can automount another filesystem, such as a ZFS snapshot, after lookupChild() saw the parent's device.
    struct stat opened{};
    int openError = retryInterrupted([&] { return scanio::statDirectory(fd, opened); }) < 0 ? errno : 0;
    const bool otherDevice = openError == 0 && opened.st_dev != rootDev_;
    // The root was mounted over or unmounted since checkRoot(), so its recorded device and attributes are wrong.
    if (otherDevice && dirRef == scanRoot_) openError = ESTALE;
    if (openError != 0 || otherDevice) {
        if (openError != 0)
            ctx.problems.direct.record(dir, dirRef, ScanProblem::OpenFailed, openError);
        else
            markMountPoint(dir);
        close(fd);
        return;
    }

    EntryRef *next = &dir.firstChild;
    for (;;) {
        const long nread =
            retryInterrupted([&] { return scanio::readDirectory(fd, ctx.getdentsBuf.data(), ctx.getdentsBuf.size()); });
        if (nread == 0) break;
        if (nread < 0) {
            ctx.problems.direct.record(dir, dirRef, ScanProblem::ReadFailed, errno);
            break;
        }

        bool outOfEntries = false;
        for (long pos = 0; pos < nread;) {
            const auto *item = reinterpret_cast<const scanio::linux_dirent64 *>(ctx.getdentsBuf.data() + pos);
            pos += item->d_reclen;
            if (isDotOrDotdot(item->d_name)) continue;

            EntryStat st{};
            const int error = lookupChild(fd, item->d_name, st);
            if (error == ENOENT) continue;

            const EntryRef ref = entryStore_.add(ctx.entryCursor);
            if (!ref.valid()) {
                stopTruncated();
                ctx.problems.direct.record(dir, dirRef, ScanProblem::Truncated);
                outOfEntries = true;
                break;
            }
            DirEntry &entry = entryStore_.at(ref);
            entry.name = nameStore_.add(ctx.nameCursor, item->d_name);
            entry.parent = dirRef;
            fillChild(entry, *item, st, dir.inCacheSubtree());
            if (error != 0) {
                ctx.problems.direct.record(entry, ref, ScanProblem::StatFailed, error);
                dir.flags |= DirEntry::kIncompleteSubtreeFlag;
            } else if (entry.isDir()) {
                // Never cross a filesystem boundary without a verified device.
                if (st.dev == rootDev_) {
                    ctx.subdirBatch.push_back(ref);
                } else {
                    markMountPoint(entry);
                }
            }

            // Pages stay put while other workers append. Only this worker links these siblings.
            *next = ref;
            next = &entry.nextSibling;
            ++dir.childCount;
            if (entry.isDir()) {
                ++dir.dirCount; // propagate() adds directory bytes after workers join.
            } else {
                if (entry.isFile()) ++dir.fileCount;
                dir.allocatedSize += entry.allocatedSize;
                dir.apparentSize += apparentContribution(entry);
            }
        }

        if (outOfEntries) break;
        if (stop_.load(std::memory_order_acquire)) {
            if (truncated()) ctx.problems.direct.record(dir, dirRef, ScanProblem::Truncated);
            break;
        }
    }

    filesScanned_.fetch_add(dir.fileCount, std::memory_order_relaxed);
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
