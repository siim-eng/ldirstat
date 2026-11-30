#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "direntrystore.h"
#include "fileindex.h"
#include "filequery.h"
#include "filequeryrunner.h"
#include "namestore.h"

namespace {

using namespace ldirstat;

// Builds a tree directly in the stores. Children are appended in call order, so files and
// directories can be interleaved within one sibling list.
struct Tree {
    DirEntryStore entries;
    NameStore names;
    DirEntryStore::AppendCursor entryCursor;
    NameStore::AppendCursor nameCursor;
    std::unordered_map<uint32_t, EntryRef> lastChild;
    EntryRef root;

    explicit Tree(std::string_view rootName) {
        entryCursor = entries.allocateAppendCursor();
        nameCursor = names.allocateAppendCursor();
        root = add(kNoEntry, rootName, EntryType::Directory);
    }

    EntryRef add(EntryRef parent, std::string_view name, EntryType type) {
        const EntryRef ref = entries.add(entryCursor);
        REQUIRE(ref.valid());
        DirEntry &entry = entries[ref];
        entry.type = type;
        entry.name = names.add(nameCursor, name);
        entry.parent = parent;
        if (!parent.valid()) return ref;
        DirEntry &parentEntry = entries[parent];
        auto it = lastChild.find(parent.value);
        if (it == lastChild.end())
            parentEntry.firstChild = ref;
        else
            entries[it->second].nextSibling = ref;
        lastChild[parent.value] = ref;
        ++parentEntry.childCount;
        return ref;
    }

    EntryRef dir(EntryRef parent, std::string_view name) { return add(parent, name, EntryType::Directory); }

    EntryRef file(EntryRef parent,
                  std::string_view name,
                  uint64_t size = 0,
                  uint32_t minutes = 0,
                  uint32_t links = 1,
                  EntryType type = EntryType::File) {
        const EntryRef ref = add(parent, name, type);
        DirEntry &entry = entries[ref];
        entry.allocatedSize = size;
        entry.apparentSize = size;
        entry.setModifiedMinutes(minutes);
        entry.hardLinks = links;
        return ref;
    }

    std::string_view nameOf(EntryRef ref) const { return names.get(entries[ref].name); }

    // Path of ref relative to `top`, top's own name excluded.
    std::string relativePath(EntryRef ref, EntryRef top) const {
        std::vector<std::string_view> parts;
        for (EntryRef r = ref; r.valid() && r != top; r = entries[r].parent)
            parts.push_back(nameOf(r));
        std::string path;
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            if (!path.empty()) path += '/';
            path += *it;
        }
        return path;
    }
};

std::string folded(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), foldAscii);
    return out;
}

QueryRequest makeRequest(const Tree &tree, const FileIndex &index, uint32_t rootDir, const FileQuery *query, int threads) {
    QueryRequest request;
    request.index = &index;
    request.entries = &tree.entries;
    request.names = &tree.names;
    request.rootDir = rootDir;
    request.query = query;
    request.sort = {SortKey::None, false};
    request.threadCount = threads;
    return request;
}

std::set<std::string> matchPaths(const Tree &tree,
                                 const FileIndex &index,
                                 uint32_t rootDir,
                                 std::string_view text,
                                 int threads = 1) {
    const ParsedQuery parsed = parseFileQuery(text);
    REQUIRE(parsed.ok());
    const QueryResult result = runFileQuery(makeRequest(tree, index, rootDir, &parsed.query, threads));
    REQUIRE_FALSE(result.cancelled);
    REQUIRE_FALSE(result.invalid);
    std::set<std::string> paths;
    for (const uint32_t row : result.rows)
        paths.insert(tree.relativePath(index.fileRef(row), index.dirRef(rootDir)));
    return paths;
}

// Brute force: every file under rootDir whose full folded relative path contains every token.
std::vector<uint32_t> referenceFilter(const Tree &tree, const FileIndex &index, uint32_t rootDir, const FileQuery &query) {
    std::vector<uint32_t> rows;
    const FileIndex::RowRange range = index.rowsUnder(rootDir, ListMode::Files);
    for (uint32_t row = range.begin; row < range.end; ++row) {
        const std::string path = folded(tree.relativePath(index.fileRef(row), index.dirRef(rootDir)));
        const bool all = std::all_of(query.terms.begin(), query.terms.end(), [&](const QueryTerm &term) {
            return path.find(term.text) != std::string::npos;
        });
        if (all) rows.push_back(row);
    }
    return rows;
}

