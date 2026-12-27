#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "direntrystore.h"
#include "namestore.h"

namespace {

using ldirstat::DirEntry;
using ldirstat::DirEntryStore;
using ldirstat::EntryRef;

} // namespace

TEST_CASE("EntryRef packs page id and index into 32 bits") {
    const EntryRef ref = EntryRef::make(1234, 567);
    CHECK(ref.pageId() == 1234);
    CHECK(ref.index() == 567);
    CHECK(ref.valid());

    const EntryRef last = EntryRef::make(EntryRef::kMaxPageId, DirEntryStore::kEntriesPerPage - 1);
    CHECK(last.valid());
    CHECK(last.pageId() == EntryRef::kMaxPageId);
    CHECK(last.index() == DirEntryStore::kEntriesPerPage - 1);
    CHECK_FALSE(ldirstat::kNoEntry.valid());
    CHECK(DirEntryStore::kMaxPages == 131071);
}

TEST_CASE("entries are default-constructed and pages fill in order") {
    DirEntryStore store;
    auto cursor = store.allocateAppendCursor();
    REQUIRE(cursor.valid());
    std::vector<EntryRef> refs;
    for (uint32_t i = 0; i <= DirEntryStore::kEntriesPerPage; ++i)
        refs.push_back(store.add(cursor));

    CHECK(store.pageCount() == 2);
    CHECK(refs[0] == EntryRef::make(0, 0));
    CHECK(refs.back() == EntryRef::make(1, 0));
    CHECK(refs[refs.size() - 2] == EntryRef::make(0, DirEntryStore::kEntriesPerPage - 1));

    const DirEntry &entry = store[refs.back()];
    CHECK_FALSE(entry.firstChild.valid());
    CHECK_FALSE(entry.nextSibling.valid());
    CHECK_FALSE(entry.parent.valid());
    CHECK(entry.childCount == 0);
    CHECK(entry.allocatedSize == 0);
}

TEST_CASE("a regular file keeps its full inode number in the unused child fields") {
    DirEntry file;
    CHECK(file.inode() == 0);
    file.setInode(0);
    CHECK_FALSE(file.firstChild.valid());
    CHECK(file.childCount == 0);
    // Values that fill either half, both halves or neither.
    for (const uint64_t ino : {uint64_t{0}, uint64_t{1}, uint64_t{UINT32_MAX}, uint64_t{1} << 32, UINT64_MAX - 1, UINT64_MAX}) {
        CAPTURE(ino);
        file.setInode(ino);
        CHECK(file.inode() == ino);
        CHECK_FALSE(file.hasChildren());

        CHECK_FALSE(file.hasUnknownSize());
        file.setScanProblem(ldirstat::ScanProblem::StatFailed);
        CHECK(file.hasUnknownSize());
        file.setScanProblem(ldirstat::ScanProblem::None);
    }

    DirEntry dir;
    dir.type = ldirstat::EntryType::Directory;
    dir.setScanProblem(ldirstat::ScanProblem::Excluded);
    CHECK(dir.scanProblem() == ldirstat::ScanProblem::Excluded);
    CHECK((dir.flags & ~DirEntry::kScanProblemMask) == 0);
    CHECK(dir.hasUnknownSize());
    dir.childCount = 1;
    CHECK_FALSE(dir.hasUnknownSize());
}

TEST_CASE("the page cap returns invalid cursors and kNoEntry") {
    DirEntryStore store(2);
    auto first = store.allocateAppendCursor();
    auto second = store.allocateAppendCursor();
    CHECK(first.valid());
    CHECK(second.valid());
    CHECK_FALSE(store.allocateAppendCursor().valid());

    for (uint32_t i = 0; i < DirEntryStore::kEntriesPerPage; ++i)
        REQUIRE(store.add(first).valid());
    CHECK_FALSE(store.add(first).valid());
    CHECK_FALSE(first.valid());
    CHECK(store.add(second).valid());
    CHECK(store.pageCount() == 2);
}

TEST_CASE("clear() releases pages and the next pages start fresh") {
    DirEntryStore store;
    auto cursor = store.allocateAppendCursor();
    const EntryRef ref = store.add(cursor);
    store[ref].allocatedSize = 42;
    store[ref].firstChild = EntryRef::make(0, 7);

    store.clear();
    CHECK(store.pageCount() == 0);

    cursor = store.allocateAppendCursor();
    REQUIRE(cursor.valid());
    const EntryRef again = store.add(cursor);
    CHECK(again == ref);
    CHECK(store[again].allocatedSize == 0);
    CHECK_FALSE(store[again].firstChild.valid());
}

