#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include "scanio.h"
#include "scanner.h"

#include <barrier>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
using namespace ldirstat;

// Each worker holds one directory open at a time. Return real descriptors
// so Scanner owns and closes them just as it does in production.
thread_local std::string directory;
thread_local int batch;
int fail(int error) {
    errno = error;
    return -1;
}

struct Fixture {
    DirEntryStore entries{2};
    NameStore names;
    Scanner scanner{entries, names};
    struct stat rootStat{};
    std::function<int(std::string_view)> open;
    std::function<int(std::string_view, bool)> lookup;
    std::function<mode_t(std::string_view)> mode;
    std::function<long(char *)> read;
    std::function<int(struct stat &)> statOpened;
    dev_t childDevice = 0;

    Fixture();
    ~Fixture();
    EntryRef scan(int workers = 1) {
        const auto root = scanner.scan("/tmp", workers);
        REQUIRE(root.valid());
        return root;
    }
    EntryRef run(int workers = 1) {
        const auto root = scan(workers);
        if (!scanner.stopped()) scanner.propagate(root);
        return root;
    }
};

Fixture *fixture;
Fixture::Fixture() {
    REQUIRE(::stat("/tmp", &rootStat) == 0);
    childDevice = rootStat.st_dev;
    fixture = this;
}
Fixture::~Fixture() {
    fixture = nullptr;
}

long item(char *buffer, const char *name, uint8_t type = DT_REG) {
    REQUIRE(std::strlen(name) + offsetof(scanio::linux_dirent64, d_name) < 48);
    auto *record = reinterpret_cast<scanio::linux_dirent64 *>(buffer);
    record->d_type = type;
    record->d_reclen = 48;
    std::memcpy(record->d_name, name, std::strlen(name) + 1);
    return record->d_reclen;
}
} // namespace