int compareFolded(std::string_view a, std::string_view b) {
    const std::string fa = folded(a);
    const std::string fb = folded(b);
    return fa.compare(fb) < 0 ? -1 : (fa == fb ? 0 : 1);
}

// Brute force sort with full folded name compares and the documented key mapping.
std::vector<uint32_t> referenceSort(const Tree &tree, const FileIndex &index, std::vector<uint32_t> rows, SortSpec spec) {
    auto keyLess = [&](uint32_t ra, uint32_t rb) -> int {
        const DirEntry &a = tree.entries[index.fileRef(ra)];
        const DirEntry &b = tree.entries[index.fileRef(rb)];
        auto cmp = [](auto x, auto y) {
            return x < y ? -1 : (x == y ? 0 : 1);
        };
        switch (spec.key) {
        case SortKey::None: return 0;
        case SortKey::Size:
            return spec.descending ? -cmp(a.allocatedSize, b.allocatedSize) : cmp(a.allocatedSize, b.allocatedSize);
        case SortKey::Links: return spec.descending ? -cmp(a.hardLinks, b.hardLinks) : cmp(a.hardLinks, b.hardLinks);
        case SortKey::Modified: {
            const uint32_t ma = a.modifiedMinutes();
            const uint32_t mb = b.modifiedMinutes();
            if ((ma == 0) != (mb == 0)) return ma == 0 ? 1 : -1;
            return spec.descending ? -cmp(ma, mb) : cmp(ma, mb);
        }
        case SortKey::Name: {
            const int c = compareFolded(tree.names.get(a.name), tree.names.get(b.name));
            return spec.descending ? -c : c;
        }
        }
        return 0;
    };
    std::sort(rows.begin(), rows.end(), [&](uint32_t a, uint32_t b) {
        const int c = keyLess(a, b);
        return c != 0 ? c < 0 : a < b;
    });
    return rows;
}

// A small repo-like tree. The scan root's stored name is its full path, as the scanner stores it.
struct RepoTree : Tree {
    EntryRef docs, research, src, core, mnt;

    RepoTree()
        : Tree("/home/user/repo") {
        file(root, "top.txt", 100, 500, 1);
        docs = dir(root, "docs");
        research = dir(docs, "research");
        file(research, "file-list-design-opus.md", 300, 0, 1);
        file(research, "file-list-design-astra.md", 300, 700, 2);
        file(research, "\xC3\x84pfel.txt", 50, 900, 1); // "Äpfel.txt"
        file(docs, "README.md", 10, 100, 1);
        src = dir(root, "src");
        file(src, "main.cpp", 300, 200, 3);
        core = dir(src, "core");
        file(core, "OPUS.h", 7, 0, 1);
        file(core, "fileindex.cpp", 4096, 300, 1);
        file(src, "link", 0, 600, 1, EntryType::Symlink);
        file(root, "fifo", 0, 400, 1, EntryType::Other);
        mnt = add(root, "mnt", EntryType::MountPoint);
        file(root, "z-last.txt", 100, 1, 1);
    }
};

std::string randomName(std::mt19937_64 &rng) {
    static constexpr std::string_view kChars = "abcdefghijklmnopqrstuvwxyzABCXYZ_-.0123";
    std::uniform_int_distribution<int> length(1, 14);
    std::uniform_int_distribution<size_t> pick(0, kChars.size() - 1);
    std::string name(static_cast<size_t>(length(rng)), 'a');
    for (char &c : name)
        c = kChars[pick(rng)];
    return name;
}