TEST_CASE("swap() exchanges entries and names behind references to the stores") {
    static_assert(noexcept(std::declval<DirEntryStore &>().swap(std::declval<DirEntryStore &>())));
    static_assert(noexcept(std::declval<ldirstat::NameStore &>().swap(std::declval<ldirstat::NameStore &>())));

    struct Stores {
        DirEntryStore entries;
        ldirstat::NameStore names;
        std::vector<EntryRef> refs;
        void fill(uint32_t count, const std::string &prefix) {
            auto entryCursor = entries.allocateAppendCursor();
            auto nameCursor = names.allocateAppendCursor();
            for (uint32_t i = 0; i < count; ++i) {
                refs.push_back(entries.add(entryCursor));
                entries[refs.back()].allocatedSize = i;
                entries[refs.back()].name = names.add(nameCursor, prefix + std::to_string(i));
            }
        }
    };
    Stores shown;
    const DirEntryStore &entries = shown.entries;
    const ldirstat::NameStore &names = shown.names;
    const DirEntry *address = nullptr;
    const uint32_t count = DirEntryStore::kEntriesPerPage + 1; // two pages
    {
        Stores loaded;
        loaded.fill(count, "new");
        SUBCASE("over an earlier scan") {
            shown.fill(3, "old");
        }
        SUBCASE("into empty stores") {}
        address = &loaded.entries[loaded.refs.back()];
        const uint32_t oldEntryPages = entries.pageCount();
        const uint32_t oldNamePages = names.pageCount();
        const uint32_t newNamePages = loaded.names.pageCount();
        shown.entries.swap(loaded.entries);
        shown.names.swap(loaded.names);
        shown.refs.swap(loaded.refs);
        CHECK(entries.pageCount() == 2);
        CHECK(names.pageCount() == newNamePages);
        CHECK(loaded.entries.pageCount() == oldEntryPages);
        CHECK(loaded.names.pageCount() == oldNamePages);
        if (!loaded.refs.empty()) CHECK(loaded.names.get(loaded.entries[loaded.refs[2]].name) == "old2");
    } // the earlier scan is released here

    REQUIRE(shown.refs.size() == count);
    CHECK(&entries[shown.refs.back()] == address);
    for (const uint32_t i : {0u, count - 1}) {
        CHECK(entries[shown.refs[i]].allocatedSize == i);
        CHECK(names.get(entries[shown.refs[i]].name) == "new" + std::to_string(i));
    }
    // The stores stay usable for the next scan.
    shown.entries.clear();
    shown.names.clear();
    shown.refs.clear();
    shown.fill(1, "next");
    CHECK(names.get(entries[shown.refs[0]].name) == "next0");
}

TEST_CASE("reusableAppendCursors skips full and nearly full pages") {
    DirEntryStore store;
    auto full = store.allocateAppendCursor();
    for (uint32_t i = 0; i < DirEntryStore::kEntriesPerPage; ++i)
        store.add(full);
    auto almost = store.allocateAppendCursor();
    for (uint32_t i = 0; i < DirEntryStore::kEntriesPerPage - 100; ++i)
        store.add(almost);
    auto roomy = store.allocateAppendCursor();
    store.add(roomy);

    const auto cursors = store.reusableAppendCursors(4);
    REQUIRE(cursors.size() == 1);
    CHECK(cursors[0].pageId == roomy.pageId);
}

