#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <cstdint>
#include <cstdlib>
#include <set>
#include <thread>
#include <vector>

#include "direntrystore.h"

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