// Random tree with interleaved files and directories, some deep chains and many shared name prefixes.
struct RandomTree : Tree {
    RandomTree(uint32_t dirCount, uint32_t fileCount, uint64_t seed, bool wideSizes = false)
        : Tree("/random/root") {
        std::mt19937_64 rng(seed);
        std::vector<EntryRef> dirs{root};
        std::uniform_int_distribution<uint32_t> mtime(0, 30'000'000);
        std::uniform_int_distribution<uint32_t> links(1, 3);
        std::uniform_int_distribution<uint64_t> anySize;
        uint32_t filesLeft = fileCount;
        for (uint32_t i = 1; i < dirCount || filesLeft > 0;) {
            const bool makeDir = i < dirCount && (filesLeft == 0 || rng() % 11 == 0);
            // Half the time attach to a recent directory, which builds deep chains.
            const size_t recent = std::min<size_t>(dirs.size(), 8);
            const EntryRef parent =
                rng() % 2 == 0 ? dirs[dirs.size() - 1 - rng() % recent] : dirs[static_cast<size_t>(rng() % dirs.size())];
            std::string name = randomName(rng);
            if (rng() % 4 == 0) name.insert(0, "common-prefix-");
            if (makeDir) {
                dirs.push_back(dir(parent, name));
                ++i;
            } else {
                const uint64_t size = wideSizes ? anySize(rng) : (rng() % 64) * 4096;
                const uint32_t minutes = rng() % 10 == 0 ? 0 : mtime(rng);
                const EntryType type = rng() % 50 == 0 ? EntryType::Symlink : EntryType::File;
                file(parent, name, size, minutes, links(rng), type);
                --filesLeft;
            }
        }
    }
};

std::vector<EntryRef> nonDirChildren(const Tree &tree, EntryRef dir) {
    std::vector<EntryRef> out;
    for (EntryRef c = tree.entries[dir].firstChild; c.valid(); c = tree.entries[c].nextSibling)
        if (!tree.entries[c].isDir()) out.push_back(c);
    return out;
}

void collectSubtree(const Tree &tree, EntryRef dir, std::vector<uint32_t> &dirs, std::vector<uint32_t> &files) {
    dirs.push_back(dir.value);
    for (EntryRef c = tree.entries[dir].firstChild; c.valid(); c = tree.entries[c].nextSibling) {
        if (tree.entries[c].isDir())
            collectSubtree(tree, c, dirs, files);
        else
            files.push_back(c.value);
    }
}

void checkIndexAgainstTree(const Tree &tree, const FileIndex &index) {
    for (uint32_t d = 0; d < index.dirCount(); ++d) {
        const FileIndex::DirRow &row = index.dir(d);
        std::vector<uint32_t> expectDirs;
        std::vector<uint32_t> expectFiles;
        collectSubtree(tree, row.ref, expectDirs, expectFiles);

        std::vector<uint32_t> gotDirs;
        for (uint32_t i = d; i < row.dirEnd; ++i)
            gotDirs.push_back(index.dirRef(i).value);
        std::vector<uint32_t> gotFiles;
        for (uint32_t i = row.fileBegin; i < row.fileEnd; ++i)
            gotFiles.push_back(index.fileRef(i).value);
        std::sort(expectDirs.begin(), expectDirs.end());
        std::sort(gotDirs.begin(), gotDirs.end());
        std::sort(expectFiles.begin(), expectFiles.end());
        std::sort(gotFiles.begin(), gotFiles.end());
        REQUIRE(gotDirs == expectDirs);
        REQUIRE(gotFiles == expectFiles);

        std::vector<EntryRef> direct(index.fileRefs().begin() + row.fileBegin, index.fileRefs().begin() + row.directFileEnd);
        REQUIRE(direct == nonDirChildren(tree, row.ref));
        REQUIRE(row.directFileEnd == index.fileBeginOf(d + 1));

        const EntryRef parent = tree.entries[row.ref].parent;
        if (d == 0)
            REQUIRE(row.parentDir == FileIndex::kNoDir);
        else
            REQUIRE(index.dirRef(row.parentDir) == parent);
        REQUIRE(index.dirIndexOf(row.ref) == d);
    }
}

int processThreadCount() {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line))
        if (line.starts_with("Threads:")) return std::stoi(line.substr(8));
    return -1;
}

} // namespace

TEST_CASE("NameStore::getUnlocked returns the same bytes as get") {
    RandomTree tree(200, 5000, 7);
    const auto index = FileIndex::build(tree.entries, tree.root, 1);
    REQUIRE(index);
    auto check = [&](EntryRef ref) {
        const NameRef name = tree.entries[ref].name;
        const std::string_view locked = tree.names.get(name);
        const std::string_view unlocked = tree.names.getUnlocked(name);
        REQUIRE(locked.data() == unlocked.data());
        REQUIRE(locked == unlocked);
    };
    for (const EntryRef ref : index->fileRefs())
        check(ref);
    for (const FileIndex::DirRow &row : index->dirRows())
        check(row.ref);
}

