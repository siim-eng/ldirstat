#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sys/stat.h>

#include "direntrystore.h"
#include "filelist/fileindex.h"
#include "filelist/filematch.h"
#include "filelist/filequery.h"
#include "filelist/filequeryrunner.h"
#include "filelist/filestrip.h"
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

// Folder tree order by paths, compared one component at a time from below the index root: folded names,
// folded-equal folders by directory index, a folder before its subfolders. Returns the position of each
// directory index in that order. Independent of FileIndex::dirRank and of the rank pass.
std::vector<uint32_t> referenceDirRanks(const Tree &tree, const FileIndex &index) {
    const uint32_t count = index.dirCount();
    std::vector<uint32_t> depth(count, 0);
    std::vector<uint32_t> parent(count, FileIndex::kNoDir);
    std::vector<std::string> name(count);
    for (uint32_t d = 1; d < count; ++d) {
        const std::optional<uint32_t> p = index.dirIndexOf(tree.entries[index.dirRef(d)].parent);
        REQUIRE(p.has_value());
        parent[d] = *p;
        depth[d] = depth[*p] + 1; // a parent precedes its children in preorder
        name[d] = folded(tree.nameOf(index.dirRef(d)));
    }
    auto comparePaths = [&](uint32_t a, uint32_t b) {
        uint32_t x = a;
        uint32_t y = b;
        while (depth[x] > depth[y])
            x = parent[x];
        while (depth[y] > depth[x])
            y = parent[y];
        if (x == y) return depth[a] < depth[b] ? -1 : (depth[a] == depth[b] ? 0 : 1); // an ancestor first
        while (parent[x] != parent[y]) {
            x = parent[x];
            y = parent[y];
        }
        // x and y are the first differing components, siblings.
        if (name[x] != name[y]) return name[x] < name[y] ? -1 : 1;
        return x < y ? -1 : 1;
    };
    std::vector<uint32_t> order(count);
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return comparePaths(a, b) < 0; });
    std::vector<uint32_t> ranks(count);
    for (uint32_t i = 0; i < count; ++i)
        ranks[order[i]] = i;
    return ranks;
}

// Brute force sort with full folded name compares and the documented key mapping.
std::vector<uint32_t> referenceSort(const Tree &tree, const FileIndex &index, std::vector<uint32_t> rows, SortSpec spec) {
    const std::vector<uint32_t> dirRanks = spec.key == SortKey::Folder ? referenceDirRanks(tree, index) : std::vector<uint32_t>{};
    auto folderRankOf = [&](uint32_t row) {
        return dirRanks[*index.dirIndexOf(tree.entries[index.fileRef(row)].parent)];
    };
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
        case SortKey::Folder: {
            const uint32_t fa = folderRankOf(ra);
            const uint32_t fb = folderRankOf(rb);
            const int c = fa != fb ? cmp(fa, fb) : compareFolded(tree.names.get(a.name), tree.names.get(b.name));
            return spec.descending ? -c : c;
        }
        case SortKey::Owner:
        case SortKey::Group:
        case SortKey::Permissions: {
            if (a.mode == 0 || b.mode == 0) return cmp(a.mode == 0, b.mode == 0); // unknown last, ties by row
            auto value = [&](const DirEntry &e) -> uint32_t {
                if (spec.key == SortKey::Owner) return e.uid;
                if (spec.key == SortKey::Group) return e.gid;
                return e.mode & 07777u;
            };
            return spec.descending ? -cmp(value(a), value(b)) : cmp(value(a), value(b));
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
        // Owners, groups and modes use their own generator, so names and sizes stay as they were.
        std::mt19937_64 ownerRng(seed ^ 0x9e3779b97f4a7c15u);
        constexpr std::array<uint32_t, 4> kIds{0, 1000, 1001, 65534};
        constexpr std::array<uint16_t, 5> kModes{S_IFREG | 0644, S_IFREG | 0600, S_IFREG | 0755, S_IFREG | 04755, S_IFLNK | 0777};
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
                DirEntry &entry = entries[file(parent, name, size, minutes, links(rng), type)];
                entry.uid = kIds[ownerRng() % kIds.size()];
                entry.gid = kIds[ownerRng() % kIds.size()];
                entry.mode = ownerRng() % 20 == 0 ? 0 : kModes[ownerRng() % kModes.size()]; // 0: not stat'ed
                --filesLeft;
            }
        }
    }
};

// Folder order traps. Root children in this order: Root.txt, a-c/, Foo/, foo/, a/, after.txt.
// Directory indices: root 0, a-c 1, Foo 2, foo 3, a 4, a/b 5. Folder tree order: root, a, a/b, a-c, Foo, foo.
//   - a/b sorts before a-c, although whole paths compare '/' (0x2F) after '-' (0x2D).
//   - Foo and foo fold equal: Foo has the lower directory index, so Foo/z precedes foo/a.
//   - a/dup and a/DUP fold equal: row order decides in both directions.
struct FolderTree : Tree {
    EntryRef aDir, bDir;

    FolderTree()
        : Tree("/folders") {
        file(root, "Root.txt");
        file(dir(root, "a-c"), "c1");
        file(dir(root, "Foo"), "z");
        file(dir(root, "foo"), "a");
        aDir = dir(root, "a");
        file(aDir, "a1");
        file(aDir, "dup");
        file(aDir, "DUP");
        bDir = dir(aDir, "b");
        file(bDir, "b1");
        file(root, "after.txt");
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
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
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
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 42);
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

    CHECK(FileIndex::build(tree.entries, tree.names, index->fileRef(0), 1) == nullptr);
    CHECK(FileIndex::build(tree.entries, tree.names, kNoEntry, 1) == nullptr);
}

