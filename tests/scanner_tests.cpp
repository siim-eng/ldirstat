#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "scanio.h"
#include "scanner.h"

namespace {

namespace fs = std::filesystem;

struct TempDir {
    fs::path path;

    TempDir() {
        std::string templ = (fs::temp_directory_path() / "ldirstat-scanner-XXXXXX").string();
        std::vector<char> buffer(templ.begin(), templ.end());
        buffer.push_back('\0');
        char *created = ::mkdtemp(buffer.data());
        REQUIRE(created != nullptr);
        path = created;
    }

    ~TempDir() {
        if (path.empty()) return;
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void writeFile(const fs::path &path, std::string_view contents) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(::write(fd, contents.data(), contents.size()) == static_cast<ssize_t>(contents.size()));
    REQUIRE(::close(fd) == 0);
}

std::string sizedContents(size_t size, char fill) {
    return std::string(size, fill);
}

// Reference total for a single-filesystem fixture.
uint64_t referenceAllocatedBytes(const fs::path &path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) return 0;

    uint64_t bytes = static_cast<uint64_t>(st.st_blocks) * 512;
    if (S_ISREG(st.st_mode) && st.st_nlink > 1) bytes /= static_cast<uint64_t>(st.st_nlink);
    if (!S_ISDIR(st.st_mode)) return bytes;

    std::error_code ec;
    for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
        bytes += referenceAllocatedBytes(it->path());
    return bytes;
}

ldirstat::EntryRef findChild(const ldirstat::DirEntryStore &entries,
                             const ldirstat::NameStore &names,
                             ldirstat::EntryRef dirRef,
                             std::string_view name) {
    for (ldirstat::EntryRef child = entries[dirRef].firstChild; child.valid(); child = entries[child].nextSibling) {
        if (names.get(entries[child].name) == name) return child;
    }
    return ldirstat::kNoEntry;
}

constexpr off_t kSparseFileSize = off_t{8} * 1024 * 1024;

void buildSizeAccountingTree(const fs::path &root) {
    writeFile(root / "small.txt", "small");
    writeFile(root / "pair-a.bin", sizedContents(20000, 'p'));
    REQUIRE(fs::create_directory(root / "empty"));
    REQUIRE(fs::create_directory(root / "sub"));
    writeFile(root / "sub" / "medium.bin", sizedContents(70000, 'm'));
    REQUIRE(::link((root / "pair-a.bin").c_str(), (root / "sub" / "pair-b.bin").c_str()) == 0);
    REQUIRE(::symlink("medium.bin", (root / "sub" / "link").c_str()) == 0);
    REQUIRE(fs::create_directory(root / "sub" / "deeper"));
    writeFile(root / "sub" / "deeper" / "tiny.txt", "t");

    const fs::path sparsePath = root / "sub" / "deeper" / "sparse.bin";
    const int fd = ::open(sparsePath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(::ftruncate(fd, kSparseFileSize) == 0);
    REQUIRE(::pwrite(fd, "x", 1, kSparseFileSize / 2) == 1);
    REQUIRE(::close(fd) == 0);
}

void collectDescendantSnapshot(const ldirstat::DirEntryStore &entries,
                               const ldirstat::NameStore &names,
                               ldirstat::EntryRef dirRef,
                               const std::string &prefix,
                               std::vector<std::string> &snapshot) {
    for (ldirstat::EntryRef child = entries[dirRef].firstChild; child.valid(); child = entries[child].nextSibling) {
        const ldirstat::DirEntry &entry = entries[child];
        const std::string name(names.get(entry.name));
        const std::string path = prefix.empty() ? name : prefix + "/" + name;
        snapshot.push_back(path + "|" + std::to_string(static_cast<int>(entry.type)) + "|" + std::to_string(entry.allocatedSize)
                           + "|" + std::to_string(entry.apparentSize) + "|"
                           + std::to_string(entry.isFile() ? entry.inode() : entry.childCount));
        if (entry.isDir()) collectDescendantSnapshot(entries, names, child, path, snapshot);
    }
}

std::vector<std::string> descendantSnapshot(const ldirstat::DirEntryStore &entries,
                                            const ldirstat::NameStore &names,
                                            ldirstat::EntryRef rootRef) {
    std::vector<std::string> snapshot;
    collectDescendantSnapshot(entries, names, rootRef, {}, snapshot);
    std::sort(snapshot.begin(), snapshot.end());
    return snapshot;
}

std::vector<ldirstat::EntryRef> childRefs(const ldirstat::DirEntryStore &entries, ldirstat::EntryRef dirRef) {
    std::vector<ldirstat::EntryRef> refs;
    for (ldirstat::EntryRef child = entries[dirRef].firstChild; child.valid(); child = entries[child].nextSibling)
        refs.push_back(child);
    return refs;
}

void checkChildrenSortedBySize(const ldirstat::DirEntryStore &entries, ldirstat::EntryRef dirRef) {
    uint64_t prevSize = UINT64_MAX;
    for (ldirstat::EntryRef child = entries[dirRef].firstChild; child.valid(); child = entries[child].nextSibling) {
        const uint64_t size = entries[child].allocatedSize;
        CHECK(size <= prevSize);
        prevSize = size;
    }
}

// Reference apparent total: own st_size plus each child's contribution (hard-linked regular
// files count st_size / nlink, like DirEntry's apparentContribution()).
uint64_t referenceApparentBytes(const fs::path &path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) return 0;

    uint64_t bytes = static_cast<uint64_t>(st.st_size);
    if (S_ISREG(st.st_mode) && st.st_nlink > 1) bytes /= static_cast<uint64_t>(st.st_nlink);
    if (!S_ISDIR(st.st_mode)) return bytes;

    std::error_code ec;
    for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
        bytes += referenceApparentBytes(it->path());
    return bytes;
}

// A directory's own bytes: what it holds beyond the sum of its children.
struct OwnBytes {
    uint64_t allocated = 0;
    uint64_t apparent = 0;
};

void recordOwnBytes(const ldirstat::DirEntryStore &entries, ldirstat::EntryRef dirRef, std::map<uint32_t, OwnBytes> &own) {
    const ldirstat::DirEntry &dir = entries[dirRef];
    OwnBytes bytes{dir.allocatedSize, dir.apparentSize};
    for (ldirstat::EntryRef child = dir.firstChild; child.valid(); child = entries[child].nextSibling) {
        bytes.allocated -= entries[child].allocatedSize;
        bytes.apparent -= ldirstat::apparentContribution(entries[child]);
        if (entries[child].isDir()) recordOwnBytes(entries, child, own);
    }
    own[dirRef.value] = bytes;
}

// Checks every directory below dirRef: totals == own + sum of children, counts, child count and
// children sorted by allocatedSize.
void checkTreeInvariants(const ldirstat::DirEntryStore &entries,
                         ldirstat::EntryRef dirRef,
                         const std::map<uint32_t, OwnBytes> &own) {
    const ldirstat::DirEntry &dir = entries[dirRef];
    uint64_t allocated = own.at(dirRef.value).allocated;
    uint64_t apparent = own.at(dirRef.value).apparent;
    uint32_t files = 0;
    uint32_t dirs = 0;
    uint32_t children = 0;
    uint64_t previous = UINT64_MAX;
    for (ldirstat::EntryRef childRef = dir.firstChild; childRef.valid(); childRef = entries[childRef].nextSibling) {
        const ldirstat::DirEntry &child = entries[childRef];
        CHECK(child.parent == dirRef);
        CHECK(child.allocatedSize <= previous);
        previous = child.allocatedSize;
        allocated += child.allocatedSize;
        apparent += ldirstat::apparentContribution(child);
        ++children;
        if (child.isFile()) ++files;
        if (child.isDir()) {
            files += child.fileCount;
            dirs += child.dirCount + 1;
            checkTreeInvariants(entries, childRef, own);
        }
    }
    CHECK(dir.allocatedSize == allocated);
    CHECK(dir.apparentSize == apparent);
    CHECK(dir.fileCount == files);
    CHECK(dir.dirCount == dirs);
    CHECK(dir.childCount == children);
}

std::vector<std::string> readdirOrder(const fs::path &path) {
    std::vector<std::string> names;
    DIR *dir = ::opendir(path.c_str());
    REQUIRE(dir != nullptr);
    while (const dirent *d = ::readdir(dir)) {
        const std::string_view name = d->d_name;
        if (name != "." && name != "..") names.emplace_back(name);
    }
    ::closedir(dir);
    return names;
}

struct ContinueScanFixture {
    TempDir tempDir;
    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner{entryStore, nameStore};
    ldirstat::EntryRef rootRef;
    ldirstat::EntryRef mountRef;