TEST_CASE("index: subtree ranges, dirEnd, parents and dirIndexOf on a small tree") {
    RepoTree tree;
    const auto index = FileIndex::build(tree.entries, tree.root, 42);
    REQUIRE(index);
    CHECK(index->generation() == 42);
    CHECK(index->dirCount() == 6); // root, docs, research, src, core, mnt
    CHECK(index->fileCount() == 11);
    checkIndexAgainstTree(tree, *index);

    // Preorder: the root first, then docs before its subtree, and so on.
    CHECK(index->dirRef(0) == tree.root);
    CHECK(index->dirRef(1) == tree.docs);
    CHECK(index->dirRef(2) == tree.research);
    CHECK(index->dir(1).dirEnd == 3);
    CHECK(index->dir(0).dirEnd == 6);

    const uint32_t docs = *index->dirIndexOf(tree.docs);
    const FileIndex::RowRange files = index->rowsUnder(docs, ListMode::Files);
    CHECK(files.size() == 4);
    const FileIndex::RowRange dirs = index->rowsUnder(docs, ListMode::Directories);
    CHECK(dirs.begin == docs + 1);
    CHECK(dirs.end == *index->dirIndexOf(tree.research) + 1);

    const uint32_t mnt = *index->dirIndexOf(tree.mnt);
    CHECK(index->rowsUnder(mnt, ListMode::Files).empty());
    CHECK_FALSE(index->dirIndexOf(index->fileRef(0)).has_value());
    CHECK(index->rowsUnder(999, ListMode::Files).empty());
    CHECK(index->memoryBytes() > 0);

    CHECK(FileIndex::build(tree.entries, index->fileRef(0), 1) == nullptr);
    CHECK(FileIndex::build(tree.entries, kNoEntry, 1) == nullptr);
}

TEST_CASE("index: ranges on a random deep tree, including a nested root") {
    RandomTree tree(3000, 40000, 11);
    const auto index = FileIndex::build(tree.entries, tree.root, 1);
    REQUIRE(index);
    CHECK(index->dirCount() == 3000);
    CHECK(index->fileCount() == 40000);
    checkIndexAgainstTree(tree, *index);

    // An index built from a nested directory covers exactly that subtree.
    const EntryRef nested = index->dirRef(index->dirCount() / 3);
    const auto sub = FileIndex::build(tree.entries, nested, 2);
    REQUIRE(sub);
    const FileIndex::DirRow &row = index->dir(index->dirCount() / 3);
    CHECK(sub->dirCount() == row.dirEnd - index->dirCount() / 3);
    CHECK(sub->fileCount() == row.fileEnd - row.fileBegin);
    checkIndexAgainstTree(tree, *sub);
}

TEST_CASE("query parser: tokens, folding, duplicates and the term cap") {
    const ParsedQuery parsed = parseFileQuery("  list\tOPUS  docs list size:>1G -x ");
    REQUIRE(parsed.ok());
    REQUIRE(parsed.query.terms.size() == 5);
    CHECK(parsed.query.terms[0].text == "list");
    CHECK(parsed.query.terms[1].text == "opus");
    CHECK(parsed.query.terms[1].begin == 7);
    CHECK(parsed.query.terms[1].end == 11);
    CHECK(parsed.query.terms[3].text == "size:>1g");
    CHECK(parsed.query.terms[4].text == "-x");
    CHECK(parsed.query.needsNames());

    CHECK(parseFileQuery("").query.empty());
    CHECK(parseFileQuery(" \t\n").query.empty());
    CHECK_FALSE(parseFileQuery("").query.needsNames());

    const ParsedQuery many = parseFileQuery("a b c d e f g h i j");
    CHECK_FALSE(many.ok());
    CHECK(many.query.terms.size() == kMaxTextTerms);
    REQUIRE(many.diagnostics.size() == 1);
    CHECK(many.diagnostics[0].begin == 16);
    CHECK(many.diagnostics[0].end == 19);
}

