#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <linux/magic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#include "dedup/duplicatefinder.h"
#include "dedup/filehash.h"
#include "scanner.h"

namespace {

using namespace ldirstat;
namespace fs = std::filesystem;

constexpr uint64_t KiB = 1024;
constexpr uint64_t kSmall = 20 * KiB;  // sampled whole
constexpr uint64_t kLarge = 300 * KiB; // needs a full hash

struct TempDir {
    fs::path path;

    explicit TempDir(const fs::path &parent = fs::temp_directory_path()) {
        std::string templ = (parent / "ldirstat-dedup-XXXXXX").string();
        REQUIRE(::mkdtemp(templ.data()) != nullptr);
        path = templ;
    }
    ~TempDir() {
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

// Overwrites one byte in place.
void patchFile(const fs::path &path, uint64_t offset, char value) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    REQUIRE(::pwrite(fd, &value, 1, static_cast<off_t>(offset)) == 1);
    REQUIRE(::close(fd) == 0);
}

std::string content(uint64_t size, uint32_t seed) {
    std::string text(size, '\0');
    uint32_t state = seed * 2654435761u + 1;
    for (char &c : text) {
        state = state * 1664525u + 1013904223u;
        c = static_cast<char>(state >> 24);
    }
    return text;
}

struct Fixture {
    TempDir dir;
    DirEntryStore entries;
    NameStore names;
    EntryRef root;

    fs::path operator/(std::string_view name) const { return dir.path / name; }
    void write(std::string_view name, std::string_view contents) const { writeFile(dir.path / name, contents); }
    void link(std::string_view from, std::string_view to) const {
        REQUIRE(::link((dir.path / from).c_str(), (dir.path / to).c_str()) == 0);
    }

    void scan() {
        Scanner scanner(entries, names);
        root = scanner.scan(dir.path.string(), 2);
        REQUIRE(root.valid());
    }

    std::string nameOf(EntryRef ref) const {
        std::string path;
        for (; ref != root; ref = entries[ref].parent) {
            const std::string part(names.get(entries[ref].name));
            path = path.empty() ? part : part + '/' + path;
        }
        return path;
    }

    EntryRef find(std::string_view name) const {
        for (EntryRef child = entries[root].firstChild; child.valid(); child = entries[child].nextSibling)
            if (names.get(entries[child].name) == name) return child;
        return kNoEntry;
    }

    DedupCandidates collect(uint64_t minSize = 1) const {
        DedupCandidates candidates = collectDuplicateCandidates(entries, names, root, minSize);
        REQUIRE(candidates.complete);
        return candidates;
    }

    std::set<std::string> collected(uint64_t minSize = 1) const {
        std::set<std::string> result;
        for (const auto &file : collect(minSize).files)
            result.insert(nameOf(file.ref));
        return result;
    }

    std::set<std::string> filesOf(const DedupResult &result, const DuplicateGroup &group) const {
        std::set<std::string> files;
        for (uint32_t i = 0; i < group.fileCount; ++i)
            files.insert(nameOf(result.files[group.firstFile + i].ref));
        return files;
    }