    ContinueScanFixture(int extraReusablePages = 0) {
        REQUIRE(fs::create_directory(mountPath()));

        auto entryCursor = entryStore.allocateAppendCursor();
        auto nameCursor = nameStore.allocateAppendCursor();

        rootRef = entryStore.add(entryCursor);
        auto &root = entryStore[rootRef];
        root.type = ldirstat::EntryType::Directory;
        root.name = nameStore.add(nameCursor, tempDir.path.string());

        mountRef = entryStore.add(entryCursor);
        auto &mount = entryStore[mountRef];
        mount.type = ldirstat::EntryType::MountPoint;
        mount.parent = rootRef;
        mount.name = nameStore.add(nameCursor, "mnt");

        root.firstChild = mountRef;
        root.childCount = 1;
        root.dirCount = 1;

        for (int i = 0; i < extraReusablePages; ++i) {
            auto extraEntryCursor = entryStore.allocateAppendCursor();
            auto extraNameCursor = nameStore.allocateAppendCursor();

            const ldirstat::EntryRef dummyRef = entryStore.add(extraEntryCursor);
            auto &dummy = entryStore[dummyRef];
            dummy.type = ldirstat::EntryType::Other;
            dummy.name = nameStore.add(extraNameCursor, "seed" + std::to_string(i));
        }
    }

    fs::path mountPath() const { return tempDir.path / "mnt"; }
};

TEST_CASE("scanner reuses the root append pages for fresh scans") {
    TempDir tempDir;
    writeFile(tempDir.path / "alpha.txt", "alpha");
    writeFile(tempDir.path / "beta.txt", "beta");

    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);

    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 1);
    REQUIRE(rootRef.valid());
    scanner.propagate(rootRef);
    scanner.sortBySize(1);

    CHECK(entryStore.pageCount() == 1);
    CHECK(nameStore.pageCount() == 1);

    const auto &root = entryStore[rootRef];
    REQUIRE(root.firstChild.valid());
    CHECK(root.firstChild.pageId() == rootRef.pageId());
    CHECK(entryStore[root.firstChild].name.pageId == entryStore[rootRef].name.pageId);
    CHECK(root.childCount == 2);
}

TEST_CASE("scan counts every inode's allocated bytes exactly once") {
    TempDir tempDir;
    buildSizeAccountingTree(tempDir.path);

    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);

    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 3);
    REQUIRE(rootRef.valid());
    scanner.propagate(rootRef);
    scanner.sortBySize(3);

    const auto &root = entryStore[rootRef];
    CHECK(root.allocatedSize == referenceAllocatedBytes(tempDir.path));
    CHECK(root.fileCount == 6);
    CHECK(root.dirCount == 3);

    const ldirstat::EntryRef subRef = findChild(entryStore, nameStore, rootRef, "sub");
    REQUIRE(subRef.valid());
    CHECK(entryStore[subRef].allocatedSize == referenceAllocatedBytes(tempDir.path / "sub"));

    const ldirstat::EntryRef deeperRef = findChild(entryStore, nameStore, subRef, "deeper");
    REQUIRE(deeperRef.valid());
    CHECK(entryStore[deeperRef].allocatedSize == referenceAllocatedBytes(tempDir.path / "sub" / "deeper"));

    const ldirstat::EntryRef emptyRef = findChild(entryStore, nameStore, rootRef, "empty");
    REQUIRE(emptyRef.valid());
    CHECK(entryStore[emptyRef].allocatedSize == referenceAllocatedBytes(tempDir.path / "empty"));

    const ldirstat::EntryRef sparseRef = findChild(entryStore, nameStore, deeperRef, "sparse.bin");
    REQUIRE(sparseRef.valid());
    CHECK(entryStore[sparseRef].apparentSize == static_cast<uint64_t>(kSparseFileSize));
    CHECK(entryStore[sparseRef].allocatedSize < entryStore[sparseRef].apparentSize);
}