TEST_CASE("filter: text term semantics relative to the root") {
    RepoTree tree;
    const auto index = FileIndex::build(tree.entries, tree.root, 1);
    REQUIRE(index);
    const uint32_t root = 0;

    const std::set<std::string> opus{"docs/research/file-list-design-opus.md"};
    CHECK(matchPaths(tree, *index, root, "list opus docs") == opus);
    CHECK(matchPaths(tree, *index, root, "docs opus list") == opus);
    CHECK(matchPaths(tree, *index, root, "opus list docs") == opus);

    // ASCII case folding in both the query and the names.
    CHECK(matchPaths(tree, *index, root, "OPUS")
          == std::set<std::string>{"docs/research/file-list-design-opus.md", "src/core/OPUS.h"});
    CHECK(matchPaths(tree, *index, root, "readme.MD") == std::set<std::string>{"docs/README.md"});

    // Non-ASCII bytes compare exactly: "ä" does not match "Ä".
    CHECK(matchPaths(tree, *index, root, "\xC3\xA4pfel").empty());
    CHECK(matchPaths(tree, *index, root, "\xC3\x84pfel") == std::set<std::string>{"docs/research/\xC3\x84pfel.txt"});
    CHECK(matchPaths(tree, *index, root, "\xC3\x84PFEL") == std::set<std::string>{"docs/research/\xC3\x84pfel.txt"});

    // A match may span "/", between directories and between a directory and the file name.
    CHECK(matchPaths(tree, *index, root, "docs/res").size() == 3);
    CHECK(matchPaths(tree, *index, root, "research/file-list-design-a")
          == std::set<std::string>{"docs/research/file-list-design-astra.md"});
    CHECK(matchPaths(tree, *index, root, "c/core/f") == std::set<std::string>{"src/core/fileindex.cpp"});
    CHECK(matchPaths(tree, *index, root, "/").size() == 8); // every file below a subdirectory

    // The root's own name is not part of the path.
    CHECK(matchPaths(tree, *index, root, "repo").empty());
    CHECK(matchPaths(tree, *index, root, "/home").empty());

    // Symlinks and others are files; directories themselves are not listed.
    CHECK(matchPaths(tree, *index, root, "link") == std::set<std::string>{"src/link"});
    CHECK(matchPaths(tree, *index, root, "fifo") == std::set<std::string>{"fifo"});
    CHECK(matchPaths(tree, *index, root, "mnt").empty());

    // A token present only above the chosen root does not match.
    const uint32_t research = *index->dirIndexOf(tree.research);
    CHECK(matchPaths(tree, *index, research, "docs").empty());
    CHECK(matchPaths(tree, *index, research, "research").empty());
    CHECK(matchPaths(tree, *index, research, "list").size() == 2);
    CHECK(matchPaths(tree, *index, research, "opus") == std::set<std::string>{"file-list-design-opus.md"});

    // Empty query: every file under the root, in preorder.
    const QueryResult all = runFileQuery(makeRequest(tree, *index, root, nullptr, 1));
    REQUIRE_FALSE(all.cancelled);
    std::vector<uint32_t> expectAll(index->fileCount());
    std::iota(expectAll.begin(), expectAll.end(), 0u);
    CHECK(all.rows == expectAll);
    CHECK(all.generation == 1);
    const FileQuery empty;
    const QueryResult underDocs = runFileQuery(makeRequest(tree, *index, *index->dirIndexOf(tree.docs), &empty, 1));
    CHECK(underDocs.rows.size() == 4);

    CHECK(matchPaths(tree, *index, root, "zzzq").empty());
    CHECK(matchPaths(tree, *index, root, "opus zzzq").empty());
}

TEST_CASE("filter: invalid requests are rejected") {
    RepoTree tree;
    const auto index = FileIndex::build(tree.entries, tree.root, 1);
    QueryRequest request = makeRequest(tree, *index, 0, nullptr, 1);
    request.mode = ListMode::Directories;
    CHECK(runFileQuery(request).invalid);
    request.mode = ListMode::Files;
    request.rootDir = index->dirCount();
    CHECK(runFileQuery(request).invalid);
    request.rootDir = 0;
    FileQuery tooMany;
    for (int i = 0; i < 9; ++i)
        tooMany.terms.push_back({QueryTerm::Kind::Text, "x" + std::to_string(i), 0, 0});
    request.query = &tooMany;
    CHECK(runFileQuery(request).invalid);
}

TEST_CASE("filter: matches brute force and is identical with 1 and N threads") {
    RandomTree tree(30000, 400000, 3);
    const auto index = FileIndex::build(tree.entries, tree.root, 1);
    REQUIRE(index);

    const std::vector<uint32_t> roots{0, index->dirCount() / 5, index->dirCount() / 2};
    const std::vector<std::string> queries{"", "a", "zq", "common-prefix", "/C", "a/b", "x y", ".1 -", "_ a b c", "nomatchhere"};
    for (const uint32_t rootDir : roots) {
        for (const std::string &text : queries) {
            CAPTURE(rootDir);
            CAPTURE(text);
            const ParsedQuery parsed = parseFileQuery(text);
            const std::vector<uint32_t> expected = referenceFilter(tree, *index, rootDir, parsed.query);
            for (const int threads : {1, 3, 8}) {
                CAPTURE(threads);
                const QueryResult result = runFileQuery(makeRequest(tree, *index, rootDir, &parsed.query, threads));
                REQUIRE_FALSE(result.cancelled);
                REQUIRE(result.rows == expected);
            }
        }
    }
}