    std::set<std::set<std::string>> groupsOf(const DedupResult &result) const {
        std::set<std::set<std::string>> groups;
        for (const DuplicateGroup &group : result.groups)
            groups.insert(filesOf(result, group));
        return groups;
    }
};

using Groups = std::set<std::set<std::string>>;

uint64_t allocatedBytes(const fs::path &path) {
    struct stat st{};
    REQUIRE(::lstat(path.c_str(), &st) == 0);
    return static_cast<uint64_t>(st.st_blocks) * 512;
}

// Runs `action` once, on the first report of a stage and before any of its work.
DedupProgressFn atStage(DedupStage stage, std::function<void()> action) {
    return [=, done = false](const DedupProgress &progress) mutable {
        if (progress.stage != stage || done) return;
        done = true;
        action();
    };
}

DedupOptions options(bool verify, int workers = 4) {
    return {.verifyBytes = verify, .workers = workers};
}

} // namespace

TEST_CASE("collect keeps repeated sizes of regular files at or above the minimum") {
    Fixture f;
    fs::create_directories(f / "sub/deep");
    f.write("a", content(1000, 1));
    f.write("sub/b", content(1000, 2));
    f.write("sub/deep/c", content(999, 1));
    f.write("d", content(999, 2));
    f.write("unique", content(5000, 1));
    f.write("empty1", "");
    f.write("empty2", "");
    REQUIRE(::symlink("a", (f / "link").c_str()) == 0);
    REQUIRE(::mkfifo((f / "fifo").c_str(), 0600) == 0);
    f.scan();

    CHECK(f.collected(0) == std::set<std::string>{"a", "sub/b", "sub/deep/c", "d"});
    CHECK(f.collected(999) == std::set<std::string>{"a", "sub/b", "sub/deep/c", "d"});
    CHECK(f.collected(1000) == std::set<std::string>{"a", "sub/b"});
    CHECK(f.collected(1001).empty());

    const DedupCandidates candidates = f.collect();
    for (const auto &file : candidates.files) {
        CHECK(std::string(candidates.paths.data() + file.pathOffset) == (f / f.nameOf(file.ref)).string());
        CHECK(file.size == f.entries[file.ref].apparentSize);
    }

    SUBCASE("a folder below the root") {
        const DedupCandidates below = collectDuplicateCandidates(f.entries, f.names, f.find("sub"), 1);
        CHECK(below.complete);
        CHECK(below.files.empty());
    }
    SUBCASE("entries with a scan problem") {
        f.entries[f.find("a")].setScanProblem(ScanProblem::StatFailed);
        CHECK(f.collected() == std::set<std::string>{"sub/deep/c", "d"});
    }
    SUBCASE("cancelled") {
        const std::atomic<uint64_t> current{1};
        const DedupCandidates cancelled = collectDuplicateCandidates(f.entries, f.names, f.root, 1, {&current, 0});
        CHECK_FALSE(cancelled.complete);
        CHECK(cancelled.files.empty());
        CHECK_FALSE(findDuplicates(cancelled, options(false), {}).complete);
    }
}

TEST_CASE("collect leaves out Trash folders unless the search starts in one") {
    Fixture f;
    const std::string same = content(1000, 1);
    for (const auto *dir : {"data/Trash/files/old", ".Trash-1000/files", ".Trash/1000/files"})
        fs::create_directories(f / dir);
    for (const auto *name : {"data/Trash/files/a", "data/Trash/files/old/b", ".Trash-1000/files/c", ".Trash/1000/files/d"})
        f.write(name, same);
    // Similar names that are ordinary folders.
    const std::set<std::string> kept{"Trash/files", "Trash/other/e", ".Trash-old/f", ".Trash-/g", "h"};
    for (const auto *dir : {"Trash/other", ".Trash-old", ".Trash-"})
        fs::create_directories(f / dir);
    for (const std::string &name : kept)
        f.write(name, same);
    f.scan();
    CHECK(f.collected() == kept);

    const EntryRef data = f.find("data");
    CHECK(collectDuplicateCandidates(f.entries, f.names, data, 1).files.empty());
    const EntryRef trash = f.entries[data].firstChild;
    CHECK(collectDuplicateCandidates(f.entries, f.names, trash, 1).files.size() == 2);
}

TEST_CASE("equal content is grouped at every size boundary") {
    for (const bool verify : {false, true}) {
        for (const uint64_t size : {uint64_t{1}, 48 * KiB, 128 * KiB, 128 * KiB + 1, 1024 * KiB, 2048 * KiB + 7}) {
            CAPTURE(verify);
            CAPTURE(size);
            Fixture f;
            const std::string same = content(size, 1);
            f.write("a", same);
            f.write("b", same);
            f.write("c", same);
            std::string other = same;
            other.back() = static_cast<char>(other.back() + 1);
            f.write("other", other);
            f.scan();
            const DedupResult result = findDuplicates(f.collect(), options(verify), {});
            CHECK(result.complete);
            CHECK(result.filesSkipped == 0);
            CHECK(f.groupsOf(result) == Groups{{"a", "b", "c"}});
            REQUIRE(result.groups.size() == 1);
            CHECK(result.groups[0].size == size);
            CHECK(result.groups[0].copyCount == 3);
        }
    }
}

TEST_CASE("a difference outside the sampled blocks is found") {
    Fixture f;
    const std::string base = content(kLarge, 1);
    f.write("a", base);
    f.write("b", base);
    std::string changed = base;
    changed[50 * KiB] = static_cast<char>(changed[50 * KiB] + 1);
    f.write("c", changed);
    f.write("d", changed);
    std::string alone = base;
    alone[200 * KiB] = static_cast<char>(alone[200 * KiB] + 1);
    f.write("e", alone);
    f.scan();
    for (const bool verify : {false, true})
        CHECK(f.groupsOf(findDuplicates(f.collect(), options(verify), {})) == Groups{{"a", "b"}, {"c", "d"}});
}

TEST_CASE("groups and files have a stable order") {
    Fixture f;
    for (const auto *name : {"s1", "s2", "s3"})
        f.write(name, content(kSmall, 1));
    for (const auto *name : {"l1", "l2"})
        f.write(name, content(kLarge, 2));
    for (const auto *name : {"t1", "t2"})
        f.write(name, content(kLarge, 3));
    f.scan();
    const DedupResult first = findDuplicates(f.collect(), options(false, 1), {});
    REQUIRE(first.groups.size() == 3);
    CHECK(std::ranges::is_sorted(first.groups, std::greater<>{}, &DuplicateGroup::reclaimableBytes));
    CHECK(first.groups[2].reclaimableBytes == allocatedBytes(f / "s1") * 2);
    for (int run = 0; run < 5; ++run) {
        const DedupResult again = findDuplicates(f.collect(), options(true, 8), {});
        CHECK(std::ranges::equal(first.files, again.files, {}, &DuplicateFile::ref, &DuplicateFile::ref));
    }
}

TEST_CASE("hard links") {
    TempDir outside;
    Fixture f;
    const std::string same = content(kLarge, 1);
    f.write("a", same);

    SUBCASE("only links to one file") {
        f.link("a", "b");
        f.scan();
        uint64_t sampled = 0;
        const DedupResult result = findDuplicates(f.collect(), options(true), [&](const DedupProgress &progress) {
            if (progress.stage == DedupStage::Sample) sampled += progress.filesTotal;
        });
        CHECK(result.complete);
        CHECK(result.groups.empty());
        CHECK(sampled == 0); // dropped before any read
    }
    SUBCASE("links and a real duplicate") {
        f.link("a", "b");
        f.write("c", same);
        f.scan();
        const DedupResult result = findDuplicates(f.collect(), options(true), {});
        REQUIRE(result.groups.size() == 1);
        CHECK(result.groups[0].fileCount == 3);
        CHECK(result.groups[0].copyCount == 2);
        CHECK(result.groups[0].reclaimableBytes == std::max(allocatedBytes(f / "a"), allocatedBytes(f / "c")));
        std::map<std::string, DuplicateFile> files;
        for (const DuplicateFile &file : result.files)
            files[f.nameOf(file.ref)] = file;
        CHECK(files.at("a").copy == files.at("b").copy);
        CHECK(files.at("a").copy != files.at("c").copy);
        CHECK(files.at("a").linkCount == 2);
        CHECK(files.at("c").linkCount == 1);
        CHECK(files.at("a").allocatedBytes == allocatedBytes(f / "a"));
        CHECK(files.at("a").identity == files.at("b").identity);
    }
    SUBCASE("a link outside the scan is not counted as savings") {
        f.write("c", same);
        f.write("d", same);
        REQUIRE(::link((f / "a").c_str(), (outside.path / "a").c_str()) == 0);
        f.scan();
        const DedupResult result = findDuplicates(f.collect(), options(false), {});
        REQUIRE(result.groups.size() == 1);
        CHECK(result.groups[0].copyCount == 3);
        // `a` stays on disk anyway, so both other copies can go.
        CHECK(result.groups[0].reclaimableBytes == allocatedBytes(f / "c") + allocatedBytes(f / "d"));
    }
    SUBCASE("a copy stays usable through its other path") {
        fs::create_directory(f / "one");
        fs::create_directory(f / "two");
        f.link("a", "one/x");
        f.link("a", "two/x");
        REQUIRE(::unlink((f / "a").c_str()) == 0);
        f.write("c", same);
        f.scan();
        for (const auto *gone : {"one", "two"}) {
            for (const DedupStage stage : {DedupStage::Sample, DedupStage::Hash}) {
                // Renaming the folder hides the path without changing the file's ctime.
                const DedupResult result =
                    findDuplicates(f.collect(), options(true), atStage(stage, [&] { fs::rename(f / gone, f / "moved"); }));
                fs::rename(f / "moved", f / gone);
                CHECK(result.filesSkipped == 0);
                CHECK(f.groupsOf(result) == Groups{{"one/x", "two/x", "c"}});
            }
        }
    }
}

TEST_CASE("special, sparse and unreadable files do not block the run") {
    Fixture f;
    const std::string same = content(kLarge, 1);
    for (const auto *name : {"a", "b", "c", "d", "e"})
        f.write(name, same);
    for (const auto *name : {"sparse1", "sparse2"}) {
        f.write(name, "");
        REQUIRE(::truncate((f / name).c_str(), 8 * 1024 * 1024) == 0);
    }
    f.scan();
    const DedupCandidates candidates = f.collect();
    CHECK(candidates.files.size() == 7);

    const auto replace = [&] {
        REQUIRE(::unlink((f / "c").c_str()) == 0);
        REQUIRE(::mkfifo((f / "c").c_str(), 0600) == 0);
        REQUIRE(::unlink((f / "d").c_str()) == 0);
        REQUIRE(::symlink("a", (f / "d").c_str()) == 0);
        REQUIRE(::chmod((f / "e").c_str(), 0) == 0);
    };
    DedupResult result;
    const bool privileged = ::geteuid() == 0; // root can read `e`
    SUBCASE("replaced before stage 2") {
        replace();
        result = findDuplicates(candidates, options(true), {});
        CHECK(f.groupsOf(result) == (privileged ? Groups{{"a", "b", "e"}} : Groups{{"a", "b"}}));
        CHECK(result.filesSkipped == (privileged ? 2 : 3));
    }
    SUBCASE("replaced after stage 2") {
        result = findDuplicates(candidates, options(true), atStage(DedupStage::Sample, replace));
        CHECK(f.groupsOf(result) == Groups{{"a", "b"}});
        CHECK(result.filesSkipped == 3);
    }
    CHECK(result.complete);
}

TEST_CASE("a sparse file without blocks matches an allocated copy") {
    Fixture f;
    for (const auto *name : {"sparse1", "sparse2"}) {
        f.write(name, "");
        REQUIRE(::truncate((f / name).c_str(), static_cast<off_t>(kLarge)) == 0);
    }
    REQUIRE(allocatedBytes(f / "sparse1") == 0);
    f.write("other", content(kLarge, 1)); // only the size matches
    SUBCASE("nothing to free") {
        f.scan();
        CHECK(findDuplicates(f.collect(), options(true), {}).groups.empty());
    }
    SUBCASE("the allocated copy can be freed") {
        f.write("zeros", std::string(kLarge, '\0'));
        f.scan();
        for (const bool verify : {false, true}) {
            const DedupResult result = findDuplicates(f.collect(), options(verify), {});
            CHECK(f.groupsOf(result) == Groups{{"sparse1", "sparse2", "zeros"}});
            REQUIRE(result.groups.size() == 1);
            CHECK(result.groups[0].reclaimableBytes == allocatedBytes(f / "zeros"));
        }
    }
}

TEST_CASE("a write through a memory mapping after the search changes the identity") {
    // On tmpfs, only the first write to a mapped page changes the timestamps, so use the build folder.
    const TempDir dir(fs::current_path());
    struct statfs info{};
    REQUIRE(::statfs(dir.path.c_str(), &info) == 0);
    if (info.f_type == TMPFS_MAGIC) {
        MESSAGE("skipped on tmpfs");
        return;
    }
    const fs::path path = dir.path / "a";
    writeFile(path, content(kSmall, 1));
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    REQUIRE(fd >= 0);
    void *mapping = ::mmap(nullptr, kSmall, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    REQUIRE(mapping != MAP_FAILED);
    auto *bytes = static_cast<volatile char *>(mapping);
    bytes[0] = 'x'; // the page is dirty now, so another write would not change the timestamps
    const auto identity = [&] {
        struct stat st{};
        REQUIRE(::fstat(fd, &st) == 0);
        return fileIdentity(st);
    };
    const FileIdentity before = identity();
    {
        detail::CheckedFile file;
        REQUIRE(file.open(path.c_str(), before));
        std::this_thread::sleep_for(std::chrono::milliseconds(50)); // past the timestamp granularity
        bytes[1] = 'y';
        CHECK_FALSE(file.unchanged());
    }
    CHECK(identity() != before);
    ::munmap(mapping, kSmall);
    ::close(fd);
}

TEST_CASE("files that change during the run are skipped") {
    const std::string same = content(kLarge, 1);
    for (const DedupStage stage : {DedupStage::Identify, DedupStage::Sample, DedupStage::Hash}) {
        CAPTURE(static_cast<int>(stage));
        Fixture f;
        for (const auto *name : {"a", "b", "deleted", "truncated", "replaced", "modified"})
            f.write(name, same);
        f.scan();
        const DedupResult result = findDuplicates(f.collect(), options(false), atStage(stage, [&] {
            REQUIRE(::unlink((f / "deleted").c_str()) == 0);
            REQUIRE(::truncate((f / "truncated").c_str(), 100) == 0);
            f.write("new", same);
            fs::rename(f / "new", f / "replaced");
            patchFile(f / "modified", 50 * KiB, '!');
            patchFile(f / "modified", 50 * KiB + 1, '!');
        }));
        CHECK(result.complete);
        // Before stage 2 there is no identity to compare with, so `replaced` is simply a duplicate.
        const bool identified = stage != DedupStage::Identify;
        CHECK(f.groupsOf(result) == (identified ? Groups{{"a", "b"}} : Groups{{"a", "b", "replaced"}}));
        CHECK(result.filesSkipped == (identified ? 4 : 2));
    }
}

TEST_CASE("a file modified between two reads is unusable") {
    TempDir dir;
    const fs::path path = dir.path / "a";
    const fs::path other = dir.path / "b";
    constexpr uint64_t size = 3 * 1024 * KiB;
    writeFile(path, content(size, 1));
    writeFile(other, content(size, 1));
    std::vector<std::byte> buffer(2 * detail::kReadSize);
    const std::span<std::byte> first(buffer.data(), detail::kReadSize);
    const std::span<std::byte> second(buffer.data() + detail::kReadSize, detail::kReadSize);

    const auto identityOf = [](const fs::path &file) {
        struct stat st{};
        REQUIRE(::lstat(file.c_str(), &st) == 0);
        return fileIdentity(st);
    };
    detail::CheckedFile a;
    detail::CheckedFile b;
    REQUIRE(a.open(path.c_str(), identityOf(path)));
    REQUIRE(b.open(other.c_str(), identityOf(other)));
    FileHash hash;

    SUBCASE("unmodified") {
        FileHash otherHash;
        CHECK(detail::hashWhole(a, first, {}, [](uint64_t) {}, hash) == detail::ReadStatus::Ok);
        CHECK(detail::hashWhole(b, first, {}, [](uint64_t) {}, otherHash) == detail::ReadStatus::Ok);
        CHECK(hash == otherHash);
        CHECK(detail::compareFiles(a, b, first, second, {}, [](uint64_t) {}) == detail::CompareStatus::Equal);
    }
    SUBCASE("truncated") {
        const auto truncate = [&](uint64_t) {
            REQUIRE(::truncate(path.c_str(), 100) == 0);
        };
        CHECK(detail::hashWhole(a, first, {}, truncate, hash) == detail::ReadStatus::Unusable);
        CHECK(hash == FileHash{});
    }
    SUBCASE("patched in a part that was already read") {
        const auto patch = [&](uint64_t) {
            patchFile(path, 0, '!');
        };
        SUBCASE("hash") {
            CHECK(detail::hashWhole(a, first, {}, patch, hash) == detail::ReadStatus::Unusable);
        }
        SUBCASE("sample") {
            CHECK(detail::hashSample(a, first, {}, patch, hash) == detail::ReadStatus::Unusable);
        }
        SUBCASE("compare first") {
            CHECK(detail::compareFiles(a, b, first, second, {}, patch) == detail::CompareStatus::FirstUnusable);
        }
        SUBCASE("compare second") {
            CHECK(detail::compareFiles(b, a, first, second, {}, patch) == detail::CompareStatus::SecondUnusable);
        }
    }
    SUBCASE("cancelled between reads") {
        std::atomic<uint64_t> current{0};
        int reads = 0;
        const auto cancel = [&](uint64_t) {
            ++reads;
            ++current;
        };
        CHECK(detail::hashWhole(a, first, {&current, 0}, cancel, hash) == detail::ReadStatus::Cancelled);
        CHECK(reads == 1);
    }
}

TEST_CASE("verify separates files whose hashes collide") {
    Fixture f;
    for (const uint64_t size : {kSmall, kLarge}) {
        const std::string prefix = size == kSmall ? "s" : "l";
        for (const auto *name : {"a1", "a2"})
            f.write(prefix + name, content(size, 1));
        for (const auto *name : {"b1", "b2", "b3"})
            f.write(prefix + name, content(size, 2));
        f.write(prefix + "c", content(size, 3));
    }
    f.scan();
    detail::DedupTestHooks hooks;
    hooks.mapHash = [](FileHash) {
        return FileHash{};
    };

    const DedupResult trusted = detail::findDuplicates(f.collect(), options(false), {}, {}, hooks);
    CHECK(trusted.groups.size() == 2);
    const DedupResult verified = detail::findDuplicates(f.collect(), options(true), {}, {}, hooks);
    CHECK(f.groupsOf(verified) == Groups{{"sa1", "sa2"}, {"sb1", "sb2", "sb3"}, {"la1", "la2"}, {"lb1", "lb2", "lb3"}});
}

TEST_CASE("verify replaces a reference copy that disappears") {
    Fixture f;
    const std::string same = content(kLarge, 1);
    for (const auto *name : {"a", "b", "c", "d"})
        f.write(name, same);
    f.scan();
    const DedupCandidates candidates = f.collect();
    REQUIRE(candidates.files.size() == 4);
    const std::string reference = f.nameOf(candidates.files.front().ref); // tree order

    detail::DedupTestHooks hooks;
    hooks.progressInterval = std::chrono::nanoseconds(0);
    // Hash progress up to 4 whole copies comes from stage 4. Later bytes come from Verify.
    uint64_t removeAfter = 0;
    SUBCASE("before the first match") {
        removeAfter = 4 * kLarge;
    }
    SUBCASE("after the first match") {
        removeAfter = 6 * kLarge;
    }
    bool removed = false;
    uint64_t lastBytes = 0;
    const DedupResult result = detail::findDuplicates(candidates, options(true, 1), [&](const DedupProgress &progress) {
        if (progress.stage != DedupStage::Hash) return;
        lastBytes = progress.bytesDone;
        CHECK(progress.bytesDone <= progress.bytesTotal);
        if (removed || progress.bytesDone < removeAfter) return;
        removed = true;
        REQUIRE(::unlink((f / reference).c_str()) == 0);
    }, {}, hooks);
    CHECK(removed);
    CHECK(result.complete);
    CHECK(result.filesSkipped == 1);
    CHECK(lastBytes == 10 * kLarge);
    std::set<std::string> expected{"a", "b", "c", "d"};
    expected.erase(reference);
    CHECK(f.groupsOf(result) == Groups{expected});
}

TEST_CASE("a cancelled run returns only finished groups") {
    Fixture f;
    for (const auto *name : {"big1", "big2", "big3"})
        f.write(name, content(2 * kLarge, 1));
    for (const auto *name : {"mid1", "mid2", "mid3"})
        f.write(name, content(kLarge, 2));
    for (const auto *name : {"small1", "small2"})
        f.write(name, content(kSmall, 3));
    f.scan();
    std::atomic<uint64_t> current{0};
    const CancelTicket ticket{&current, 0};
    const std::set<std::string> big{"big1", "big2", "big3"};
    const std::set<std::string> small{"small1", "small2"};

    for (const bool verify : {false, true}) {
        CAPTURE(verify);
        for (const DedupStage stage : {DedupStage::Identify, DedupStage::Sample}) {
            current = 0;
            const DedupResult result = findDuplicates(f.collect(), options(verify), atStage(stage, [&] { ++current; }), ticket);
            CHECK_FALSE(result.complete);
            CHECK(result.groups.empty());
        }

        // Cancel during Hash after a number of whole-file bytes. One worker keeps the order fixed.
        const auto cancelAfter = [&](uint64_t bytes) {
            current = 0;
            detail::DedupTestHooks hooks;
            hooks.progressInterval = std::chrono::nanoseconds(0);
            DedupStage last = DedupStage::Identify;
            const DedupResult result =
                detail::findDuplicates(f.collect(), options(verify, 1), [&](const DedupProgress &progress) {
                last = progress.stage;
                if (progress.stage == DedupStage::Hash && progress.bytesDone >= bytes) current = 1;
            }, ticket, hooks);
            CHECK_FALSE(result.complete);
            CHECK(last == DedupStage::Hash);
            return f.groupsOf(result);
        };
        const uint64_t bigDone = (verify ? 7 : 3) * 2 * kLarge; // 3 hashes and 2 comparisons of 2 files
        const Groups sampledOnly = verify ? Groups{} : Groups{small};
        Groups withBig = sampledOnly;
        withBig.insert(big);
        CHECK(cancelAfter(0) == sampledOnly);
        CHECK(cancelAfter(2 * 2 * kLarge) == sampledOnly); // two of three copies hashed
        CHECK(cancelAfter(bigDone + kLarge) == withBig);
        CHECK(cancelAfter(bigDone + 2 * kLarge) == withBig);
        // The third comparison read: all copies hashed and one of them compared.
        if (verify) {
            CHECK(cancelAfter(3 * 2 * kLarge) == Groups{});
            CHECK(cancelAfter(5 * 2 * kLarge) == Groups{});
            CHECK(cancelAfter(bigDone + 5 * kLarge) == Groups{big});
        }
    }
}

TEST_CASE("progress is serialized, never moves back and ends with Done") {
    Fixture f;
    for (int i = 0; i < 12; ++i)
        f.write("large" + std::to_string(i), content(4 * kLarge, static_cast<uint32_t>(i % 4)));
    for (int i = 0; i < 12; ++i)
        f.write("small" + std::to_string(i), content(kSmall, static_cast<uint32_t>(i % 3)));
    f.scan();

    detail::DedupTestHooks hooks;
    hooks.progressInterval = std::chrono::nanoseconds(0);
    for (const bool verify : {false, true}) {
        CAPTURE(verify);
        std::atomic<int> active{0};
        std::atomic<bool> overlap{false};
        std::vector<DedupProgress> reports; // serialized by the finder
        const DedupResult result = detail::findDuplicates(f.collect(), options(verify, 8), [&](const DedupProgress &progress) {
            if (active.fetch_add(1) != 0) overlap = true;
            reports.push_back(progress);
            std::this_thread::yield();
            active.fetch_sub(1);
        }, {}, hooks);
        CHECK(result.complete);
        CHECK(result.groups.size() == 7);
        CHECK_FALSE(overlap);
        REQUIRE(reports.size() > 4);
        CHECK(reports.back().stage == DedupStage::Done);
        CHECK(std::ranges::count(reports, DedupStage::Done, &DedupProgress::stage) == 1);
        bool ordered = true;
        for (size_t i = 1; i < reports.size(); ++i) {
            const DedupProgress &a = reports[i - 1];
            const DedupProgress &b = reports[i];
            ordered &= a.stage <= b.stage;
            if (a.stage != b.stage) continue;
            ordered &= a.bytesDone <= b.bytesDone && a.filesDone <= b.filesDone && a.bytesTotal == b.bytesTotal;
            ordered &= b.filesDone <= b.filesTotal && (b.bytesTotal == 0 || b.bytesDone <= b.bytesTotal);
        }
        CHECK(ordered);
        const auto hash = std::ranges::find(reports, DedupStage::Hash, &DedupProgress::stage);
        REQUIRE(hash != reports.end());
        CHECK(hash->bytesTotal == 12 * 4 * kLarge + (verify ? 2 * (4 * 2 * 4 * kLarge + 3 * 3 * kSmall) : 0));
        CHECK(hash->filesTotal == (verify ? 24 : 12));
    }

    SUBCASE("the default interval limits the calls") {
        int calls = 0;
        const auto begin = std::chrono::steady_clock::now();
        CHECK(findDuplicates(f.collect(), options(true), [&](const DedupProgress &) { ++calls; }).complete);
        const auto elapsed = std::chrono::steady_clock::now() - begin;
        CHECK(calls >= 4);
        CHECK(calls <= 4 + elapsed / std::chrono::milliseconds(100));
    }
}

TEST_CASE("one worker reaches the byte total exactly") {
    Fixture f;
    for (const auto *name : {"a", "b", "c"})
        f.write(name, content(kLarge, 1));
    f.write("d", content(kLarge, 2));
    f.scan();
    detail::DedupTestHooks hooks;
    hooks.progressInterval = std::chrono::nanoseconds(0);
    hooks.mapHash = [](FileHash) {
        return FileHash{};
    }; // extra and shortened comparisons
    DedupProgress last;
    const DedupResult result = detail::findDuplicates(f.collect(), options(true, 0), [&](const DedupProgress &progress) {
        if (progress.stage == DedupStage::Hash) last = progress;
    }, {}, hooks);
    CHECK(f.groupsOf(result) == Groups{{"a", "b", "c"}});
    CHECK(last.bytesTotal == 10 * kLarge);
    CHECK(last.bytesDone == last.bytesTotal);
    CHECK(last.filesDone == last.filesTotal);
}