// Every stat in "locked" fails, so this checks that failed entries add 0 bytes. It does not
// reproduce the old stale-accumulator bug, which needed a successful stat followed by a failed
// one in the same directory; permissions can't fail only some children of one directory.
TEST_CASE("entries whose stat fails add no allocated bytes") {
    if (::geteuid() == 0) return; // root ignores the missing search permission

    TempDir tempDir;
    writeFile(tempDir.path / "visible.bin", sizedContents(50000, 'v'));
    const fs::path lockedPath = tempDir.path / "locked";
    REQUIRE(fs::create_directory(lockedPath));
    writeFile(lockedPath / "hidden.bin", sizedContents(50000, 'h'));
    writeFile(lockedPath / "hidden2.bin", sizedContents(50000, 'h'));

    REQUIRE(fs::create_directory(lockedPath / "nested"));

    // Read permission allows listing names. Missing search permission blocks statx().
    struct PermissionGuard {
        fs::path path;
        ~PermissionGuard() { ::chmod(path.c_str(), 0755); }
    } guard{lockedPath};
    REQUIRE(::chmod(lockedPath.c_str(), 0444) == 0);

    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);

    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 2);
    REQUIRE(rootRef.valid());
    scanner.propagate(rootRef);

    const ldirstat::EntryRef lockedRef = findChild(entryStore, nameStore, rootRef, "locked");
    REQUIRE(lockedRef.valid());
    CHECK(entryStore[lockedRef].childCount == 3);
    CHECK(entryStore[lockedRef].hasIncompleteTotal());
    CHECK_FALSE(entryStore[lockedRef].hasDirectProblem());
    CHECK(entryStore[rootRef].hasIncompleteTotal());
    REQUIRE(scanner.problems().refs.size() == 3);
    for (const auto ref : scanner.problems().refs) {
        CHECK(entryStore[ref].scanProblem() == ldirstat::ScanProblem::StatFailed);
        CHECK((entryStore[ref].flags & ldirstat::DirEntry::kIncompleteSubtreeFlag) == 0);
        CHECK(entryStore[ref].scanErrno == EACCES);
        CHECK(entryStore[ref].childCount == 0);
    }
    CHECK(entryStore[lockedRef].allocatedSize == referenceAllocatedBytes(lockedPath));
    CHECK(entryStore[rootRef].allocatedSize == referenceAllocatedBytes(tempDir.path));
}

TEST_CASE("scan fails for a root that can't be listed and succeeds for an empty directory") {
    TempDir tempDir;
    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);

    const fs::path emptyPath = tempDir.path / "empty";
    REQUIRE(fs::create_directory(emptyPath));
    const ldirstat::EntryRef emptyRef = scanner.scan(emptyPath.string(), 2);
    REQUIRE(emptyRef.valid());
    CHECK(entryStore[emptyRef].childCount == 0);
    CHECK(scanner.startedAt() != 0);

    const fs::path filePath = tempDir.path / "file.txt";
    writeFile(filePath, "not a directory");
    CHECK_FALSE(scanner.scan(filePath.string(), 2).valid());
    CHECK(scanner.rootError() == ENOTDIR);
    CHECK(scanner.startedAt() == 0);
    CHECK(scanner.devices().empty());
    CHECK_FALSE(scanner.scan((tempDir.path / "missing").string(), 2).valid());
    CHECK(scanner.rootError() == ENOENT);

    if (::geteuid() == 0) return; // root can open any directory

    const fs::path lockedPath = tempDir.path / "locked";
    REQUIRE(fs::create_directory(lockedPath));
    writeFile(lockedPath / "hidden.bin", "hidden");
    struct PermissionGuard {
        fs::path path;
        ~PermissionGuard() { ::chmod(path.c_str(), 0755); }
    } guard{lockedPath};
    REQUIRE(::chmod(lockedPath.c_str(), 0000) == 0);

    CHECK_FALSE(scanner.scan(lockedPath.string(), 2).valid());
    CHECK(scanner.rootError() == EACCES);
    CHECK_FALSE(scanner.truncated());
    CHECK_FALSE(scanner.stopped());
}

TEST_CASE("sortBySize sorts all current-pass directories across evenly split worker slices") {
    TempDir tempDir;
    constexpr int dirCount = 25;
    constexpr int filesPerDir = 3;

    for (int i = 0; i < dirCount; ++i) {
        const fs::path dirPath = tempDir.path / ("dir-" + std::to_string(i));
        REQUIRE(fs::create_directory(dirPath));

        writeFile(dirPath / "tiny.bin", sizedContents(static_cast<size_t>(i + 1), 'a'));
        writeFile(dirPath / "huge.bin", sizedContents(static_cast<size_t>(200 + i), 'b'));
        writeFile(dirPath / "mid.bin", sizedContents(static_cast<size_t>(100 + i), 'c'));
    }

    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);

    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 4);
    REQUIRE(rootRef.valid());
    scanner.propagate(rootRef);
    scanner.sortBySize(4);

    const std::vector<ldirstat::EntryRef> rootChildren = childRefs(entryStore, rootRef);
    REQUIRE(rootChildren.size() == dirCount);
    checkChildrenSortedBySize(entryStore, rootRef);

    for (ldirstat::EntryRef dirRef : rootChildren) {
        CHECK(entryStore[dirRef].isDir());
        REQUIRE(entryStore[dirRef].childCount == filesPerDir);
        checkChildrenSortedBySize(entryStore, dirRef);
    }
}