TEST_CASE("index: ranges on a random deep tree, including a nested root") {
    RandomTree tree(3000, 40000, 11);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    CHECK(index->dirCount() == 3000);
    CHECK(index->fileCount() == 40000);
    checkIndexAgainstTree(tree, *index);

    // An index built from a nested directory covers exactly that subtree.
    const EntryRef nested = index->dirRef(index->dirCount() / 3);
    const auto sub = FileIndex::build(tree.entries, tree.names, nested, 2);
    REQUIRE(sub);
    const FileIndex::DirRow &row = index->dir(index->dirCount() / 3);
    CHECK(sub->dirCount() == row.dirEnd - index->dirCount() / 3);
    CHECK(sub->fileCount() == row.fileEnd - row.fileBegin);
    checkIndexAgainstTree(tree, *sub);
}

TEST_CASE("index: folder ranks and dirOfFile on a small tree") {
    FolderTree tree;
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    REQUIRE(index->dirCount() == 6);
    checkIndexAgainstTree(tree, *index);
    // root, a-c, Foo, foo, a, a/b in preorder; root, a, a/b, a-c, Foo, foo in folder tree order.
    std::vector<uint32_t> ranks;
    for (uint32_t d = 0; d < index->dirCount(); ++d)
        ranks.push_back(index->dirRank(d));
    CHECK(ranks == std::vector<uint32_t>{0, 3, 4, 5, 1, 2});
    CHECK(ranks == referenceDirRanks(tree, *index));
    for (uint32_t row = 0; row < index->fileCount(); ++row)
        CHECK(index->dirOfFile(row) == *index->dirIndexOf(tree.entries[index->fileRef(row)].parent));

    // An index built from a nested directory ranks its own subtree from 0.
    const auto sub = FileIndex::build(tree.entries, tree.names, tree.aDir, 2);
    REQUIRE(sub);
    CHECK(sub->dirRank(0) == 0);
    CHECK(sub->dirRank(1) == 1);
}

TEST_CASE("index: folder ranks compare names past 8 bytes and skip empty directories") {
    Tree tree("/r");
    const EntryRef b = tree.dir(tree.root, "prefix00-b");
    tree.file(b, "in-b");
    tree.dir(tree.root, "empty1");
    const EntryRef a = tree.dir(tree.root, "PREFIX00-a");
    tree.dir(a, "empty2");
    tree.dir(tree.dir(a, "empty3"), "empty4");
    tree.file(a, "in-a");
    tree.dir(tree.root, "prefix00");
    tree.file(tree.root, "top");
    tree.dir(tree.root, "zz-empty");
    tree.dir(tree.root, "zz-empty-too"); // the last directories in preorder are empty
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    checkIndexAgainstTree(tree, *index);
    const std::vector<uint32_t> expected = referenceDirRanks(tree, *index);
    for (uint32_t d = 0; d < index->dirCount(); ++d)
        CHECK(index->dirRank(d) == expected[d]);
    // empty1 < prefix00 < PREFIX00-a (and its subtree) < prefix00-b < zz-empty < zz-empty-too.
    CHECK(index->dirRank(*index->dirIndexOf(tree.root)) == 0);
    CHECK(index->dirRank(*index->dirIndexOf(a)) == 3);
    CHECK(index->dirRank(*index->dirIndexOf(b)) == 7);
    for (uint32_t row = 0; row < index->fileCount(); ++row)
        CHECK(index->dirOfFile(row) == *index->dirIndexOf(tree.entries[index->fileRef(row)].parent));
}

TEST_CASE("index: folder ranks and dirOfFile on a random deep tree, including a nested root") {
    RandomTree tree(3000, 40000, 11);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const EntryRef nested = index->dirRef(index->dirCount() / 3);
    const auto sub = FileIndex::build(tree.entries, tree.names, nested, 2);
    REQUIRE(sub);
    for (const FileIndex *idx : {index.get(), sub.get()}) {
        const std::vector<uint32_t> expected = referenceDirRanks(tree, *idx);
        for (uint32_t d = 0; d < idx->dirCount(); ++d)
            REQUIRE(idx->dirRank(d) == expected[d]);
        for (uint32_t row = 0; row < idx->fileCount(); ++row)
            REQUIRE(idx->dirOfFile(row) == *idx->dirIndexOf(tree.entries[idx->fileRef(row)].parent));
    }
}