// Exercises page allocation and lookups from many threads (run under TSAN with
// -DLDIRSTAT_SANITIZE=thread).
TEST_CASE("concurrent page allocation hands out distinct pages and publishes them all") {
    constexpr int kThreads = 8;
    constexpr int kPagesPerThread = 12;
    DirEntryStore store;
    std::vector<std::vector<EntryRef>> refs(kThreads);
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&store, &refs, t] {
                for (int p = 0; p < kPagesPerThread; ++p) {
                    auto cursor = store.allocateAppendCursor();
                    REQUIRE(cursor.valid());
                    for (int i = 0; i < 3; ++i) {
                        const EntryRef ref = store.add(cursor);
                        store.at(ref).allocatedSize = static_cast<uint64_t>(t) * 1000 + static_cast<uint64_t>(p);
                        refs[t].push_back(ref);
                    }
                }
            });
        }
    }

    CHECK(store.pageCount() == kThreads * kPagesPerThread);
    std::set<uint32_t> pages;
    for (int t = 0; t < kThreads; ++t) {
        for (size_t i = 0; i < refs[t].size(); ++i) {
            pages.insert(refs[t][i].pageId());
            CHECK(store[refs[t][i]].allocatedSize == static_cast<uint64_t>(t) * 1000 + i / 3);
        }
    }
    CHECK(pages.size() == static_cast<size_t>(kThreads * kPagesPerThread));
}

// ctest also runs this binary under `ulimit -v` with LDIRSTAT_EXPECT_ALLOCATION_FAILURE set: page
// allocation must then fail with an invalid cursor and add() with kNoEntry instead of throwing.
TEST_CASE("page allocation failure returns an invalid cursor") {
    if (std::getenv("LDIRSTAT_EXPECT_ALLOCATION_FAILURE") == nullptr) return; // NOLINT(concurrency-mt-unsafe)

    DirEntryStore store;
    std::vector<DirEntryStore::AppendCursor> cursors;
    for (;;) {
        auto cursor = store.allocateAppendCursor();
        if (!cursor.valid()) break;
        cursors.push_back(cursor);
        REQUIRE(cursors.size() < DirEntryStore::kMaxPages);
    }
    CHECK_FALSE(cursors.empty());
    CHECK(store.pageCount() == cursors.size());

    auto full = cursors.back();
    while (store.add(full).valid()) {}
    CHECK_FALSE(full.valid());

    // Freeing the pages makes allocation work again.
    store.clear();
    auto again = store.allocateAppendCursor();
    CHECK(again.valid());
}

namespace {

using ldirstat::EntryType;
using ldirstat::kNoEntry;
using ldirstat::ScanProblem;

struct RemovalTree {
    DirEntryStore store;
    DirEntryStore::AppendCursor cursor;

    EntryRef leaf(uint64_t size, EntryType type = EntryType::File, uint32_t links = 1) {
        const EntryRef ref = store.add(cursor);
        auto &entry = store[ref];
        entry.type = type;
        entry.allocatedSize = size;
        entry.apparentSize = size * 3 + 1;
        entry.hardLinks = links;
        return ref;
    }

    // Children in descending size order. Keep the directory's own bytes in its totals.
    EntryRef directory(std::initializer_list<EntryRef> children, ScanProblem problem = ScanProblem::None) {
        const EntryRef ref = store.add(cursor);
        auto &dir = store[ref];
        dir.type = EntryType::Directory;
        dir.allocatedSize = 1;
        dir.apparentSize = 7;
        dir.setScanProblem(problem);
        EntryRef *next = &dir.firstChild;
        for (EntryRef child : children) {
            auto &entry = store[child];
            entry.parent = ref;
            *next = child;
            next = &entry.nextSibling;
            ++dir.childCount;
            dir.allocatedSize += entry.allocatedSize;
            dir.apparentSize += apparentContribution(entry);
            dir.fileCount += entry.isDir() ? entry.fileCount : entry.isFile();
            if (entry.isDir()) dir.dirCount += entry.dirCount + 1;
            if (entry.hasIncompleteTotal()) dir.flags |= DirEntry::kIncompleteSubtreeFlag;
        }
        return ref;
    }
};

} // namespace

TEST_CASE("removeFiles accepts only files and symlinks for a single target") {
    RemovalTree tree;
    auto &store = tree.store;
    const auto file = tree.leaf(8);
    const auto link = tree.leaf(4, EntryType::Symlink);
    const auto dir = tree.directory({file, link});
    const auto root = tree.directory({dir});

    store.removeFiles(std::vector{kNoEntry});
    store.removeFiles(std::vector{dir});
    CHECK(store[root].firstChild == dir);
    CHECK(store[dir].parent == root);
    CHECK(store[dir].childCount == 2);
    CHECK(store[root].allocatedSize == 14);

    store.removeFiles(std::vector{file});
    CHECK_FALSE(store[file].parent.valid());
    CHECK(store[dir].firstChild == link);
    CHECK(store[root].fileCount == 0);
    CHECK(store[root].allocatedSize == 6);

    store.removeFiles(std::vector{link});
    CHECK_FALSE(store[link].parent.valid());
    CHECK(store[dir].childCount == 0);
    CHECK(store[root].allocatedSize == 2);
}