TEST_CASE("a missing continuation root fails and leaves the original mount point intact") {
    ContinueScanFixture tree;
    fs::rename(tree.mountPath(), tree.tempDir.path / "moved");
    CHECK_FALSE(tree.scanner.continueScan(tree.mountRef, 1));
    CHECK(tree.scanner.rootError() == ENOENT);
    tree.scanner.revertContinueScan(tree.mountRef);
    CHECK(tree.entryStore[tree.mountRef].isMountPoint());
    CHECK_FALSE(tree.entryStore[tree.rootRef].hasIncompleteTotal());
    CHECK(tree.scanner.problems().refs.empty());
}

TEST_CASE("continueScan seeds workers from existing reusable pages") {
    ContinueScanFixture fixture(2);
    writeFile(fixture.mountPath() / "alpha.txt", "alpha");
    writeFile(fixture.mountPath() / "beta.txt", "beta");
    REQUIRE(fs::create_directory(fixture.mountPath() / "nested"));
    writeFile(fixture.mountPath() / "nested" / "gamma.txt", "gamma");

    const uint32_t entryPagesBefore = fixture.entryStore.pageCount();
    const uint32_t namePagesBefore = fixture.nameStore.pageCount();

    REQUIRE(fixture.scanner.continueScan(fixture.mountRef, 3));

    CHECK(fixture.entryStore.pageCount() == entryPagesBefore);
    CHECK(fixture.nameStore.pageCount() == namePagesBefore);
}

TEST_CASE("continueScan matches a fresh scan for subtree results") {
    ContinueScanFixture fixture(2);
    writeFile(fixture.mountPath() / "alpha.txt", "alpha");
    writeFile(fixture.mountPath() / "beta.txt", "beta-beta");
    REQUIRE(fs::create_directory(fixture.mountPath() / "nested"));
    writeFile(fixture.mountPath() / "nested" / "gamma.txt", "gamma-gamma-gamma");

    REQUIRE(fixture.scanner.continueScan(fixture.mountRef, 3));

    ldirstat::DirEntryStore freshEntryStore;
    ldirstat::NameStore freshNameStore;
    ldirstat::Scanner freshScanner(freshEntryStore, freshNameStore);

    const ldirstat::EntryRef freshRoot = freshScanner.scan(fixture.mountPath().string(), 1);
    REQUIRE(freshRoot.valid());
    freshScanner.propagate(freshRoot);
    freshScanner.sortBySize(1);

    const auto &continuedRoot = fixture.entryStore[fixture.mountRef];
    const auto &freshRootEntry = freshEntryStore[freshRoot];

    CHECK(continuedRoot.allocatedSize == freshRootEntry.allocatedSize);
    CHECK(continuedRoot.apparentSize == freshRootEntry.apparentSize);
    CHECK(continuedRoot.fileCount == freshRootEntry.fileCount);
    CHECK(continuedRoot.dirCount == freshRootEntry.dirCount);
    CHECK(continuedRoot.childCount == freshRootEntry.childCount);
    CHECK(descendantSnapshot(fixture.entryStore, fixture.nameStore, fixture.mountRef)
          == descendantSnapshot(freshEntryStore, freshNameStore, freshRoot));
}

TEST_CASE("continueScan counts the continued subtree once and commit adds it to ancestors") {
    ContinueScanFixture fixture;
    buildSizeAccountingTree(fixture.mountPath());
    const uint64_t expected = referenceAllocatedBytes(fixture.mountPath());
    struct stat pair{};
    REQUIRE(::lstat((fixture.mountPath() / "pair-a.bin").c_str(), &pair) == 0);
    const auto checkPairInodes = [&] {
        const auto sub = findChild(fixture.entryStore, fixture.nameStore, fixture.mountRef, "sub");
        REQUIRE(sub.valid());
        const auto a = findChild(fixture.entryStore, fixture.nameStore, fixture.mountRef, "pair-a.bin");
        const auto b = findChild(fixture.entryStore, fixture.nameStore, sub, "pair-b.bin");
        REQUIRE(a.valid());
        REQUIRE(b.valid());
        CHECK(fixture.entryStore[a].inode() == pair.st_ino);
        CHECK(fixture.entryStore[b].inode() == pair.st_ino);
    };

    REQUIRE(fixture.scanner.continueScan(fixture.mountRef, 2));
    CHECK(fixture.entryStore[fixture.mountRef].allocatedSize == expected);
    checkPairInodes();

    fixture.scanner.revertContinueScan(fixture.mountRef);
    CHECK(fixture.entryStore[fixture.mountRef].allocatedSize == 0);
    CHECK(fixture.entryStore[fixture.rootRef].allocatedSize == 0);

    REQUIRE(fixture.scanner.continueScan(fixture.mountRef, 2));
    fixture.scanner.commitContinueScan(fixture.mountRef);
    checkPairInodes();
    CHECK(fixture.entryStore[fixture.mountRef].allocatedSize == expected);
    CHECK(fixture.entryStore[fixture.rootRef].allocatedSize == expected);
}