TEST_CASE("index: memoryBytes counts the folder ranks") {
    // With the directory count propagated, the directory rows and the lookup are reserved exactly; the
    // file rows keep at most 1024 spare rows (4 KiB), less than the 4 B of rank per directory here.
    constexpr uint32_t kDirs = 5000;
    Tree tree("/r");
    for (uint32_t i = 1; i < kDirs; ++i)
        tree.dir(tree.root, "d" + std::to_string(i));
    tree.entries[tree.root].dirCount = kDirs - 1;
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    REQUIRE(index->dirCount() == kDirs);
    CHECK(index->memoryBytes() >= sizeof(FileIndex) + size_t(kDirs) * (sizeof(FileIndex::DirRow) + 8 + sizeof(uint32_t)));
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
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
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
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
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
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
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

TEST_CASE("sort: owner, group and permissions by number, unknown last in both directions") {
    Tree tree("/owners");
    auto add = [&](std::string_view name, uint32_t uid, uint32_t gid, uint16_t mode) {
        DirEntry &entry = tree.entries[tree.file(tree.root, name)];
        entry.uid = uid;
        entry.gid = gid;
        entry.mode = mode;
    };
    add("a", 1000, 100, S_IFREG | 0644);
    add("b", 0, 0, 0); // not stat'ed: uid and gid 0 must not sort as root
    add("c", 0, 100, S_IFREG | 04755);
    add("d", 65534, 5, S_IFLNK | 0777); // type bits are ignored
    add("e", 1000, 5, S_IFREG | 0600);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    std::vector<uint32_t> all(index->fileCount());
    std::iota(all.begin(), all.end(), 0u);
    auto sorted = [&](SortKey key, bool descending) {
        std::vector<uint32_t> rows = all;
        QueryRequest request = makeRequest(tree, *index, 0, nullptr, 1);
        request.sort = {key, descending};
        REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
        std::string out;
        for (const uint32_t row : rows)
            out += tree.nameOf(index->fileRef(row));
        return out;
    };
    // Ties (a and e own 1000) keep row order in both directions.
    CHECK(sorted(SortKey::Owner, false) == "caedb");
    CHECK(sorted(SortKey::Owner, true) == "daecb");
    CHECK(sorted(SortKey::Group, false) == "deacb");
    CHECK(sorted(SortKey::Group, true) == "acdeb");
    // 0600 < 0644 < 0777 < 04755.
    CHECK(sorted(SortKey::Permissions, false) == "eadcb");
    CHECK(sorted(SortKey::Permissions, true) == "cdaeb");
}

TEST_CASE("sort: every key in both directions on the small tree") {
    RepoTree tree;
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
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
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    std::vector<uint32_t> rows{0, 1, 2, 3, 4, 5};
    QueryRequest request = makeRequest(tree, *index, 0, nullptr, 1);
    request.sort = {SortKey::Name, false};
    REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
    CHECK(rows == std::vector<uint32_t>{4, 2, 1, 3, 5, 0});
    request.sort = {SortKey::Name, true};
    REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
    CHECK(rows == std::vector<uint32_t>{0, 5, 1, 3, 2, 4});
}

TEST_CASE("sort: Folder in both directions on the small tree and from a nested root") {
    FolderTree tree;
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    auto sorted = [&](uint32_t rootDir, bool descending) {
        const FileIndex::RowRange range = index->rowsUnder(rootDir, ListMode::Files);
        std::vector<uint32_t> rows(range.size());
        std::iota(rows.rbegin(), rows.rend(), range.begin); // input order must not matter
        QueryRequest request = makeRequest(tree, *index, rootDir, nullptr, 1);
        request.sort = {SortKey::Folder, descending};
        REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
        REQUIRE(rows == referenceSort(tree, *index, rows, request.sort));
        // The query runner applies the sort spec too.
        REQUIRE(runFileQuery(request).rows == rows);
        std::vector<std::string> out;
        for (const uint32_t row : rows)
            out.push_back(tree.relativePath(index->fileRef(row), index->dirRef(rootDir)));
        return out;
    };
    using V = std::vector<std::string>;
    // Root files first, a/b before a-c, Foo/z before foo/a; dup and DUP keep row order in both directions.
    CHECK(sorted(0, false) == V{"after.txt", "Root.txt", "a/a1", "a/dup", "a/DUP", "a/b/b1", "a-c/c1", "Foo/z", "foo/a"});
    CHECK(sorted(0, true) == V{"foo/a", "Foo/z", "a-c/c1", "a/b/b1", "a/dup", "a/DUP", "a/a1", "Root.txt", "after.txt"});
    const uint32_t a = *index->dirIndexOf(tree.aDir);
    CHECK(sorted(a, false) == V{"a1", "dup", "DUP", "b/b1"});
    CHECK(sorted(a, true) == V{"b/b1", "dup", "DUP", "a1"});
}

TEST_CASE("sort: Folder names that agree on the first 4 folded bytes") {
    Tree tree("/r");
    tree.file(tree.root, "abcdX");
    tree.file(tree.root, "ABCDa");
    tree.file(tree.root, "abcd");
    tree.file(tree.root, "abc");
    tree.file(tree.root, "abcdY");
    tree.file(tree.root, "ABCDY"); // folds equal to row 4: row order decides
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    std::vector<uint32_t> rows{0, 1, 2, 3, 4, 5};
    QueryRequest request = makeRequest(tree, *index, 0, nullptr, 1);
    request.sort = {SortKey::Folder, false};
    REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
    CHECK(rows == std::vector<uint32_t>{3, 2, 1, 0, 4, 5});
    request.sort = {SortKey::Folder, true};
    REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
    CHECK(rows == std::vector<uint32_t>{4, 5, 0, 1, 2, 3});
}

TEST_CASE("sort: Folder matches a path-order reference on preorder input, after a Size sort and on sparse hits") {
    RandomTree tree(20000, 300000, 4);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const ParsedQuery sparse = parseFileQuery("zq");
    uint32_t nested = 1; // the largest subtree below the root
    for (uint32_t d = 1; d < index->dirCount(); ++d)
        if (index->rowsUnder(d, ListMode::Files).size() > index->rowsUnder(nested, ListMode::Files).size()) nested = d;
    REQUIRE(index->rowsUnder(nested, ListMode::Files).size() < index->fileCount());
    for (const uint32_t rootDir : {0u, nested}) {
        const FileIndex::RowRange range = index->rowsUnder(rootDir, ListMode::Files);
        std::vector<uint32_t> preorder(range.size());
        std::iota(preorder.begin(), preorder.end(), range.begin);
        const std::vector<uint32_t> hits = referenceFilter(tree, *index, rootDir, sparse.query);
        CAPTURE(rootDir);
        CAPTURE(preorder.size());
        CAPTURE(hits.size());
        REQUIRE(preorder.size() > 40000); // several sort blocks
        REQUIRE(hits.size() * 4 < preorder.size());
        REQUIRE(hits.size() > 100);
        for (const bool descending : {false, true}) {
            CAPTURE(descending);
            const SortSpec folder{SortKey::Folder, descending};
            const std::vector<uint32_t> expected = referenceSort(tree, *index, preorder, folder);
            const std::vector<uint32_t> expectedHits = referenceSort(tree, *index, hits, folder);
            for (const int threads : {1, 8}) {
                CAPTURE(threads);
                QueryRequest request = makeRequest(tree, *index, rootDir, nullptr, threads);
                request.sort = folder;
                std::vector<uint32_t> rows = preorder;
                REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
                REQUIRE(rows == expected);

                // The window's default order is Size: re-sorting from it sees rows out of preorder.
                rows = preorder;
                request.sort = {SortKey::Size, true};
                REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
                request.sort = folder;
                REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
                REQUIRE(rows == expected);

                // Filter hits arrive in preorder with gaps of many directories.
                request.query = &sparse.query;
                REQUIRE(runFileQuery(request).rows == expectedHits);
            }
        }
    }
}

TEST_CASE("sort: multi-block merge sort matches a reference for every key, 1 and N threads") {
    for (const bool wide : {false, true}) {
        CAPTURE(wide);
        RandomTree tree(20000, 300000, wide ? 5 : 4, wide);
        const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
        REQUIRE(index);
        const ParsedQuery parsed = parseFileQuery("a");
        const std::vector<uint32_t> filtered = referenceFilter(tree, *index, 0, parsed.query);
        REQUIRE(filtered.size() > 40000);
        for (const SortKey key : {SortKey::Size,
                                  SortKey::Modified,
                                  SortKey::Links,
                                  SortKey::Name,
                                  SortKey::Owner,
                                  SortKey::Group,
                                  SortKey::Permissions,
                                  SortKey::Folder,
                                  SortKey::None}) {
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

    CHECK(FileIndex::build(tree.entries, tree.names, tree.root, 1, stale) == nullptr);
    RepoTree small; // fewer directories than one check interval
    CHECK(FileIndex::build(small.entries, small.names, small.root, 1, stale) == nullptr);
    CHECK(FileIndex::build(small.entries, small.names, small.root, 1, live) != nullptr);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1, live);
    REQUIRE(index);
    checkIndexAgainstTree(tree, *index);

    const ParsedQuery parsed = parseFileQuery("a");
    for (const SortKey key : {SortKey::None, SortKey::Size, SortKey::Name, SortKey::Folder}) {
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
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const uint32_t core = *index->dirIndexOf(tree.core); // two files
    const uint32_t mnt = *index->dirIndexOf(tree.mnt);   // no files
    const std::atomic<uint64_t> current{1};
    const CancelTicket stale{&current, 0};

    const ParsedQuery fileindex = parseFileQuery("fileindex"); // matches exactly one row under core
    const ParsedQuery none = parseFileQuery("nothing-matches");
    for (const FileQuery *query : {&fileindex.query, static_cast<const FileQuery *>(nullptr), &none.query}) {
        for (const uint32_t rootDir : {core, mnt}) {
            for (const SortKey key : {SortKey::None, SortKey::Size, SortKey::Name, SortKey::Folder}) {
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
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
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
        for (const SortKey key : {SortKey::Name, SortKey::Size, SortKey::Folder}) {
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

TEST_CASE("cancellation: a ticket bumped during the folder rank pass stops a wide, shallow build") {
    // One directory with 300 K subdirectories: the rank pass sorts all their names and dominates the build.
    constexpr uint32_t kDirs = 300'000;
    Tree tree("/wide");
    std::mt19937_64 rng(21);
    for (uint32_t i = 0; i < kDirs; ++i)
        tree.dir(tree.root, randomName(rng));
    tree.entries[tree.root].dirCount = kDirs;
    using Clock = std::chrono::steady_clock;
    using Micros = std::chrono::microseconds;

    std::atomic<uint64_t> never{0};
    auto fullTime = Micros::max();
    for (int rep = 0; rep < 2; ++rep) {
        const auto start = Clock::now();
        REQUIRE(FileIndex::build(tree.entries, tree.names, tree.root, 1, CancelTicket{&never, 0}));
        fullTime = std::min(fullTime, std::chrono::duration_cast<Micros>(Clock::now() - start));
    }
    MESSAGE("wide build full run " << fullTime.count() << " us");
    REQUIRE(fullTime.count() > 2000);

    // Bumps at 50 % .. 80 % land in the rank pass. An unpolled stretch there would leave at least the
    // remaining 20 % of the run, twice the bound.
    const Micros bound = fullTime / 10 + Micros(5000);
    for (const int percent : {50, 65, 80}) {
        CAPTURE(percent);
        std::atomic<uint64_t> current{0};
        std::unique_ptr<FileIndex> built;
        Clock::time_point bumpedAt;
        Clock::time_point finishedAt;
        {
            std::jthread job([&] {
                built = FileIndex::build(tree.entries, tree.names, tree.root, 1, CancelTicket{&current, 0});
                finishedAt = Clock::now();
            });
            std::this_thread::sleep_for(fullTime * percent / 100);
            bumpedAt = Clock::now();
            current.fetch_add(1, std::memory_order_relaxed);
        }
        CHECK(built == nullptr);
        const auto latency = std::chrono::duration_cast<Micros>(finishedAt - bumpedAt);
        MESSAGE("bumped at " << percent << " %: returned after " << latency.count() << " us");
        CHECK(latency < bound);
    }
}

// --- ranking -------------------------------------------------------------------------------------------

namespace {

// Independent reference for the hit class. Inputs are already folded.
TermHit::Kind referenceKind(std::string_view t, const std::string &folder, const std::string &name) {
    const std::string path = folder.empty() ? name : folder + "/" + name;
    if (path.find(t) == std::string::npos) return TermHit::Kind::None;
    if (t.back() == '/') return TermHit::Kind::Folder;
    const size_t nameStart = path.size() - name.size();
    const size_t slash = t.rfind('/');
    if (slash != std::string_view::npos) {
        bool inName = false;
        for (size_t p = path.find(t); p != std::string::npos; p = path.find(t, p + 1))
            inName = inName || p + t.size() > nameStart;
        if (!inName) return TermHit::Kind::Folder;
        return name == t.substr(slash + 1) ? TermHit::Kind::Exact : TermHit::Kind::Contains;
    }
    if (name.find(t) == std::string::npos) return TermHit::Kind::Folder;
    if (name == t || name == "." + std::string(t)) return TermHit::Kind::Exact;
    if (t.front() == '.') {
        static const std::regex numericSuffixes(R"((\.[0-9]+)*)");
        for (size_t p = name.find(t); p != std::string::npos; p = name.find(t, p + 1))
            if (std::regex_match(name.substr(p + t.size()), numericSuffixes)) return TermHit::Kind::Exact;
    }
    return TermHit::Kind::Contains;
}

MatchTier referenceTier(const std::vector<TermHit::Kind> &kinds) {
    const auto inName = std::count_if(kinds.begin(), kinds.end(), [](TermHit::Kind k) {
        return k == TermHit::Kind::Contains || k == TermHit::Kind::Exact;
    });
    const auto exact = std::count(kinds.begin(), kinds.end(), TermHit::Kind::Exact);
    if (inName == 0) return MatchTier::ViaFolders;
    if (exact == static_cast<std::ptrdiff_t>(kinds.size())) return MatchTier::NameIs;
    return inName == static_cast<std::ptrdiff_t>(kinds.size()) ? MatchTier::NameContains : MatchTier::SomeInName;
}

std::string folderOf(const Tree &tree, const FileIndex &index, uint32_t rootDir, uint32_t row) {
    return tree.relativePath(tree.entries[index.fileRef(row)].parent, index.dirRef(rootDir));
}

QueryResult rankedQuery(const Tree &tree,
                        const FileIndex &index,
                        uint32_t rootDir,
                        const FileQuery &query,
                        int threads,
                        SortSpec sort = {SortKey::None, false}) {
    QueryRequest request = makeRequest(tree, index, rootDir, &query, threads);
    request.rankMatches = true;
    request.sort = sort;
    QueryResult result = runFileQuery(request);
    REQUIRE_FALSE(result.cancelled);
    REQUIRE_FALSE(result.invalid);
    return result;
}

// Tier of the file at relPath in a ranked result: from nameHitTiers, or T3 for a row outside H.
std::optional<MatchTier> tierAt(const Tree &tree, const FileIndex &index, const QueryResult &result, std::string_view relPath) {
    for (const uint32_t row : result.rows) {
        if (tree.relativePath(index.fileRef(row), tree.root) != relPath) continue;
        const auto it = std::find(result.ranking.nameHits.begin(), result.ranking.nameHits.end(), row);
        if (it == result.ranking.nameHits.end()) return MatchTier::ViaFolders;
        return static_cast<MatchTier>(result.ranking.nameHitTiers[static_cast<size_t>(it - result.ranking.nameHits.begin())]);
    }
    return std::nullopt;
}

// A projects folder with build output next to the sources.
struct ProjectsTree : Tree {
    ProjectsTree()
        : Tree("/home/user/projects") {
        const EntryRef ldirstat = dir(root, "ldirstat");
        file(ldirstat, "ldirstat.png", 20'000, 100);
        file(ldirstat, ".bashrc", 100, 110);
        const EntryRef build = dir(ldirstat, "build");
        file(build, "LDirStat", 1'600'000, 300);
        file(build, "build.ninja", 400'000, 200);
        const EntryRef cmake = dir(build, "CMakeFiles");
        file(cmake, "main.cpp.o", 900'000, 250);
        const EntryRef lib = dir(build, "lib");
        file(lib, "libKF6BreezeIcons.so.6", 18'500'000, 50);
        file(lib, "libfoo.so.6.11.2", 3'000'000, 60);
        file(lib, "ld.so.conf", 10, 70);
        const EntryRef buildd = dir(ldirstat, "buildd");
        file(buildd, "LDirStat", 8'400'000, 400);
        const EntryRef dist = dir(ldirstat, "dist");
        file(dist, "LDirStat-0.6.2-x86_64.AppImage", 62'800'000, 500);
        const EntryRef docs = dir(ldirstat, "docs");
        file(docs, "README.md", 5'000, 10);
        const EntryRef src = dir(ldirstat, "src");
        file(src, "main.cpp", 3'000, 20);
    }
};

// Random tree whose names are joined from a few tokens, so exact names, dotfiles and numeric suffixes
// ("lib.so.1.22", ".so", "a") are common.
struct TokenTree : Tree {
    TokenTree(uint32_t dirCount, uint32_t fileCount, uint64_t seed)
        : Tree("/token/root") {
        static constexpr std::array<std::string_view, 12>
            kTokens{"a", "b", "lib", "so", ".so", ".1", ".22", ".x", "-", "ab", ".", "A"};
        std::mt19937_64 rng(seed);
        auto name = [&] {
            std::string out;
            for (uint64_t n = 1 + rng() % 4; n > 0; --n)
                out += kTokens[rng() % kTokens.size()];
            return out;
        };
        std::vector<EntryRef> dirs{root};
        for (uint32_t i = 0; i < dirCount + fileCount; ++i) {
            const EntryRef parent = dirs[static_cast<size_t>(rng() % dirs.size())];
            if (i < dirCount)
                dirs.push_back(dir(parent, name()));
            else
                file(parent, name(), (rng() % 64) * 4096, 1 + static_cast<uint32_t>(rng() % 1000));
        }
    }
};

std::vector<std::string> pathsOf(const Tree &tree, const FileIndex &index, const std::vector<uint32_t> &rows) {
    std::vector<std::string> out;
    for (const uint32_t row : rows)
        out.push_back(tree.relativePath(index.fileRef(row), tree.root));
    return out;
}

} // namespace

namespace {

void checkRankingAgainstBruteForce(const Tree &tree, const std::vector<std::string> &queries) {
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    for (const uint32_t rootDir : {0u, index->dirCount() / 3}) {
        for (const std::string &text : queries) {
            CAPTURE(rootDir);
            CAPTURE(text);
            const ParsedQuery parsed = parseFileQuery(text);
            const std::vector<uint32_t> matched = referenceFilter(tree, *index, rootDir, parsed.query);

            MatchRanking expected;
            for (const uint32_t row : matched) {
                const std::string folder = folderOf(tree, *index, rootDir, row);
                const std::string name(tree.nameOf(index->fileRef(row)));
                const std::string path = folded(folder.empty() ? name : folder + "/" + name);
                const size_t nameStart = path.size() - name.size();
                std::array<TermHit, kMaxTextTerms> hits{};
                const MatchTier tier = classifyFileRow(parsed.query, folder, name, hits);

                std::vector<TermHit::Kind> kinds;
                for (size_t t = 0; t < parsed.query.terms.size(); ++t) {
                    const std::string_view term = parsed.query.terms[t].text;
                    kinds.push_back(referenceKind(term, folded(folder), folded(name)));
                    REQUIRE(hits[t].kind == kinds.back());
                    // Spans point at the term, in the name (or reaching into it) and in the folder part.
                    if (hits[t].inName()) {
                        REQUIRE(path.substr(hits[t].name.begin, hits[t].name.end - hits[t].name.begin) == term);
                        REQUIRE(hits[t].name.end > nameStart);
                    }
                    if (!hits[t].folder.empty()) {
                        REQUIRE(path.substr(hits[t].folder.begin, hits[t].folder.end - hits[t].folder.begin) == term);
                        REQUIRE(hits[t].folder.end <= nameStart);
                    }
                }
                REQUIRE(tier == referenceTier(kinds));
                ++expected.tierCount[static_cast<size_t>(tier)];
                if (tier == MatchTier::ViaFolders) continue;
                expected.nameHits.push_back(row);
                expected.nameHitTiers.push_back(static_cast<uint8_t>(tier));
            }

            for (const int threads : {1, 3, 8}) {
                CAPTURE(threads);
                const QueryResult result = rankedQuery(tree, *index, rootDir, parsed.query, threads);
                REQUIRE(result.rows == matched);
                REQUIRE(result.ranking.nameHits == expected.nameHits);
                REQUIRE(result.ranking.nameHitTiers == expected.nameHitTiers);
                if (parsed.query.empty()) {
                    REQUIRE(result.ranking.tierCount == std::array<uint32_t, kMatchTierCount>{});
                } else {
                    REQUIRE(result.ranking.tierCount == expected.tierCount);
                }
            }
        }
    }
}

} // namespace

TEST_CASE("ranking: classifyFileRow and the runner's tiers match a brute-force classification, 1 and N threads") {
    SUBCASE("random names") {
        const RandomTree tree(3000, 40000, 11);
        checkRankingAgainstBruteForce(
            tree,
            {"a", "zq", ".1", ".a", "a.", "-", "c/", "/c", "a/b", "b/a", "x y", "a b c", "common-prefix", "/", ".0 a"});
    }
    SUBCASE("names from tokens") {
        const TokenTree tree(2000, 40000, 5);
        checkRankingAgainstBruteForce(
            tree,
            {"a", "lib", ".so", ".1", ".so.1", "so", ".", "ab", "-a", "a/", "/a", "b/lib", "so/a.so", "lib .so", "a b"});
    }
}

TEST_CASE("ranking: match classes and tiers on a projects tree") {
    ProjectsTree tree;
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    auto tier = [&](std::string_view query, std::string_view relPath) {
        const ParsedQuery parsed = parseFileQuery(query);
        return tierAt(tree, *index, rankedQuery(tree, *index, 0, parsed.query, 1), relPath);
    };
    auto kind = [&](std::string_view query, std::string_view folder, std::string_view name) {
        const ParsedQuery parsed = parseFileQuery(query);
        std::array<TermHit, kMaxTextTerms> hits{};
        classifyFileRow(parsed.query, folder, name, hits);
        return hits[0].kind;
    };

    // A file named exactly like the term (case folded) is T0; a stem match is only C.
    CHECK(tier("ldirstat", "ldirstat/build/LDirStat") == MatchTier::NameIs);
    CHECK(tier("ldirstat", "ldirstat/buildd/LDirStat") == MatchTier::NameIs);
    CHECK(tier("ldirstat", "ldirstat/ldirstat.png") == MatchTier::NameContains);
    CHECK(kind("ldirstat", "ldirstat", "ldirstat.png") == TermHit::Kind::Contains);
    CHECK(tier("ldirstat", "ldirstat/dist/LDirStat-0.6.2-x86_64.AppImage") == MatchTier::NameContains);
    CHECK(tier("ldirstat", "ldirstat/docs/README.md") == MatchTier::ViaFolders);
    CHECK(tier("bashrc", "ldirstat/.bashrc") == MatchTier::NameIs); // a dotfile

    // A term that matches only a folder is T3, also when it ends in '/'.
    CHECK(tier("docs", "ldirstat/docs/README.md") == MatchTier::ViaFolders);
    CHECK(tier("docs/", "ldirstat/docs/README.md") == MatchTier::ViaFolders);
    CHECK(tier("build", "ldirstat/build/LDirStat") == MatchTier::ViaFolders);
    CHECK(tier("build", "ldirstat/build/build.ninja") == MatchTier::NameContains);
    CHECK(tier("build/", "ldirstat/build/build.ninja") == MatchTier::ViaFolders);

    // Dot terms: an occurrence at the end, or followed only by numeric suffixes, is E.
    CHECK(tier(".so.6", "ldirstat/build/lib/libKF6BreezeIcons.so.6") == MatchTier::NameIs);
    CHECK(tier(".so.6", "ldirstat/build/lib/libfoo.so.6.11.2") == MatchTier::NameIs);
    CHECK(tier(".so", "ldirstat/build/lib/libfoo.so.6.11.2") == MatchTier::NameIs);
    CHECK(tier(".so", "ldirstat/build/lib/ld.so.conf") == MatchTier::NameContains);
    CHECK(tier(".cpp", "ldirstat/src/main.cpp") == MatchTier::NameIs);
    CHECK(tier(".cpp", "ldirstat/build/CMakeFiles/main.cpp.o") == MatchTier::NameContains);
    CHECK(kind(".cpp", "src", "a.cpp.19FF.idx") == TermHit::Kind::Contains);
    CHECK(kind(".log", "", "app.log.1") == TermHit::Kind::Exact);
    CHECK(kind(".log", "", "app.log.") == TermHit::Kind::Contains);

    // Slash terms: E when the part after the last '/' is the whole name, C when it reaches into the name.
    CHECK(tier("build/ldirstat", "ldirstat/build/LDirStat") == MatchTier::NameIs);
    CHECK(tier("d/ldir", "ldirstat/buildd/LDirStat") == MatchTier::NameContains);
    CHECK(tier("ldirstat/build", "ldirstat/build/LDirStat") == MatchTier::ViaFolders);
    CHECK(kind("core/opus.h", "core/opus.h", "opus.h") == TermHit::Kind::Folder); // only the folder holds it

    // Multi-term: every word E, every word in the name, some words in the name.
    CHECK(tier("ldirstat build", "ldirstat/build/LDirStat") == MatchTier::SomeInName);
    CHECK(tier("ldirstat build", "ldirstat/build/build.ninja") == MatchTier::SomeInName);
    CHECK(tier("ldirstat build", "ldirstat/docs/README.md") == std::nullopt);
    CHECK(tier("main .cpp", "ldirstat/src/main.cpp") == MatchTier::NameContains);
    CHECK(tier("ldirstat build/ldirstat", "ldirstat/build/LDirStat") == MatchTier::NameIs);
    CHECK(tier("ldirstat docs", "ldirstat/docs/README.md") == MatchTier::ViaFolders);

    // Highlight spans are byte offsets in folder + "/" + name, valid for the unfolded text too.
    const ParsedQuery parsed = parseFileQuery("LDIR build/");
    std::array<TermHit, kMaxTextTerms> hits{};
    CHECK(classifyFileRow(parsed.query, "ldirstat/build", "LDirStat", hits) == MatchTier::SomeInName);
    CHECK(hits[0].kind == TermHit::Kind::Contains);
    CHECK(hits[0].name.begin == 15);
    CHECK(hits[0].name.end == 19);
    CHECK(hits[0].folder.begin == 0);
    CHECK(hits[0].folder.end == 4);
    CHECK(hits[1].kind == TermHit::Kind::Folder);
    CHECK(hits[1].name.empty());
    CHECK(hits[1].folder.begin == 9);
    CHECK(hits[1].folder.end == 15);
}

TEST_CASE("ranking: off returns today's rows and no ranking; on matches the same rows in every order") {
    RandomTree tree(30000, 400000, 3);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);

    for (const std::string text : {"", "a", "zq", "common-prefix", "/C", "a/b", "x y", ".1 -", "c/", "nomatchhere"}) {
        CAPTURE(text);
        const ParsedQuery parsed = parseFileQuery(text);
        const std::vector<uint32_t> expected = referenceFilter(tree, *index, 0, parsed.query);
        for (const int threads : {1, 8}) {
            CAPTURE(threads);
            for (const SortSpec sort :
                 {SortSpec{SortKey::None, false}, SortSpec{SortKey::Size, true}, SortSpec{SortKey::Name, false}}) {
                QueryRequest request = makeRequest(tree, *index, 0, &parsed.query, threads);
                request.sort = sort;
                const QueryResult off = runFileQuery(request);
                REQUIRE_FALSE(off.cancelled);
                CHECK(off.ranking.nameHits.empty());
                CHECK(off.ranking.nameHitTiers.empty());
                CHECK(off.ranking.tierCount == std::array<uint32_t, kMatchTierCount>{});
                if (sort.key == SortKey::None) {
                    REQUIRE(off.rows == expected);
                }

                request.rankMatches = true;
                const QueryResult on = runFileQuery(request);
                REQUIRE_FALSE(on.cancelled);
                REQUIRE(on.rows == off.rows);
                const auto &counts = on.ranking.tierCount;
                if (!parsed.query.empty()) CHECK(std::accumulate(counts.begin(), counts.end(), size_t(0)) == on.rows.size());
                CHECK(std::is_sorted(on.ranking.nameHits.begin(), on.ranking.nameHits.end())); // preorder
            }
        }
    }

    // A ranked job with a stale ticket is cancelled and returns no ranking.
    const std::atomic<uint64_t> current{1};
    const ParsedQuery parsed = parseFileQuery("a");
    QueryRequest request = makeRequest(tree, *index, 0, &parsed.query, 4);
    request.rankMatches = true;
    request.cancel = CancelTicket{&current, 0};
    const QueryResult stale = runFileQuery(request);
    CHECK(stale.cancelled);
    CHECK(stale.ranking.nameHits.empty());
    CHECK(selectStrip(rankedQuery(tree, *index, 0, parsed.query, 1).ranking, request).empty());
}

TEST_CASE("strip: selectStrip orders by (tier, sort column, row) for every key in both directions") {
    RandomTree tree(30000, 400000, 3);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);

    for (const std::string text : {"a", "a b", ".1", "x/"}) {
        CAPTURE(text);
        const ParsedQuery parsed = parseFileQuery(text);
        const QueryResult result = rankedQuery(tree, *index, 0, parsed.query, 8);
        const MatchRanking &ranking = result.ranking;
        for (const SortKey key : {SortKey::None,
                                  SortKey::Size,
                                  SortKey::Name,
                                  SortKey::Modified,
                                  SortKey::Links,
                                  SortKey::Owner,
                                  SortKey::Group,
                                  SortKey::Permissions,
                                  SortKey::Folder}) {
            for (const bool descending : {false, true}) {
                CAPTURE(static_cast<int>(key));
                CAPTURE(descending);
                const SortSpec sort{key, descending};
                // Brute force: H in column order (ties by row), then stably by tier.
                std::vector<uint32_t> expected = referenceSort(tree, *index, ranking.nameHits, sort);
                std::unordered_map<uint32_t, uint8_t> tierOfRow;
                for (size_t i = 0; i < ranking.nameHits.size(); ++i)
                    tierOfRow[ranking.nameHits[i]] = ranking.nameHitTiers[i];
                std::stable_sort(expected.begin(), expected.end(), [&](uint32_t a, uint32_t b) {
                    return tierOfRow[a] < tierOfRow[b];
                });

                for (const size_t k : {size_t(1), kStripSize, size_t(12)}) {
                    for (const int threads : {1, 8}) {
                        QueryRequest request = makeRequest(tree, *index, 0, &parsed.query, threads);
                        request.sort = sort;
                        const std::vector<uint32_t> strip = selectStrip(ranking, request, k);
                        const size_t n = std::min(k, expected.size());
                        REQUIRE(strip
                                == std::vector<uint32_t>(expected.begin(), expected.begin() + static_cast<std::ptrdiff_t>(n)));
                    }
                }
            }
        }
    }

    // The projects tree: the files named exactly LDirStat lead, then the column decides.
    ProjectsTree projects;
    const auto projectsIndex = FileIndex::build(projects.entries, projects.names, projects.root, 1);
    REQUIRE(projectsIndex);
    const ParsedQuery ldirstat = parseFileQuery("ldirstat");
    const QueryResult result = rankedQuery(projects, *projectsIndex, 0, ldirstat.query, 1);
    auto strip = [&](SortSpec sort) {
        QueryRequest request = makeRequest(projects, *projectsIndex, 0, &ldirstat.query, 1);
        request.sort = sort;
        return pathsOf(projects, *projectsIndex, selectStrip(result.ranking, request));
    };
    using V = std::vector<std::string>;
    CHECK(strip({SortKey::Size, true})
          == V{"ldirstat/buildd/LDirStat",
               "ldirstat/build/LDirStat",
               "ldirstat/dist/LDirStat-0.6.2-x86_64.AppImage",
               "ldirstat/ldirstat.png"});
    CHECK(strip({SortKey::Size, false})
          == V{"ldirstat/build/LDirStat",
               "ldirstat/buildd/LDirStat",
               "ldirstat/ldirstat.png",
               "ldirstat/dist/LDirStat-0.6.2-x86_64.AppImage"});
    CHECK(strip({SortKey::Name, false})
          == V{"ldirstat/build/LDirStat",
               "ldirstat/buildd/LDirStat",
               "ldirstat/dist/LDirStat-0.6.2-x86_64.AppImage",
               "ldirstat/ldirstat.png"});
    CHECK(strip({SortKey::Name, true})
          == V{"ldirstat/build/LDirStat",
               "ldirstat/buildd/LDirStat",
               "ldirstat/ldirstat.png",
               "ldirstat/dist/LDirStat-0.6.2-x86_64.AppImage"});
}

TEST_CASE("strip: Folder order compares names from byte 4 and keeps the row tie-break") {
    Tree tree("/r");
    const EntryRef sub = tree.dir(tree.root, "sub");
    tree.file(sub, "abcdX");
    tree.file(sub, "ABCDa");
    tree.file(sub, "abcdY");
    tree.file(sub, "ABCDY");          // folds equal to abcdY
    tree.file(tree.root, "abcd-top"); // the root folder ranks first
    tree.file(tree.dir(tree.root, "other"), "abcd");
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const ParsedQuery parsed = parseFileQuery("abcd");
    const QueryResult result = rankedQuery(tree, *index, 0, parsed.query, 1);
    auto strip = [&](bool descending) {
        QueryRequest request = makeRequest(tree, *index, 0, &parsed.query, 1);
        request.sort = {SortKey::Folder, descending};
        return pathsOf(tree, *index, selectStrip(result.ranking, request, 12));
    };
    using V = std::vector<std::string>;
    // other/abcd is the only exact name (tier NameIs), so it leads in both directions.
    CHECK(strip(false) == V{"other/abcd", "abcd-top", "sub/ABCDa", "sub/abcdX", "sub/abcdY", "sub/ABCDY"});
    CHECK(strip(true) == V{"other/abcd", "sub/abcdY", "sub/ABCDY", "sub/abcdX", "sub/ABCDa", "abcd-top"});
}

TEST_CASE("strip: shown only for mixed tiers that do not repeat the head of the main list") {
    MatchRanking ranking;
    const std::vector<uint32_t> main{7, 3, 9, 1};
    ranking.tierCount = {2, 0, 0, 2};
    CHECK(stripVisible(ranking, main, std::vector<uint32_t>{3, 7}));
    CHECK_FALSE(stripVisible(ranking, main, std::vector<uint32_t>{7, 3})); // the first rows again
    CHECK_FALSE(stripVisible(ranking, main, std::vector<uint32_t>{}));
    CHECK(stripVisible(ranking, std::vector<uint32_t>{7}, std::vector<uint32_t>{7, 3}));
    ranking.tierCount = {4, 0, 0, 0}; // one tier only
    CHECK_FALSE(stripVisible(ranking, main, std::vector<uint32_t>{3, 7}));
    ranking.tierCount = {0, 0, 0, 4};
    CHECK_FALSE(stripVisible(ranking, main, std::vector<uint32_t>{3, 7}));

    ProjectsTree tree;
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    auto visible = [&](std::string_view text, SortSpec sort) {
        const ParsedQuery parsed = parseFileQuery(text);
        const QueryResult result = rankedQuery(tree, *index, 0, parsed.query, 1, sort);
        QueryRequest request = makeRequest(tree, *index, 0, &parsed.query, 1);
        request.sort = sort;
        return stripVisible(result.ranking, result.rows, selectStrip(result.ranking, request));
    };
    const SortSpec bySize{SortKey::Size, true};
    CHECK(visible("ldirstat", bySize));                 // T0, T1 and T3; the AppImage leads the list
    CHECK(visible("ldirstat", {SortKey::Name, false})); // ".bashrc" leads the list
    CHECK_FALSE(visible("docs", bySize));               // folder matches only
    CHECK_FALSE(visible("ldirstat/", bySize));          // folder matches only
    CHECK_FALSE(visible(".appimage", bySize));          // one T0 row
    CHECK_FALSE(visible("lib", bySize));                // T1 libraries are also the largest rows
    CHECK(visible("lib", {SortKey::Size, false}));      // ld.so.conf (T3, 10 B) leads ascending
}