TEST_CASE("sort: every key in both directions on the small tree") {
    RepoTree tree;
    const auto index = FileIndex::build(tree.entries, tree.root, 1);
    std::vector<uint32_t> all(index->fileCount());
    std::iota(all.begin(), all.end(), 0u);
    auto names = [&](const std::vector<uint32_t> &rows) {
        std::vector<std::string> out;
        for (const uint32_t row : rows)
            out.emplace_back(tree.nameOf(index->fileRef(row)));
        return out;
    };
    auto sorted = [&](SortKey key, bool descending) {
        std::vector<uint32_t> rows = all;
        QueryRequest request = makeRequest(tree, *index, 0, nullptr, 1);
        request.sort = {key, descending};
        REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
        return names(rows);
    };
    using V = std::vector<std::string>;

    // Size ties (300 x3, 100 x2, 0 x2) keep row (preorder) order in both directions.
    CHECK(sorted(SortKey::Size, true)
          == V{"fileindex.cpp",
               "file-list-design-opus.md",
               "file-list-design-astra.md",
               "main.cpp",
               "top.txt",
               "z-last.txt",
               "\xC3\x84pfel.txt",
               "README.md",
               "OPUS.h",
               "fifo",
               "link"});
    CHECK(sorted(SortKey::Size, false)
          == V{"fifo",
               "link",
               "OPUS.h",
               "README.md",
               "\xC3\x84pfel.txt",
               "top.txt",
               "z-last.txt",
               "file-list-design-opus.md",
               "file-list-design-astra.md",
               "main.cpp",
               "fileindex.cpp"});
    // Unknown mtime (0: opus, OPUS.h) last in both directions, in row order.
    CHECK(sorted(SortKey::Modified, true)
          == V{"\xC3\x84pfel.txt",
               "file-list-design-astra.md",
               "link",
               "top.txt",
               "fifo",
               "fileindex.cpp",
               "main.cpp",
               "README.md",
               "z-last.txt",
               "file-list-design-opus.md",
               "OPUS.h"});
    CHECK(sorted(SortKey::Modified, false)
          == V{"z-last.txt",
               "README.md",
               "main.cpp",
               "fileindex.cpp",
               "fifo",
               "top.txt",
               "link",
               "file-list-design-astra.md",
               "\xC3\x84pfel.txt",
               "file-list-design-opus.md",
               "OPUS.h"});
    CHECK(sorted(SortKey::Links, true)[0] == "main.cpp");
    CHECK(sorted(SortKey::Links, true)[1] == "file-list-design-astra.md");
    CHECK(sorted(SortKey::Links, false).back() == "main.cpp");
    // Names: ASCII-folded, raw bytes beyond ASCII ("Ä" = C3 84 sorts after every ASCII letter).
    // "file-list-design-astra.md" and "...-opus.md" tie on the 8-byte prefix "file-lis".
    CHECK(sorted(SortKey::Name, false)
          == V{"fifo",
               "file-list-design-astra.md",
               "file-list-design-opus.md",
               "fileindex.cpp",
               "link",
               "main.cpp",
               "OPUS.h",
               "README.md",
               "top.txt",
               "z-last.txt",
               "\xC3\x84pfel.txt"});
    V reversed = sorted(SortKey::Name, false);
    std::reverse(reversed.begin(), reversed.end());
    CHECK(sorted(SortKey::Name, true) == reversed);

    // The query runner applies the sort spec too.
    QueryRequest request = makeRequest(tree, *index, 0, nullptr, 1);
    request.sort = {SortKey::Size, true};
    CHECK(names(runFileQuery(request).rows)[0] == "fileindex.cpp");
}