// These definitions shadow src/core/scanio.cpp from libldirstat_core.a at link time
// so Scanner tests can inject syscall failures without virtual dispatch.
namespace ldirstat::scanio {
int openDirectory(const char *path) {
    directory = path;
    batch = 0;
    if (fixture->open && fixture->open(path) < 0) return -1;
    return ::open("/tmp", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
}

int statDirectory(int fd, struct stat &out) {
    if (::fstat(fd, &out) < 0) return -1;
    return fixture->statOpened ? fixture->statOpened(out) : 0;
}

long readDirectory(int, char *buffer, size_t) {
    ++batch;
    return fixture->read ? fixture->read(buffer) : 0;
}

int statEntry(int, const char *name, EntryStat &out, bool fallback) {
    if (fixture->lookup && fixture->lookup(name, fallback) < 0) return -1;
    out.dev = fixture->childDevice;
    if (fixture->mode) out.mode = fixture->mode(name);
    out.blocks = 1;
    out.size = 9;
    return 0;
}
} // namespace ldirstat::scanio

namespace {
TEST_CASE("failed metadata and reads have distinct local and inherited states") {
    Fixture f;
    f.read = [](char *b) -> long {
        if (batch > 1) return fail(EIO);
        auto n = item(b, "nested", DT_DIR);
        n += item(b + n, "unknown", DT_UNKNOWN);
        return n + item(b + n, "good");
    };
    f.lookup = [](std::string_view name, bool) {
        return name == "good" ? 0 : fail(EACCES);
    };
    const auto root = f.run();
    auto &dir = f.entries[root];
    CHECK(dir.scanProblem() == ScanProblem::ReadFailed);
    CHECK((dir.flags & DirEntry::kIncompleteSubtreeFlag) != 0);
    CHECK(dir.scanErrno == EIO);
    CHECK(dir.allocatedSize == f.rootStat.st_blocks * 512 + 512);
    REQUIRE(f.scanner.problems().refs.size() == 3);
    const auto first = dir.firstChild;
    REQUIRE(first.valid());
    CHECK(f.entries[first].isDir());
    CHECK(f.entries[first].scanProblem() == ScanProblem::StatFailed);
    CHECK((f.entries[first].flags & DirEntry::kIncompleteSubtreeFlag) == 0);
    CHECK(f.entries[first].hasIncompleteTotal());
    const auto second = f.entries[first].nextSibling;
    REQUIRE(second.valid());
    CHECK(f.entries[second].type == EntryType::Other);
    for (auto ref : {first, second}) {
        f.entries.remove(ref);
        f.scanner.pruneProblems(root);
        CHECK(dir.hasIncompleteTotal());
        CHECK(dir.scanErrno == EIO);
    }
    CHECK(dir.scanProblem() == ScanProblem::ReadFailed);
    CHECK((dir.flags & DirEntry::kIncompleteSubtreeFlag) == 0);
    CHECK(f.scanner.problems().refs == std::vector{root});
}

TEST_CASE("an entry replaced after the directory was listed gets the type of its mode") {
    Fixture f;
    f.read = [](char *b) -> long {
        if (batch > 1) return 0;
        if (directory == "/tmp/newdir") return item(b, "inside");
        if (directory != "/tmp") return fail(EIO);
        auto n = item(b, "newdir", DT_REG);
        n += item(b + n, "newfile", DT_DIR);
        n += item(b + n, "newlink", DT_REG);
        n += item(b + n, "newfifo", DT_LNK);
        n += item(b + n, "failed", DT_LNK);
        return n + item(b + n, "nohint", DT_UNKNOWN);
    };
    f.lookup = [](std::string_view name, bool) {
        return name == "failed" ? fail(EACCES) : 0;
    };
    f.mode = [](std::string_view name) -> mode_t {
        if (name == "newdir") return S_IFDIR | 0755;
        if (name == "newlink") return S_IFLNK | 0777;
        if (name == "newfifo") return S_IFIFO | 0600;
        return S_IFREG | 0644;
    };
    const auto root = f.run();
    std::vector<std::pair<std::string_view, EntryType>> children;
    for (EntryRef ref = f.entries[root].firstChild; ref.valid(); ref = f.entries[ref].nextSibling)
        children.emplace_back(f.names.get(f.entries[ref].name), f.entries[ref].type);
    CHECK(children
          == std::vector<std::pair<std::string_view, EntryType>>{{"newdir", EntryType::Directory},
                                                                 {"newfile", EntryType::File},
                                                                 {"newlink", EntryType::Symlink},
                                                                 {"newfifo", EntryType::Other},
                                                                 {"failed", EntryType::Symlink},
                                                                 {"nohint", EntryType::File}});
    CHECK(f.entries[root].dirCount == 1);
    CHECK(f.entries[root].fileCount == 3); // with the file inside the new directory
    CHECK(f.scanner.problems().refs.size() == 1);
}

TEST_CASE("a failed file alone marks its ancestors until removed") {
    Fixture f;
    f.read = [](char *b) -> long {
        if (batch > 1) return 0;
        if (directory == "/tmp/sub") return item(b, "failed");
        if (directory != "/tmp") return 0;
        const auto n = item(b, "sub", DT_DIR);
        return n + item(b + n, "clean", DT_DIR);
    };
    f.lookup = [](std::string_view name, bool) {
        return name == "failed" ? fail(EACCES) : 0;
    };
    const auto root = f.run();
    const auto sub = f.entries[root].firstChild;
    REQUIRE(sub.valid());
    const auto file = f.entries[sub].firstChild;
    REQUIRE(file.valid());
    REQUIRE(f.entries[sub].nextSibling.valid());
    CHECK_FALSE(f.entries[f.entries[sub].nextSibling].hasIncompleteTotal());
    CHECK(f.entries[sub].flags == DirEntry::kIncompleteSubtreeFlag);
    CHECK(f.entries[root].flags == DirEntry::kIncompleteSubtreeFlag);
    CHECK(f.scanner.problems().refs == std::vector{file});
    f.entries[sub].setCacheSubtree(true);
    CHECK(f.entries[sub].hasIncompleteTotal());
    f.entries.remove(file);
    f.scanner.pruneProblems(root);
    CHECK(f.entries[sub].flags == DirEntry::kCacheSubtreeFlag);
    CHECK_FALSE(f.entries[root].hasIncompleteTotal());
    CHECK(f.scanner.problems().refs.empty());
}

TEST_CASE("problems of a loaded tree replace those of the last scan until the next one") {
    Fixture f;
    f.read = [](char *b) {
        return batch > 1 ? 0L : item(b, "unknown");
    };
    f.lookup = [](std::string_view, bool) {
        return fail(EIO);
    };
    const ScanProblems &shown = f.scanner.problems();
    f.run();
    REQUIRE(shown.refs.size() == 1);
    REQUIRE(f.scanner.devices().size() == 1);
    REQUIRE(f.scanner.startedAt() != 0);

    DirEntryStore entries;
    auto cursor = entries.allocateAppendCursor();
    const EntryRef root = entries.add(cursor);
    const EntryRef child = entries.add(cursor);
    entries[root].type = EntryType::Directory;
    entries[root].firstChild = child;
    entries[root].childCount = 1;
    entries[child].parent = root;
    ScanProblems loaded;
    loaded.record(entries[child], child, ScanProblem::ImportedError);
    loaded.record(entries[root], root, ScanProblem::ReadFailed);

    f.entries.swap(entries);
    f.scanner.adoptProblems(std::move(loaded));
    CHECK(shown.refs == std::vector{child, root});
    // These described the last scan, so they must not be saved with the loaded tree.
    CHECK(f.scanner.devices().empty());
    CHECK(f.scanner.startedAt() == 0);

    f.scanner.clearResults();
    f.entries.clear();
    f.names.clear();
    CHECK(shown.refs.empty());
    f.scanner.adoptProblems({{root}});
    f.lookup = {};
    f.run();
    CHECK(shown.refs.empty());
}

TEST_CASE("vanished children leave no holes in the sibling chain or totals") {
    Fixture f;
    f.lookup = [](std::string_view name, bool) {
        return name == "gone" ? fail(ENOENT) : 0;
    };
    f.open = [](std::string_view path) {
        return path.ends_with("lost") ? fail(ENOENT) : 0;
    };
    f.read = [](char *b) -> long {
        if (batch > 1) return 0;
        if (directory != "/tmp") return item(b, "onlylost", DT_DIR);
        auto n = item(b, "gone");
        n += item(b + n, "firstlost", DT_DIR);
        n += item(b + n, "keep", DT_DIR);
        n += item(b + n, "middlelost", DT_DIR);
        n += item(b + n, "file");
        return n + item(b + n, "lastlost", DT_DIR);
    };
    auto root = f.run();
    const auto &dir = f.entries[root];
    CHECK(dir.childCount == 2);
    CHECK(dir.dirCount == 1);
    CHECK(dir.fileCount == 1);
    CHECK(dir.allocatedSize == f.rootStat.st_blocks * 512 + 1024);
    CHECK(dir.apparentSize == f.rootStat.st_size + 18);
    REQUIRE(dir.firstChild.valid());
    CHECK(f.names.get(f.entries[dir.firstChild].name) == "keep");
    auto &kept = f.entries[dir.firstChild];
    CHECK(kept.childCount == 0);
    CHECK_FALSE(kept.firstChild.valid());
    REQUIRE(kept.nextSibling.valid());
    CHECK_FALSE(f.entries[kept.nextSibling].nextSibling.valid());
    CHECK_FALSE(dir.hasIncompleteTotal());
    CHECK(f.scanner.problems().refs.empty());
}

TEST_CASE("a directory that automounts when opened becomes a mount point") {
    Fixture f;
    const dev_t mountedDevice = f.rootStat.st_dev + 1;
    f.statOpened = [&](struct stat &st) {
        if (directory.starts_with("/tmp/snap")) st.st_dev = mountedDevice;
        return 0;
    };
    f.read = [](char *b) -> long {
        if (batch > 1) return 0;
        if (directory == "/tmp") return item(b, "snap", DT_DIR);
        if (directory == "/tmp/snap") {
            const auto n = item(b, "nested", DT_DIR);
            return n + item(b + n, "top");
        }
        return item(b, "deep");
    };
    const auto root = f.run();
    const auto snap = f.entries[root].firstChild;
    REQUIRE(snap.valid());
    CHECK(f.entries[snap].isMountPoint());
    CHECK(f.entries[snap].allocatedSize == 0);
    CHECK(f.entries[snap].apparentSize == 0);
    CHECK_FALSE(f.entries[snap].firstChild.valid());
    CHECK(f.entries[root].fileCount == 0);
    CHECK(f.entries[root].dirCount == 1);
    CHECK(f.entries[root].allocatedSize == f.rootStat.st_blocks * 512);
    CHECK(f.scanner.problems().refs.empty());

    using Devices = std::vector<std::pair<EntryRef, uint64_t>>;
    const Devices rootOnly{{root, f.rootStat.st_dev}};
    CHECK(f.scanner.devices() == rootOnly);
    const int64_t startedAt = f.scanner.startedAt();

    // Continuing uses the device behind the opened mount, so its own directories are scanned.
    f.childDevice = mountedDevice;
    REQUIRE(f.scanner.continueScan(snap, 1));
    CHECK(f.scanner.devices() == rootOnly);
    f.scanner.revertContinueScan(snap);
    CHECK(f.scanner.devices() == rootOnly);

    REQUIRE(f.scanner.continueScan(snap, 1));
    f.scanner.commitContinueScan(snap);
    CHECK(f.scanner.devices() == Devices{{root, f.rootStat.st_dev}, {snap, mountedDevice}});
    CHECK(f.scanner.startedAt() == startedAt);
    CHECK(f.entries[snap].fileCount == 2);
    CHECK(f.entries[snap].dirCount == 1);
    CHECK(f.entries[root].fileCount == 2);
    CHECK(f.entries[root].dirCount == 2);

    // The refs would name unrelated entries once the stores are reused.
    f.scanner.clearResults();
    CHECK(f.scanner.devices().empty());
    CHECK(f.scanner.startedAt() == 0);
}

TEST_CASE("a root whose device changes before it is reopened is not read") {
    Fixture f;
    const dev_t mountedDevice = f.rootStat.st_dev + 1;
    std::string changing = "/tmp";
    int opens = 0;
    f.statOpened = [&](struct stat &st) {
        if (directory.starts_with("/tmp/snap")) st.st_dev = mountedDevice;
        if (directory == changing && ++opens == 2) st.st_dev = mountedDevice + 1;
        return 0;
    };
    int reads = 0;
    f.read = [&](char *b) -> long {
        ++reads;
        return batch == 1 ? item(b, "snap", DT_DIR) : 0;
    };
    SUBCASE("full scan") {
        CHECK_FALSE(f.scanner.scan("/tmp", 1).valid());
        CHECK(f.scanner.rootError() == ESTALE);
        CHECK(f.scanner.devices().empty());
        CHECK(reads == 0);
    }
    SUBCASE("mount continuation") {
        changing = "/tmp/snap";
        opens = -1; // the full scan opens the mount point once
        const auto root = f.run();
        const auto snap = f.entries[root].firstChild;
        REQUIRE(snap.valid());
        REQUIRE(f.entries[snap].isMountPoint());
        const auto devices = f.scanner.devices();
        reads = 0;
        CHECK_FALSE(f.scanner.continueScan(snap, 1));
        CHECK(f.scanner.rootError() == ESTALE);
        CHECK_FALSE(f.scanner.stopped());
        CHECK(reads == 0);
        f.scanner.revertContinueScan(snap);
        CHECK(f.entries[snap].isMountPoint());
        CHECK_FALSE(f.entries[snap].hasDirectProblem());
        CHECK(f.scanner.devices() == devices);
        CHECK(f.scanner.problems().refs.empty());
    }
}

TEST_CASE("an opened directory without a verified device is not read") {
    Fixture f;
    f.statOpened = [](struct stat &) {
        return directory == "/tmp" ? 0 : fail(EIO);
    };
    f.read = [](char *b) -> long {
        if (batch > 1) return 0;
        return directory == "/tmp" ? item(b, "nested", DT_DIR) : item(b, "file");
    };
    const auto root = f.run();
    const auto nested = f.entries[root].firstChild;
    REQUIRE(nested.valid());
    CHECK(f.entries[nested].scanProblem() == ScanProblem::OpenFailed);
    CHECK(f.entries[nested].scanErrno == EIO);
    CHECK_FALSE(f.entries[nested].firstChild.valid());
    CHECK(f.entries[root].fileCount == 0);
    CHECK(f.entries[root].hasIncompleteTotal());
}

TEST_CASE("interrupted calls are bounded and share a budget across stat fallback") {
    Fixture f;
    int attempts = 0;
    f.read = [](char *b) -> long {
        return batch == 1 ? item(b, "one") : 0;
    };
    SUBCASE("metadata fallback") {
        bool exhaust = false;
        SUBCASE("succeeds on final retry") {}
        SUBCASE("exhausted") {
            exhaust = true;
        }
        f.lookup = [&](std::string_view, bool fallback) {
            ++attempts;
            if (attempts == 2) return fail(ENOSYS);
            if (attempts <= 3 || exhaust) return fail(EINTR);
            return fallback ? 0 : fail(EIO);
        };
        auto root = f.run();
        CHECK(attempts == 4);
        CHECK(f.entries[root].hasIncompleteTotal() == exhaust);
        CHECK(f.entries[f.entries[root].firstChild].scanErrno == (exhaust ? EINTR : 0));
    }
    SUBCASE("read fails after three attempts") {
        f.read = [&](char *) {
            ++attempts;
            return fail(EINTR);
        };
        auto root = f.run();
        CHECK(attempts == 3);
        CHECK(f.entries[root].scanErrno == EINTR);
    }
    SUBCASE("root disappears after initial open") {
        f.open = [&](std::string_view) {
            return ++attempts == 1 ? 0 : fail(ENOENT);
        };
        CHECK_FALSE(f.scanner.scan("/tmp", 1).valid());
        CHECK(f.scanner.rootError() == ENOENT);
    }
}

TEST_CASE("entry limit marks active workers and drains unstarted and late work") {
    Fixture f;
    bool cancel = false;
    SUBCASE("publish partial results") {}
    SUBCASE("user cancellation wins") {
        cancel = true;
    }
    std::barrier bothReading(2);
    f.read = [&](char *b) -> long {
        if (directory == "/tmp") {
            if (batch > 1) return 0;
            auto n = item(b, "busy", DT_DIR);
            n += item(b + n, "full", DT_DIR);
            return n + item(b + n, "queued", DT_DIR);
        }
        if (batch == 1) bothReading.arrive_and_wait();
        if (directory == "/tmp/busy") {
            while (!f.scanner.stopped())
                std::this_thread::yield();
            if (cancel) f.scanner.stop();
            return item(b, "late", DT_DIR);
        }
        long n = 0;
        for (int i = 0; i < 256; ++i)
            n += item(b + n, "file");
        return n;
    };
    const auto root = f.run(2);
    CHECK(f.scanner.truncated());
    CHECK(f.scanner.stopped() == cancel);
    if (cancel) {
        CHECK(f.scanner.problems().refs.empty());
        CHECK(f.scanner.devices().empty());
        CHECK(f.scanner.startedAt() == 0);
        return;
    }
    CHECK(f.entries[root].flags == DirEntry::kIncompleteSubtreeFlag);
    REQUIRE(f.scanner.problems().refs.size() == 4);
    for (auto ref : f.scanner.problems().refs) {
        const auto name = f.names.get(f.entries[ref].name);
        const bool active = name == "busy" || name == "full";
        CHECK(f.entries[ref].scanProblem() == (active ? ScanProblem::Truncated : ScanProblem::NotScanned));
        CHECK(f.entries[ref].scanErrno == 0);
    }
}
} // namespace