TEST_CASE("continueScan leaves ancestor order untouched until commitContinueScan resorts it") {
    ContinueScanFixture fixture;

    auto entryCursor = fixture.entryStore.allocateAppendCursor();
    auto nameCursor = fixture.nameStore.allocateAppendCursor();

    const ldirstat::EntryRef siblingRef = fixture.entryStore.add(entryCursor);
    auto &sibling = fixture.entryStore[siblingRef];
    sibling.type = ldirstat::EntryType::File;
    sibling.parent = fixture.rootRef;
    sibling.name = fixture.nameStore.add(nameCursor, "small.txt");
    sibling.allocatedSize = 1;

    auto &root = fixture.entryStore[fixture.rootRef];
    root.firstChild = siblingRef;
    root.childCount = 2;
    root.fileCount = 1;
    root.allocatedSize = 1;
    sibling.nextSibling = fixture.mountRef;

    writeFile(fixture.mountPath() / "large.bin", sizedContents(256, 'z'));

    REQUIRE(fixture.scanner.continueScan(fixture.mountRef, 3));

    CHECK(root.firstChild == siblingRef);
    CHECK(fixture.entryStore[siblingRef].nextSibling == fixture.mountRef);
    CHECK(root.allocatedSize == 1);

    fixture.scanner.commitContinueScan(fixture.mountRef);

    CHECK(root.firstChild == fixture.mountRef);
    CHECK(fixture.entryStore[fixture.mountRef].nextSibling == siblingRef);
    CHECK(root.allocatedSize > fixture.entryStore[siblingRef].allocatedSize);
}

TEST_CASE("scan stores apparent totals, mode, owner and unclamped hard links") {
    TempDir tempDir;
    buildSizeAccountingTree(tempDir.path);

    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);

    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 2);
    REQUIRE(rootRef.valid());
    scanner.propagate(rootRef);
    scanner.sortBySize(2);

    CHECK(entryStore[rootRef].apparentSize == referenceApparentBytes(tempDir.path));
    const ldirstat::EntryRef subRef = findChild(entryStore, nameStore, rootRef, "sub");
    REQUIRE(subRef.valid());
    CHECK(entryStore[subRef].apparentSize == referenceApparentBytes(tempDir.path / "sub"));

    const ldirstat::EntryRef pairRef = findChild(entryStore, nameStore, rootRef, "pair-a.bin");
    REQUIRE(pairRef.valid());
    const ldirstat::DirEntry &pair = entryStore[pairRef];
    struct stat st{};
    REQUIRE(::lstat((tempDir.path / "pair-a.bin").c_str(), &st) == 0);
    CHECK(pair.hardLinks == 2);
    CHECK(pair.apparentSize == 20000);
    CHECK(pair.allocatedSize == static_cast<uint64_t>(st.st_blocks) * 512 / 2);
    CHECK(pair.mode == static_cast<uint16_t>(st.st_mode));
    CHECK(pair.uid == st.st_uid);
    CHECK(pair.gid == st.st_gid);

    struct stat rootSt{};
    REQUIRE(::stat(tempDir.path.c_str(), &rootSt) == 0);
    CHECK(S_ISDIR(entryStore[rootRef].mode));
    CHECK(entryStore[rootRef].uid == rootSt.st_uid);

    std::map<uint32_t, OwnBytes> own;
    recordOwnBytes(entryStore, rootRef, own);
    CHECK(own.at(rootRef.value).allocated == static_cast<uint64_t>(rootSt.st_blocks) * 512);
    CHECK(own.at(rootRef.value).apparent == static_cast<uint64_t>(rootSt.st_size));
    checkTreeInvariants(entryStore, rootRef, own);
}

TEST_CASE("scan stores each regular file's inode number, shared by its hard links") {
    TempDir tempDir;
    buildSizeAccountingTree(tempDir.path);

    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);
    CHECK(scanner.startedAt() == 0);
    const auto before = static_cast<int64_t>(::time(nullptr));
    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 2);
    REQUIRE(rootRef.valid());
    scanner.propagate(rootRef);
    scanner.sortBySize(2);

    // time() can lag the precise clock by a tick, so allow one second at the end.
    CHECK(scanner.startedAt() >= before);
    CHECK(scanner.startedAt() <= static_cast<int64_t>(::time(nullptr)) + 1);

    const ldirstat::EntryRef subRef = findChild(entryStore, nameStore, rootRef, "sub");
    REQUIRE(subRef.valid());
    const ldirstat::EntryRef pairA = findChild(entryStore, nameStore, rootRef, "pair-a.bin");
    const ldirstat::EntryRef pairB = findChild(entryStore, nameStore, subRef, "pair-b.bin");
    const ldirstat::EntryRef medium = findChild(entryStore, nameStore, subRef, "medium.bin");
    REQUIRE(pairA.valid());
    REQUIRE(pairB.valid());
    REQUIRE(medium.valid());

    struct stat st{};
    REQUIRE(::lstat((tempDir.path / "pair-a.bin").c_str(), &st) == 0);
    CHECK(entryStore[pairA].inode() == st.st_ino);
    CHECK(entryStore[pairB].inode() == st.st_ino);
    REQUIRE(::lstat((tempDir.path / "sub" / "medium.bin").c_str(), &st) == 0);
    CHECK(entryStore[medium].inode() == st.st_ino);

    const ldirstat::EntryRef link = findChild(entryStore, nameStore, subRef, "link");
    REQUIRE(link.valid());
    CHECK_FALSE(entryStore[link].firstChild.valid());
    CHECK(entryStore[link].childCount == 0);
}

