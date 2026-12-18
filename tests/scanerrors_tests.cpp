#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include "scanio.h"
#include "scanner.h"

#include <barrier>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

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
    std::function<long(char *)> read;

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
    fixture = this;
}
Fixture::~Fixture() {
    fixture = nullptr;
}

long item(char *buffer, const char *name, uint8_t type = DT_REG) {
    auto *record = reinterpret_cast<scanio::linux_dirent64 *>(buffer);
    record->d_type = type;
    record->d_reclen = 48;
    std::memcpy(record->d_name, name, std::strlen(name) + 1);
    return record->d_reclen;
}
} // namespace

namespace ldirstat::scanio {
int openDirectory(const char *path) {
    directory = path;
    batch = 0;
    if (fixture->open && fixture->open(path) < 0) return -1;
    return ::open("/tmp", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
}

long readDirectory(int, char *buffer, size_t) {
    ++batch;
    return fixture->read ? fixture->read(buffer) : 0;
}

int statEntry(int, const char *name, EntryStat &out, bool fallback) {
    if (fixture->lookup && fixture->lookup(name, fallback) < 0) return -1;
    out.dev = fixture->rootStat.st_dev;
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
    CHECK(dir.flags == (DirEntry::kReadFailedFlag | DirEntry::kIncompleteSubtreeFlag));
    CHECK(dir.scanErrno == EIO);
    CHECK(dir.allocatedSize == f.rootStat.st_blocks * 512 + 512);
    REQUIRE(f.scanner.problems().refs.size() == 3);
    const auto first = dir.firstChild;
    REQUIRE(first.valid());
    CHECK(f.entries[first].isDir());
    CHECK(f.entries[first].flags == DirEntry::kStatFailedFlag);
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
    CHECK(dir.flags == DirEntry::kReadFailedFlag);
    CHECK(f.scanner.problems().refs == std::vector{root});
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
    CHECK(dir.firstChild.index() == 2);
    auto &kept = f.entries[dir.firstChild];
    CHECK(kept.childCount == 0);
    CHECK_FALSE(kept.firstChild.valid());
    REQUIRE(kept.nextSibling.valid());
    CHECK_FALSE(f.entries[kept.nextSibling].nextSibling.valid());
    CHECK_FALSE(dir.hasIncompleteTotal());
    CHECK(f.scanner.problems().refs.empty());
}

TEST_CASE("an incomplete vanished-parent list falls back to walking the linked tree") {
    Fixture f;
    f.read = [](char *b) -> long {
        if (batch > 1 || directory != "/tmp") return 0;
        const auto n = item(b, "lost", DT_DIR);
        return n + item(b + n, "kept", DT_DIR);
    };
    const auto root = f.scan();
    const auto lost = f.entries[root].firstChild;
    REQUIRE(lost.valid());
    const auto kept = f.entries[lost].nextSibling;
    REQUIRE(kept.valid());
    f.entries[lost].flags |= DirEntry::kVanishedFlag;
    ScanProblems parents;
    parents.complete = false;
    unlinkVanished(f.entries, root, parents);
    CHECK(f.entries[root].firstChild == kept);
    CHECK(f.entries[root].dirCount == 1);
    CHECK_FALSE(f.entries[lost].parent.valid());
    CHECK_FALSE(f.entries[lost].nextSibling.valid());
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
    SUBCASE("stop prevents retry") {
        f.read = [&](char *) {
            ++attempts;
            f.scanner.stop();
            return fail(EINTR);
        };
        f.run();
        CHECK(attempts == 1);
        CHECK(f.scanner.stopped());
        CHECK(f.scanner.problems().refs.empty());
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
        return;
    }
    CHECK(f.entries[root].flags == DirEntry::kIncompleteSubtreeFlag);
    REQUIRE(f.scanner.problems().refs.size() == 4);
    for (auto ref : f.scanner.problems().refs) {
        const auto name = f.names.get(f.entries[ref].name);
        const bool active = name == "busy" || name == "full";
        CHECK((f.entries[ref].flags & DirEntry::kDirectProblemMask)
              == (active ? DirEntry::kTruncatedFlag : DirEntry::kNotScannedFlag));
        CHECK(f.entries[ref].scanErrno == 0);
    }
}
} // namespace