TEST_CASE("removeFiles matches single removals across branches with shared ancestors") {
    RemovalTree batch;
    RemovalTree singles;
    auto build = [](RemovalTree &tree) {
        const auto hardLink = tree.leaf(90, EntryType::File, 2);
        const auto missing = tree.leaf(0);
        tree.store[missing].setScanProblem(ScanProblem::StatFailed);
        const auto a = tree.directory({hardLink, tree.leaf(20), missing});
        tree.store[a].setCacheSubtree(true);
        const auto symlink = tree.leaf(70, EntryType::Symlink);
        const auto b = tree.directory({symlink, tree.leaf(30)});
        const auto direct = tree.leaf(60);
        const auto group = tree.directory({a, b, direct, tree.leaf(40)});
        const auto top = tree.leaf(80);
        tree.directory({group, tree.leaf(110), top, tree.leaf(20)});
        return std::vector{direct, missing, top, symlink, hardLink};
    };
    const auto targets = build(batch);
    for (EntryRef ref : build(singles))
        singles.store.remove(ref);
    batch.store.removeFiles(targets);
    batch.store.removeFiles(targets); // Detached targets are harmless.

    for (uint32_t i = 0; i < batch.cursor.page->used; ++i) {
        CAPTURE(i);
        const auto ref = EntryRef::make(0, i);
        const auto &actual = batch.store[ref];
        const auto &expected = singles.store[ref];
        CHECK(actual.parent == expected.parent);
        CHECK(actual.firstChild == expected.firstChild);
        CHECK(actual.nextSibling == expected.nextSibling);
        CHECK(actual.childCount == expected.childCount);
        CHECK(actual.allocatedSize == expected.allocatedSize);
        CHECK(actual.apparentSize == expected.apparentSize);
        CHECK(actual.flags == expected.flags);
        if (actual.isDir()) {
            CHECK(actual.fileCount == expected.fileCount);
            CHECK(actual.dirCount == expected.dirCount);
        }
    }
}

TEST_CASE("removeFiles keeps problems on surviving entries and ignores unsupported targets") {
    RemovalTree tree;
    auto &store = tree.store;
    const auto special = tree.leaf(8, EntryType::Other);
    const auto removed = tree.leaf(0);
    const auto remaining = tree.leaf(0, EntryType::Symlink);
    store[removed].setScanProblem(ScanProblem::StatFailed);
    store[remaining].setScanProblem(ScanProblem::StatFailed);
    const auto dir = tree.directory({removed, remaining}, ScanProblem::ReadFailed);
    const auto root = tree.directory({special, dir});

    store.removeFiles({});
    store.removeFiles(std::vector{root, dir, kNoEntry, removed, special, removed});
    CHECK(store[root].firstChild == special);
    CHECK(store[special].nextSibling == dir);
    CHECK(store[dir].firstChild == remaining);
    CHECK(store[dir].childCount == 1);
    CHECK(store[root].fileCount == 0);
    CHECK(store[root].dirCount == 1);
    CHECK(store[root].allocatedSize == 10);
    CHECK((store[dir].flags & DirEntry::kIncompleteSubtreeFlag) != 0);

    store.removeFiles(std::vector{remaining, remaining});
    CHECK_FALSE(store[dir].firstChild.valid());
    CHECK(store[dir].childCount == 0);
    CHECK((store[dir].flags & DirEntry::kIncompleteSubtreeFlag) == 0);
    CHECK(store[dir].scanProblem() == ScanProblem::ReadFailed);
    CHECK(store[root].hasIncompleteTotal());
}

TEST_CASE("removeFiles preserves original sibling order on ties regardless of target order") {
    RemovalTree tree;
    auto &store = tree.store;
    const auto first = tree.leaf(100);
    const auto second = tree.leaf(50);
    const auto a = tree.directory({first});
    const auto b = tree.directory({second});
    const auto c = tree.leaf(1);
    const auto root = tree.directory({a, b, c});

    SUBCASE("first branch first") {
        store.removeFiles(std::vector{first, second});
    }
    SUBCASE("second branch first") {
        store.removeFiles(std::vector{second, first});
    }
    CHECK(store[root].firstChild == a);
    CHECK(store[a].nextSibling == b);
    CHECK(store[b].nextSibling == c);
    CHECK_FALSE(store[c].nextSibling.valid());
}