TEST_CASE("both stat paths report the inode number") {
    TempDir tempDir;
    writeFile(tempDir.path / "file", "x");
    struct stat st{};
    REQUIRE(::lstat((tempDir.path / "file").c_str(), &st) == 0);
    const int dirFd = ::open(tempDir.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    REQUIRE(dirFd >= 0);
    // The scanner falls back to fstatat() where statx() is blocked.
    ldirstat::scanio::EntryStat fallback;
    CHECK(ldirstat::scanio::statEntry(dirFd, "file", fallback, true) == 0);
    CHECK(fallback.ino == st.st_ino);
    ldirstat::scanio::EntryStat primary;
    if (ldirstat::scanio::statEntry(dirFd, "file", primary, false) == 0) CHECK(primary.ino == st.st_ino);
    CHECK(::close(dirFd) == 0);
}

TEST_CASE("remove() of a hard-linked file, a symlink and a directory keeps every invariant") {
    TempDir tempDir;
    buildSizeAccountingTree(tempDir.path);

    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);

    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 2);
    REQUIRE(rootRef.valid());
    scanner.propagate(rootRef);
    scanner.sortBySize(2);

    std::map<uint32_t, OwnBytes> own;
    recordOwnBytes(entryStore, rootRef, own);
    const ldirstat::DirEntry &root = entryStore[rootRef];

    const ldirstat::EntryRef subRef = findChild(entryStore, nameStore, rootRef, "sub");
    const ldirstat::EntryRef pairRef = findChild(entryStore, nameStore, subRef, "pair-b.bin");
    const ldirstat::EntryRef linkRef = findChild(entryStore, nameStore, subRef, "link");
    REQUIRE(pairRef.valid());
    REQUIRE(linkRef.valid());

    const uint64_t allocatedBefore = root.allocatedSize;
    const uint64_t apparentBefore = root.apparentSize;
    const uint32_t filesBefore = root.fileCount;
    const ldirstat::DirEntry pair = entryStore[pairRef];
    entryStore.remove(pairRef);
    CHECK(root.allocatedSize == allocatedBefore - pair.allocatedSize);
    CHECK(root.apparentSize == apparentBefore - pair.apparentSize / 2);
    CHECK(root.fileCount == filesBefore - 1);
    checkTreeInvariants(entryStore, rootRef, own);

    // Symlinks were never counted as files.
    entryStore.remove(linkRef);
    CHECK(root.fileCount == filesBefore - 1);
    checkTreeInvariants(entryStore, rootRef, own);

    // "sub" still holds a hard-linked file's share in deeper levels and the rest of its subtree.
    const ldirstat::DirEntry sub = entryStore[subRef];
    const uint32_t dirsBefore = root.dirCount;
    const uint64_t allocatedBeforeSub = root.allocatedSize;
    const uint64_t apparentBeforeSub = root.apparentSize;
    entryStore.remove(subRef);
    CHECK(root.allocatedSize == allocatedBeforeSub - sub.allocatedSize);
    CHECK(root.apparentSize == apparentBeforeSub - sub.apparentSize);
    CHECK(root.fileCount == filesBefore - 1 - sub.fileCount);
    CHECK(root.dirCount == dirsBefore - sub.dirCount - 1);
    checkTreeInvariants(entryStore, rootRef, own);

    // The hard link left in the root still counts its scan-time share.
    const ldirstat::EntryRef pairARef = findChild(entryStore, nameStore, rootRef, "pair-a.bin");
    REQUIRE(pairARef.valid());
    CHECK(entryStore[pairARef].allocatedSize == pair.allocatedSize);
}

TEST_CASE("remove() moves a shrunk ancestor past larger siblings, ahead of equal ones") {
    ldirstat::DirEntryStore entryStore;
    auto cursor = entryStore.allocateAppendCursor();
    const auto add = [&](ldirstat::EntryType type, uint64_t size, ldirstat::EntryRef parent) {
        const ldirstat::EntryRef ref = entryStore.add(cursor);
        auto &entry = entryStore[ref];
        entry.type = type;
        entry.allocatedSize = size;
        entry.apparentSize = size;
        entry.parent = parent;
        if (type == ldirstat::EntryType::File) entry.hardLinks = 1;
        return ref;
    };
    const ldirstat::EntryRef root = add(ldirstat::EntryType::Directory, 0, ldirstat::kNoEntry);
    const ldirstat::EntryRef dir = add(ldirstat::EntryType::Directory, 100, root);
    const ldirstat::EntryRef big = add(ldirstat::EntryType::File, 100, dir);
    const ldirstat::EntryRef b = add(ldirstat::EntryType::File, 60, root);
    const ldirstat::EntryRef c = add(ldirstat::EntryType::File, 0, root);

    auto &rootEntry = entryStore[root];
    rootEntry.firstChild = dir;
    rootEntry.childCount = 3;
    rootEntry.allocatedSize = 160;
    rootEntry.apparentSize = 160;
    rootEntry.fileCount = 3;
    rootEntry.dirCount = 1;
    entryStore[dir].nextSibling = b;
    entryStore[b].nextSibling = c;
    entryStore[dir].firstChild = big;
    entryStore[dir].childCount = 1;
    entryStore[dir].fileCount = 1;

    entryStore.remove(big);

    CHECK(entryStore[dir].allocatedSize == 0);
    CHECK(rootEntry.allocatedSize == 60);
    CHECK(rootEntry.childCount == 3);
    CHECK(childRefs(entryStore, root) == std::vector<ldirstat::EntryRef>{b, dir, c});
}

TEST_CASE("revertContinueScan restores ancestor totals exactly and commit adds both sizes") {
    ContinueScanFixture fixture;
    buildSizeAccountingTree(fixture.mountPath());

    auto &root = fixture.entryStore[fixture.rootRef];
    root.allocatedSize = 4096;
    root.apparentSize = 123;

    REQUIRE(fixture.scanner.continueScan(fixture.mountRef, 3));
    const ldirstat::DirEntry continued = fixture.entryStore[fixture.mountRef];
    CHECK(continued.allocatedSize == referenceAllocatedBytes(fixture.mountPath()));
    CHECK(continued.apparentSize == referenceApparentBytes(fixture.mountPath()));
    CHECK(root.allocatedSize == 4096);
    CHECK(root.apparentSize == 123);

    fixture.scanner.revertContinueScan(fixture.mountRef);
    CHECK(root.allocatedSize == 4096);
    CHECK(root.apparentSize == 123);
    CHECK(root.fileCount == 0);
    CHECK(root.dirCount == 1);
    CHECK(fixture.entryStore[fixture.mountRef].allocatedSize == 0);
    CHECK(fixture.entryStore[fixture.mountRef].apparentSize == 0);
    CHECK(fixture.entryStore[fixture.mountRef].isMountPoint());

    REQUIRE(fixture.scanner.continueScan(fixture.mountRef, 3));
    fixture.scanner.commitContinueScan(fixture.mountRef);
    CHECK(fixture.entryStore[fixture.mountRef].isMountBoundary());
    CHECK_FALSE(fixture.entryStore[fixture.mountRef].isMountPoint());
    CHECK(root.allocatedSize == 4096 + continued.allocatedSize);
    CHECK(root.apparentSize == 123 + continued.apparentSize);
    CHECK(root.fileCount == continued.fileCount);
    CHECK(root.dirCount == 1 + continued.dirCount);
}