TEST_CASE("sort: name ties beyond the 8-byte prefix and equal names") {
    Tree tree("/r");
    tree.file(tree.root, "prefix00-b");
    tree.file(tree.root, "PREFIX00-a");
    tree.file(tree.root, "prefix00");
    tree.file(tree.root, "Prefix00-a"); // folds equal to row 1: row order decides
    tree.file(tree.root, "prefix0");
    tree.file(tree.root, "prefix00-a-longer");
    const auto index = FileIndex::build(tree.entries, tree.root, 1);
    std::vector<uint32_t> rows{0, 1, 2, 3, 4, 5};
    QueryRequest request = makeRequest(tree, *index, 0, nullptr, 1);
    request.sort = {SortKey::Name, false};
    REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
    CHECK(rows == std::vector<uint32_t>{4, 2, 1, 3, 5, 0});
    request.sort = {SortKey::Name, true};
    REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
    CHECK(rows == std::vector<uint32_t>{0, 5, 1, 3, 2, 4});
}

TEST_CASE("sort: multi-block merge sort matches a reference for every key, 1 and N threads") {
    for (const bool wide : {false, true}) {
        CAPTURE(wide);
        RandomTree tree(20000, 300000, wide ? 5 : 4, wide);
        const auto index = FileIndex::build(tree.entries, tree.root, 1);
        REQUIRE(index);
        const ParsedQuery parsed = parseFileQuery("a");
        const std::vector<uint32_t> filtered = referenceFilter(tree, *index, 0, parsed.query);
        REQUIRE(filtered.size() > 40000);
        for (const SortKey key : {SortKey::Size, SortKey::Modified, SortKey::Links, SortKey::Name, SortKey::None}) {
            if (wide && key != SortKey::Size) continue;
            for (const bool descending : {false, true}) {
                CAPTURE(static_cast<int>(key));
                CAPTURE(descending);
                const std::vector<uint32_t> expected = referenceSort(tree, *index, filtered, {key, descending});
                for (const int threads : {1, 8}) {
                    CAPTURE(threads);
                    std::vector<uint32_t> rows = filtered;
                    std::reverse(rows.begin(), rows.end()); // input order must not matter
                    QueryRequest request = makeRequest(tree, *index, 0, nullptr, threads);
                    request.sort = {key, descending};
                    REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
                    REQUIRE(rows == expected);

                    request.query = &parsed.query;
                    const QueryResult result = runFileQuery(request);
                    REQUIRE(result.rows == expected);
                }
            }
        }
    }
}

TEST_CASE("cancellation: a ticket bumped before the start stops every phase at once") {
    RandomTree tree(2000, 50000, 9);
    const std::atomic<uint64_t> current{1};
    const CancelTicket stale{&current, 0};
    const CancelTicket live{&current, 1};

    CHECK(FileIndex::build(tree.entries, tree.root, 1, stale) == nullptr);
    RepoTree small; // fewer directories than one check interval
    CHECK(FileIndex::build(small.entries, small.root, 1, stale) == nullptr);
    CHECK(FileIndex::build(small.entries, small.root, 1, live) != nullptr);
    const auto index = FileIndex::build(tree.entries, tree.root, 1, live);
    REQUIRE(index);
    checkIndexAgainstTree(tree, *index);

    const ParsedQuery parsed = parseFileQuery("a");
    for (const SortKey key : {SortKey::None, SortKey::Size, SortKey::Name}) {
        QueryRequest request = makeRequest(tree, *index, 0, &parsed.query, 4);
        request.sort = {key, true};
        request.cancel = stale;
        const QueryResult result = runFileQuery(request);
        CHECK(result.cancelled);
        CHECK(result.rows.empty());

        request.query = nullptr; // the no-name fast path
        CHECK(runFileQuery(request).cancelled);

        std::vector<uint32_t> rows(index->fileCount());
        std::iota(rows.rbegin(), rows.rend(), 0u);
        const std::vector<uint32_t> before = rows;
        if (key != SortKey::None) {
            CHECK(sortFileRows(rows, request).cancelled);
            CHECK(rows == before);
        }

        request.cancel = live;
        request.query = &parsed.query;
        const QueryResult done = runFileQuery(request);
        CHECK_FALSE(done.cancelled);
        CHECK(done.rows.size() == referenceFilter(tree, *index, 0, parsed.query).size());
    }
}