TEST_CASE("removeFiles handles sparse targets and reverse-order removal across arena pages") {
    RemovalTree tree;
    auto &store = tree.store;
    const auto root = tree.directory({});
    auto &dir = store[root];
    std::vector<EntryRef> targets;
    for (uint32_t i = 0; i < DirEntryStore::kEntriesPerPage + 3; ++i) {
        const auto ref = tree.leaf(1);
        auto &file = store[ref];
        file.parent = root;
        file.nextSibling = dir.firstChild;
        dir.firstChild = ref;
        ++dir.fileCount;
        ++dir.childCount;
        dir.allocatedSize += file.allocatedSize;
        dir.apparentSize += file.apparentSize;
        targets.push_back(ref);
    }

    store.removeFiles(std::vector{targets.front(), targets[100], targets.back()});
    CHECK(dir.childCount == DirEntryStore::kEntriesPerPage);
    CHECK(dir.firstChild == targets[targets.size() - 2]);
    CHECK(store[targets[101]].nextSibling == targets[99]);
    CHECK_FALSE(store[targets[1]].nextSibling.valid());

    store.removeFiles(targets);
    CHECK_FALSE(dir.firstChild.valid());
    CHECK(dir.childCount == 0);
    CHECK(dir.fileCount == 0);
    CHECK(dir.allocatedSize == 1);
    CHECK(dir.apparentSize == 7);
}

TEST_CASE("updateHardLinks recalculates shares, ancestor totals and sibling order") {
    RemovalTree tree;
    auto &store = tree.store;
    const auto order = [&](EntryRef dir) {
        std::vector<EntryRef> children;
        for (EntryRef child = store[dir].firstChild; child.valid(); child = store[child].nextSibling)
            children.push_back(child);
        return children;
    };
    // A 400-byte file with four links, one of them already detached.
    const auto grown = tree.leaf(100, EntryType::File, 4);
    const auto other = tree.leaf(100, EntryType::File, 4);
    const auto gone = tree.leaf(100, EntryType::File, 4);
    const auto big = tree.leaf(150);
    const auto tie = tree.leaf(100);
    const auto symlink = tree.leaf(5, EntryType::Symlink);
    const auto a = tree.directory({big, tie, grown, symlink});
    const auto b = tree.directory({other});
    const auto top = tree.leaf(360);
    const auto root = tree.directory({top, a, b});
    const uint64_t apparent = store[grown].apparentSize;
    const uint64_t rootApparent = store[root].apparentSize;

    store.updateHardLinks({});
    store.updateHardLinks(std::vector<DirEntryStore::HardLinks>{
        {.ref = grown, .count = 2, .allocatedBytes = 400},
        {.ref = other, .count = 2, .allocatedBytes = 400},
        {.ref = gone, .count = 2, .allocatedBytes = 400},
        {.ref = symlink, .count = 2, .allocatedBytes = 400},
        {.ref = big, .count = 1, .allocatedBytes = 999}, // unchanged count
    });
    CHECK(store[grown].hardLinks == 2);
    CHECK(store[grown].allocatedSize == 200);
    CHECK(store[gone].hardLinks == 4);
    CHECK(store[symlink].allocatedSize == 5);
    CHECK(store[big].allocatedSize == 150);
    CHECK(store[a].allocatedSize == 1 + 150 + 100 + 200 + 5);
    CHECK(store[b].allocatedSize == 1 + 200);
    CHECK(store[root].allocatedSize == 1 + 360 + 456 + 201);
    CHECK(store[root].apparentSize == rootApparent + 2 * (apparent / 2 - apparent / 4));
    CHECK(order(a) == std::vector{grown, big, tie, symlink});
    CHECK(order(root) == std::vector{a, top, b});

    // A file can also gain links.
    store.updateHardLinks(std::vector<DirEntryStore::HardLinks>{{.ref = grown, .count = 4, .allocatedBytes = 400}});
    CHECK(store[a].allocatedSize == 356);
    CHECK(order(a) == std::vector{big, grown, tie, symlink});
    CHECK(order(root) == std::vector{top, a, b});
}