TEST_CASE("sortBySize keeps directory order for equal sizes") {
    TempDir tempDir;
    // 12 children use the insertion sort, 41 children use std::stable_sort.
    for (const int count : {11, 40}) {
        const fs::path dir = tempDir.path / ("d" + std::to_string(count));
        REQUIRE(fs::create_directory(dir));
        for (int i = 0; i < count; ++i)
            writeFile(dir / ("same-" + std::to_string(i)), "x");
        writeFile(dir / "big.bin", sizedContents(100000, 'b'));
    }

    ldirstat::DirEntryStore entryStore;
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);
    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 1);
    REQUIRE(rootRef.valid());
    scanner.propagate(rootRef);
    scanner.sortBySize(1);

    for (const int count : {11, 40}) {
        const fs::path dir = tempDir.path / ("d" + std::to_string(count));
        const ldirstat::EntryRef dirRef = findChild(entryStore, nameStore, rootRef, dir.filename().string());
        REQUIRE(dirRef.valid());

        std::vector<std::string> expected;
        for (const std::string &name : readdirOrder(dir))
            if (name != "big.bin") expected.push_back(name);

        std::vector<std::string> actual;
        const std::vector<ldirstat::EntryRef> children = childRefs(entryStore, dirRef);
        REQUIRE(children.size() == static_cast<size_t>(count + 1));
        CHECK(nameStore.get(entryStore[children.front()].name) == "big.bin");
        for (size_t i = 1; i < children.size(); ++i)
            actual.emplace_back(nameStore.get(entryStore[children[i]].name));
        CHECK(actual == expected);
    }
}

TEST_CASE("commitContinueScan re-sorts ancestors stably") {
    ContinueScanFixture fixture;
    auto entryCursor = fixture.entryStore.allocateAppendCursor();
    auto nameCursor = fixture.nameStore.allocateAppendCursor();
    const auto addFile = [&](const char *name) {
        const ldirstat::EntryRef ref = fixture.entryStore.add(entryCursor);
        auto &file = fixture.entryStore[ref];
        file.type = ldirstat::EntryType::File;
        file.parent = fixture.rootRef;
        file.name = fixture.nameStore.add(nameCursor, name);
        file.allocatedSize = 4096;
        file.hardLinks = 1;
        return ref;
    };
    const ldirstat::EntryRef second = addFile("second");
    const ldirstat::EntryRef first = addFile("first");

    // Order: second, mount, first. After the commit the mount is largest; equal files keep order.
    auto &root = fixture.entryStore[fixture.rootRef];
    root.firstChild = second;
    fixture.entryStore[second].nextSibling = fixture.mountRef;
    fixture.entryStore[fixture.mountRef].nextSibling = first;
    root.childCount = 3;
    root.fileCount = 2;
    root.allocatedSize = 8192;

    writeFile(fixture.mountPath() / "large.bin", sizedContents(100000, 'z'));
    REQUIRE(fixture.scanner.continueScan(fixture.mountRef, 2));
    fixture.scanner.commitContinueScan(fixture.mountRef);

    CHECK(childRefs(fixture.entryStore, fixture.rootRef) == std::vector<ldirstat::EntryRef>{fixture.mountRef, second, first});
}

// Run in a -DLDIRSTAT_SANITIZE=thread build to exercise the concurrent entry-store
// paths: entry lookup during scans, page allocation and publishing.
TEST_CASE("multi-threaded scans of a wide tree match the filesystem") {
    TempDir tempDir;
    for (int a = 0; a < 12; ++a) {
        const fs::path dirA = tempDir.path / ("a" + std::to_string(a));
        REQUIRE(fs::create_directory(dirA));
        for (int b = 0; b < 12; ++b) {
            const fs::path dirB = dirA / ("b" + std::to_string(b));
            REQUIRE(fs::create_directory(dirB));
            for (int f = 0; f < 6; ++f)
                writeFile(dirB / ("f" + std::to_string(f)), sizedContents(static_cast<size_t>(100 * (a + b + f) + 1), 'q'));
        }
    }
    REQUIRE(::link((tempDir.path / "a0" / "b0" / "f0").c_str(), (tempDir.path / "a1" / "f0-link").c_str()) == 0);

    for (int round = 0; round < 3; ++round) {
        ldirstat::DirEntryStore entryStore;
        ldirstat::NameStore nameStore;
        ldirstat::Scanner scanner(entryStore, nameStore);
        const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 8);
        REQUIRE(rootRef.valid());
        CHECK_FALSE(scanner.truncated());
        scanner.propagate(rootRef);
        scanner.sortBySize(8);

        const ldirstat::DirEntry &root = entryStore[rootRef];
        CHECK(root.allocatedSize == referenceAllocatedBytes(tempDir.path));
        CHECK(root.apparentSize == referenceApparentBytes(tempDir.path));
        CHECK(root.fileCount == 12 * 12 * 6 + 1);
        CHECK(root.dirCount == 12 + 12 * 12);

        std::map<uint32_t, OwnBytes> own;
        recordOwnBytes(entryStore, rootRef, own);
        checkTreeInvariants(entryStore, rootRef, own);
    }
}