TEST_CASE("cancellation: a stale ticket wins on jobs smaller than one check interval") {
    RepoTree tree;
    const auto index = FileIndex::build(tree.entries, tree.root, 1);
    REQUIRE(index);
    const uint32_t core = *index->dirIndexOf(tree.core); // two files
    const uint32_t mnt = *index->dirIndexOf(tree.mnt);   // no files
    const std::atomic<uint64_t> current{1};
    const CancelTicket stale{&current, 0};

    const ParsedQuery fileindex = parseFileQuery("fileindex"); // matches exactly one row under core
    const ParsedQuery none = parseFileQuery("nothing-matches");
    for (const FileQuery *query : {&fileindex.query, static_cast<const FileQuery *>(nullptr), &none.query}) {
        for (const uint32_t rootDir : {core, mnt}) {
            for (const SortKey key : {SortKey::None, SortKey::Size, SortKey::Name}) {
                QueryRequest request = makeRequest(tree, *index, rootDir, query, 4);
                request.sort = {key, false};
                REQUIRE_FALSE(runFileQuery(request).cancelled);
                request.cancel = stale;
                const QueryResult result = runFileQuery(request);
                CHECK(result.cancelled);
                CHECK(result.rows.empty());
            }
        }
    }

    QueryRequest request = makeRequest(tree, *index, 0, nullptr, 4);
    request.sort = {SortKey::Name, false};
    request.cancel = stale;
    for (const size_t count : {0u, 1u, 2u}) {
        std::vector<uint32_t> rows(count);
        std::iota(rows.rbegin(), rows.rend(), 0u);
        const std::vector<uint32_t> before = rows;
        CHECK(sortFileRows(rows, request).cancelled);
        CHECK(rows == before);
    }
}

TEST_CASE("cancellation: a ticket bumped partway stops a large filter and a large sort") {
    RandomTree tree(60000, 1200000, 13);
    const auto index = FileIndex::build(tree.entries, tree.root, 1);
    REQUIRE(index);
    const ParsedQuery parsed = parseFileQuery("a b c d e f g h");
    std::vector<uint32_t> all(index->fileCount());
    std::iota(all.begin(), all.end(), 0u);

    const int threadsBefore = processThreadCount();
    using Clock = std::chrono::steady_clock;

    // Runs job() with a fresh ticket bumped after `delay` from another thread.
    auto runBumped = [&](auto job, std::chrono::microseconds delay) {
        std::atomic<uint64_t> current{0};
        const CancelTicket ticket{&current, 0};
        std::jthread bumper([&] {
            std::this_thread::sleep_for(delay);
            current.fetch_add(1, std::memory_order_relaxed);
        });
        return job(ticket);
    };

    SUBCASE("filter") {
        for (const int threads : {1, 4}) {
            QueryRequest request = makeRequest(tree, *index, 0, &parsed.query, threads);
            auto fullTime = std::chrono::microseconds::max();
            for (int rep = 0; rep < 2; ++rep) {
                const auto start = Clock::now();
                REQUIRE_FALSE(runFileQuery(request).cancelled);
                fullTime = std::min(fullTime, std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start));
            }
            MESSAGE("filter threads=" << threads << " full run " << fullTime.count() << " us");
            REQUIRE(fullTime.count() > 400); // the bump below must land partway
            const QueryResult result = runBumped([&](CancelTicket ticket) {
                request.cancel = ticket;
                return runFileQuery(request);
            }, fullTime / 5);
            CHECK(result.cancelled);
            CHECK(result.rows.empty());
            CHECK(processThreadCount() == threadsBefore);
        }
    }

    SUBCASE("sort") {
        for (const SortKey key : {SortKey::Name, SortKey::Size}) {
            for (const int threads : {1, 4}) {
                QueryRequest request = makeRequest(tree, *index, 0, nullptr, threads);
                request.sort = {key, false};
                std::vector<uint32_t> rows = all;
                std::reverse(rows.begin(), rows.end());
                const std::vector<uint32_t> before = rows;
                auto fullTime = std::chrono::microseconds::max();
                for (int rep = 0; rep < 2; ++rep) {
                    rows = before;
                    const auto start = Clock::now();
                    REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
                    fullTime = std::min(fullTime, std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start));
                }
                MESSAGE("sort key=" << static_cast<int>(key) << " threads=" << threads << " full run " << fullTime.count()
                                    << " us");
                REQUIRE(fullTime.count() > 400);

                rows = before;
                const SortResult result = runBumped([&](CancelTicket ticket) {
                    request.cancel = ticket;
                    return sortFileRows(rows, request);
                }, fullTime / 5);
                CHECK(result.cancelled);
                CHECK(rows == before); // same rows, same order
                CHECK(processThreadCount() == threadsBefore);
            }
        }
    }
}