TEST_CASE("a scan that runs out of entry pages is reported truncated with consistent totals") {
    TempDir tempDir;
    const fs::path dir = tempDir.path / "many";
    REQUIRE(fs::create_directory(dir));
    const uint32_t fileCount = ldirstat::DirEntryStore::kEntriesPerPage + 16;
    for (uint32_t i = 0; i < fileCount; ++i) {
        const int fd = ::open((dir / std::to_string(i)).c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        REQUIRE(fd >= 0);
        ::close(fd);
    }

    // The two directories use two slots, leaving room for 32,766 files.
    ldirstat::DirEntryStore entryStore(1);
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);
    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 1);
    REQUIRE(rootRef.valid());
    CHECK(scanner.truncated());
    CHECK_FALSE(scanner.stopped());
    scanner.propagate(rootRef);
    scanner.sortBySize(1);

    const ldirstat::EntryRef manyRef = findChild(entryStore, nameStore, rootRef, "many");
    REQUIRE(manyRef.valid());
    CHECK(entryStore.pageCount() == 1);
    CHECK(entryStore[manyRef].scanProblem() == ldirstat::ScanProblem::Truncated);
    CHECK((entryStore[manyRef].flags & ldirstat::DirEntry::kIncompleteSubtreeFlag) == 0);
    CHECK(entryStore[rootRef].flags == ldirstat::DirEntry::kIncompleteSubtreeFlag);
    CHECK(scanner.problems().refs == std::vector{manyRef});
    CHECK(entryStore[manyRef].childCount == ldirstat::DirEntryStore::kEntriesPerPage - 2);
    CHECK(entryStore[rootRef].fileCount == ldirstat::DirEntryStore::kEntriesPerPage - 2);

    std::map<uint32_t, OwnBytes> own;
    recordOwnBytes(entryStore, rootRef, own);
    checkTreeInvariants(entryStore, rootRef, own);

    // The next scan starts clean.
    entryStore.clear();
    nameStore.clear();
    TempDir small;
    writeFile(small.path / "only", "only");
    const ldirstat::EntryRef smallRoot = scanner.scan(small.path.string(), 1);
    REQUIRE(smallRoot.valid());
    CHECK(scanner.problems().refs.empty());
    CHECK_FALSE(scanner.truncated());
}

TEST_CASE("workers without an entry page do not truncate a scan that fits the pages it has") {
    TempDir tempDir;
    for (int d = 0; d < 32; ++d) {
        const fs::path dir = tempDir.path / ("d" + std::to_string(d));
        REQUIRE(fs::create_directory(dir));
        writeFile(dir / "f", "f");
    }

    ldirstat::DirEntryStore entryStore(1);
    ldirstat::NameStore nameStore;
    ldirstat::Scanner scanner(entryStore, nameStore);
    const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 8);
    REQUIRE(rootRef.valid());
    CHECK_FALSE(scanner.truncated());
    scanner.propagate(rootRef);
    CHECK(entryStore[rootRef].fileCount == 32);
    CHECK(entryStore[rootRef].dirCount == 32);
}

TEST_CASE("continued scan errors stay local until commit and vanish on rollback or removal") {
    if (::geteuid() == 0) return;
    ContinueScanFixture tree;
    auto &mount = tree.entryStore[tree.mountRef];
    auto &root = tree.entryStore[tree.rootRef];
    mount.setCacheSubtree(true);
    const auto locked = tree.mountPath() / "private";
    REQUIRE(fs::create_directory(locked));
    REQUIRE(::chmod(locked.c_str(), 0000) == 0);
    for (bool commit : {false, true}) {
        REQUIRE(tree.scanner.continueScan(tree.mountRef, 2));
        CHECK(mount.hasIncompleteTotal());
        CHECK_FALSE(root.hasIncompleteTotal());
        CHECK(tree.scanner.problems().refs.empty());
        if (!commit) {
            tree.scanner.revertContinueScan(tree.mountRef);
            CHECK(mount.isMountPoint());
            CHECK(mount.inCacheSubtree());
            CHECK_FALSE(mount.hasIncompleteTotal());
        } else {
            tree.scanner.commitContinueScan(tree.mountRef);
            CHECK(root.hasIncompleteTotal());
            REQUIRE(tree.scanner.problems().refs.size() == 1);
            CHECK(tree.entryStore[mount.firstChild].scanErrno == EACCES);
            tree.entryStore.remove(tree.mountRef);
            tree.scanner.pruneProblems(tree.rootRef);
            CHECK(root.dirCount == 0);
            CHECK_FALSE(root.hasIncompleteTotal());
            CHECK(tree.scanner.problems().refs.empty());
        }
    }
    CHECK(::chmod(locked.c_str(), 0755) == 0);
}

TEST_CASE("deep directory chains past depth 256 are scanned without vanishing") {
    for (const uint32_t depth : {255u, 256u, 257u}) {
        CAPTURE(depth);
        TempDir tempDir;
        fs::path cur = tempDir.path;
        for (uint32_t i = 0; i < depth; ++i) {
            cur /= "d";
            REQUIRE(fs::create_directory(cur));
        }
        writeFile(cur / "leaf.txt", "deep-leaf");

        ldirstat::DirEntryStore entryStore;
        ldirstat::NameStore nameStore;
        ldirstat::Scanner scanner(entryStore, nameStore);
        const ldirstat::EntryRef rootRef = scanner.scan(tempDir.path.string(), 2);
        REQUIRE(rootRef.valid());
        scanner.propagate(rootRef);

        const auto &root = entryStore[rootRef];
        CHECK(root.dirCount == depth);
        CHECK(root.fileCount == 1);
        CHECK(root.allocatedSize == referenceAllocatedBytes(tempDir.path));
        CHECK(root.apparentSize == referenceApparentBytes(tempDir.path));
        CHECK_FALSE(root.hasIncompleteTotal());
        CHECK(scanner.problems().refs.empty());
    }
}

} // namespace
