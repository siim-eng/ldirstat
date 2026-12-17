#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <future>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <regex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sys/stat.h>

#include "direntrystore.h"
#include "filecategorizer.h"
#include "filelist/fileindex.h"
#include "filelist/filematch.h"
#include "filelist/fileparallel.h"
#include "filelist/filequery.h"
#include "filelist/filequeryrunner.h"
#include "filelist/filestrip.h"
#include "modifiedtimehistogram.h"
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
        if (type == EntryType::File) entry.fileType = FileCategorizer::categorize(name);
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

bool referenceMatchesEntry(const DirEntry &entry, const FileQuery &query) {
    if (!query.hasEntryFilter()) return true;
    if (!entry.isFile()) return false;
    if (query.modifiedTime.has_value()) {
        const uint32_t m = entry.modifiedMinutes();
        if (m == 0 || m < query.modifiedTime->minMinutes || m > query.modifiedTime->maxMinutes) return false;
    }
    switch (query.typeFilter.kind) {
    case TypeFilter::Kind::None: break;
    case TypeFilter::Kind::Category:
        if (FileCategorizer::categoryForType(entry.fileType) != query.typeFilter.category) return false;
        break;
    case TypeFilter::Kind::FileType:
        if (entry.fileType != query.typeFilter.fileType) return false;
        break;
    }
    return true;
}

// Brute force: every file under rootDir matching the entry filter and containing every text token in its folded relative path.
std::vector<uint32_t> referenceFilter(const Tree &tree, const FileIndex &index, uint32_t rootDir, const FileQuery &query) {
    std::vector<uint32_t> rows;
    const FileIndex::RowRange range = index.rowsUnder(rootDir, ListMode::Files);
    for (uint32_t row = range.begin; row < range.end; ++row) {
        const EntryRef ref = index.fileRef(row);
        if (!referenceMatchesEntry(tree.entries[ref], query)) continue;
        if (!query.terms.empty()) {
            const std::string path = folded(tree.relativePath(ref, index.dirRef(rootDir)));
            const bool all = std::all_of(query.terms.begin(), query.terms.end(), [&](const QueryTerm &term) {
                return path.find(term.text) != std::string::npos;
            });
            if (!all) continue;
        }
        rows.push_back(row);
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

TEST_CASE("index: mounted subtree with interleaved files, low counts and trailing empty directories") {
    Tree tree("/r");
    const EntryRef first = tree.file(tree.root, "first");
    const EntryRef mount = tree.add(tree.root, "mnt", EntryType::MountPoint);
    const EntryRef link = tree.add(tree.root, "link", EntryType::Symlink);
    const EntryRef fifo = tree.add(mount, "fifo", EntryType::Other);

    // Allocate the nested directory on page 2. Its ref and the root's ref agree in the low 16 bits.
    const auto rootCursor = tree.entryCursor;
    tree.entryCursor = tree.entries.allocateAppendCursor();
    const EntryRef empty = tree.dir(tree.root, "empty");
    tree.entryCursor = tree.entries.allocateAppendCursor();
    const EntryRef nested = tree.dir(mount, "nested");
    const EntryRef leaf = tree.file(nested, "leaf");
    tree.entryCursor = rootCursor;
    const EntryRef last = tree.file(mount, "last");
    const EntryRef tail = tree.dir(tree.root, "tail");
    tree.entries[tree.root].dirCount = 1;
    tree.entries[tree.root].fileCount = 1;

    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const std::array files{first, link, fifo, last, leaf};
    const std::array<uint32_t, 5> parents{0, 0, 1, 1, 2};
    REQUIRE(index->fileCount() == files.size());
    for (uint32_t row = 0; row < files.size(); ++row) {
        CHECK(index->fileRef(row) == files[row]);
        CHECK(index->dirOfFile(row) == parents[row]);
        CHECK_FALSE(index->dirIndexOf(files[row]).has_value());
    }

    const std::array<FileIndex::DirRow, 5> dirs{{
        {tree.root, FileIndex::kNoDir, 0, 2, 5, 5},
        {mount, 0, 2, 4, 5, 3},
        {nested, 1, 4, 5, 5, 3},
        {empty, 0, 5, 5, 5, 4},
        {tail, 0, 5, 5, 5, 5},
    }};
    const std::array<uint32_t, 5> ranks{0, 2, 3, 1, 4};
    REQUIRE(index->dirCount() == dirs.size());
    for (uint32_t d = 0; d < dirs.size(); ++d) {
        const auto &expected = dirs[d];
        CHECK(index->dirIndexOf(expected.ref) == d);
        CHECK(index->dirRef(d) == expected.ref);
        CHECK(index->dirRank(d) == ranks[d]);
        CHECK(index->dir(d).parentDir == expected.parentDir);
        CHECK(index->dir(d).directFileEnd == expected.directFileEnd);
        CHECK(index->fileBeginOf(d) == expected.fileBegin);
        const auto subtree = index->rowsUnder(d, ListMode::Files);
        CHECK(subtree.begin == expected.fileBegin);
        CHECK(subtree.end == expected.fileEnd);
        const auto descendants = index->rowsUnder(d, ListMode::Directories);
        CHECK(descendants.begin == d + 1);
        CHECK(descendants.end == expected.dirEnd);
    }
    CHECK(index->fileBeginOf(index->dirCount()) == files.size());
    CHECK(index->rowsUnder(index->dirCount(), ListMode::Directories).empty());

    const auto sub = FileIndex::build(tree.entries, tree.names, mount, 2);
    REQUIRE(sub);
    REQUIRE(sub->dirCount() == 2);
    REQUIRE(sub->fileCount() == 3);
    CHECK(sub->dirRef(0) == mount);
    CHECK(sub->dirRank(0) == 0);
    CHECK(sub->fileRef(0) == fifo);
    CHECK_FALSE(sub->dirIndexOf(tree.root).has_value());
    checkIndexAgainstTree(tree, *sub);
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

TEST_CASE("index: trim spare file rows only above the retention limit after growth") {
    Tree tree("/r");
    // With no propagated totals, these files grow the initial 1024 slots to 8192.
    for (uint32_t i = 0; i < 6371; ++i)
        tree.file(tree.root, "f" + std::to_string(i));
    std::atomic<uint64_t> current{1};
    auto checkCapacity = [&](size_t expected) {
        for (const auto ticket : {CancelTicket{}, CancelTicket{&current, 1}}) {
            const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1, ticket);
            REQUIRE(index);
            REQUIRE(index->fileCount() == tree.entries[tree.root].childCount);
            CHECK(index->fileRef(index->fileCount() - 1) == tree.lastChild.at(tree.root.value));
            constexpr size_t fixed = sizeof(FileIndex) + sizeof(FileIndex::DirRow) + sizeof(uint64_t) + sizeof(uint32_t);
            CHECK(index->memoryBytes() == fixed + expected * sizeof(EntryRef));
        }
    };
    checkCapacity(6371); // 1821 spare slots exceed the 1820 allowed.
    tree.file(tree.root, "last");
    checkCapacity(8192); // At exactly 1820 spare slots, avoid the copy.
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

TEST_CASE("query parser: only dropped words extend the term limit error") {
    const ParsedQuery parsed = parseFileQuery("a b c d e f g h i A i B");
    REQUIRE(parsed.query.terms.size() == 8);
    const std::string_view retained = "abcdefgh";
    for (size_t i = 0; i < retained.size(); ++i) {
        const QueryTerm &term = parsed.query.terms[i];
        CHECK(term.text == retained.substr(i, 1));
        CHECK(term.begin == 2 * i);
        CHECK(term.end == 2 * i + 1);
    }
    REQUIRE(parsed.diagnostics.size() == 1);
    const QueryDiagnostic &error = parsed.diagnostics.front();
    CHECK_FALSE(parsed.ok());
    CHECK(error.severity == QueryDiagnostic::Severity::Error);
    CHECK(error.message == "At most 8 search words are supported.");
    CHECK(error.begin == 16);
    CHECK(error.end == 21);
}

TEST_CASE("query parser: quotes are literal and only errors invalidate a query") {
    ParsedQuery parsed = parseFileQuery("\"One\vTwo\"\fTHREE\r");
    REQUIRE(parsed.query.terms.size() == 3);
    CHECK(parsed.query.terms[0].text == "\"one");
    CHECK(parsed.query.terms[1].text == "two\"");
    CHECK(parsed.query.terms[2].text == "three");
    parsed.diagnostics.push_back({QueryDiagnostic::Severity::Warning, 0, 4, "warning"});
    CHECK(parsed.ok());
}

TEST_CASE("filter: text folds ASCII within UTF-8 words and preserves byte offsets") {
    Tree tree("root");
    tree.file(tree.root, "Äpfel");
    tree.file(tree.root, "äpfel");
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    CHECK(matchPaths(tree, *index, 0, "ÄPFEL") == std::set<std::string>{"Äpfel"});

    const ParsedQuery parsed = parseFileQuery("ÄPFEL");
    REQUIRE(parsed.query.terms.size() == 1);
    CHECK(parsed.query.terms[0].text == "Äpfel");
    CHECK(parsed.query.terms[0].begin == 0);
    CHECK(parsed.query.terms[0].end == 6);
    std::array<TermHit, 1> hits{};
    CHECK(classifyFileRow(parsed.query, "", "Äpfel", hits) == MatchTier::NameIs);
    CHECK(hits[0].name.begin == 0);
    CHECK(hits[0].name.end == 6);
    CHECK(classifyFileRow(parsed.query, "", "äpfel", hits) == MatchTier::ViaFolders);
    CHECK(hits[0].kind == TermHit::Kind::None);
    CHECK(hits[0].name.empty());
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

TEST_CASE("filter: invalid inputs take precedence over a stale ticket and retain generation") {
    Tree tree("/empty");
    constexpr uint64_t generation = 1ULL << 36;
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, generation);
    REQUIRE(index);
    FileQuery query;
    QueryRequest request = makeRequest(tree, *index, 0, &query, 1);
    request.rankMatches = true;

    SUBCASE("no index") {
        request.index = nullptr;
    }
    SUBCASE("no entries") {
        request.entries = nullptr;
    }
    SUBCASE("no names") {
        request.names = nullptr;
    }
    SUBCASE("unknown term kind") {
        query.terms.push_back({static_cast<QueryTerm::Kind>(99), "word"});
    }
    SUBCASE("empty text") {
        query.terms.emplace_back();
    }
    SUBCASE("inverted time bounds") {
        query.modifiedTime = ModifiedTimeRange{10, 9};
    }
    SUBCASE("out of range type") {
        query.typeFilter = TypeFilter::byType(static_cast<FileType>(FileCategorizer::kTypeCount));
    }

    const std::atomic<uint64_t> current{5};
    for (const uint64_t ticket : {5u, 4u}) {
        request.cancel = {&current, ticket};
        const QueryResult result = runFileQuery(request);
        CHECK(result.invalid);
        CHECK_FALSE(result.cancelled);
        CHECK(result.generation == (request.index ? generation : 0));
        CHECK(result.rows.empty());
        CHECK(result.ranking.nameHits.empty());
        CHECK(result.ranking.nameHitTiers.empty());
        CHECK(result.ranking.tierCount == MatchRanking{}.tierCount);
    }
}

TEST_CASE("ranking: requesting ranking with only metadata returns the sorted matches without tiers") {
    Tree tree("/source");
    tree.file(tree.root, "a.cpp", 10);
    tree.file(tree.root, "b.sh", 40);
    tree.file(tree.root, "c.cpp", 20);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 7);
    REQUIRE(index);
    FileQuery query;
    query.typeFilter = TypeFilter::byType(FileType::ExtCpp);
    QueryRequest request = makeRequest(tree, *index, 0, &query, 1);
    request.rankMatches = true;
    request.sort = {};
    const QueryResult result = runFileQuery(request);
    CHECK_FALSE(result.invalid);
    CHECK_FALSE(result.cancelled);
    CHECK(result.generation == 7);
    CHECK(result.rows == std::vector<uint32_t>{2, 0});
    CHECK(result.ranking.nameHits.empty());
    CHECK(result.ranking.nameHitTiers.empty());
    CHECK(result.ranking.tierCount == MatchRanking{}.tierCount);
}

TEST_CASE("sort: a reversed subset survives irrelevant query fields and missing stores") {
    Tree tree("/subset");
    for (const auto name : {"c", "a", "b", "e", "d"})
        tree.file(tree.root, name);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 11);
    REQUIRE(index);
    QueryRequest request = makeRequest(tree, *index, FileIndex::kNoDir, nullptr, 1);
    request.mode = ListMode::Directories;
    request.rankMatches = true;
    const std::atomic<uint64_t> current{9};
    request.cancel = {&current, 9};
    std::vector<uint32_t> rows{4, 2, 0};

    SUBCASE("None restores preorder and Name uses just the supplied rows") {
        request.sort = {SortKey::None, true};
        CHECK_FALSE(sortFileRows(rows, request).cancelled);
        CHECK(rows == std::vector<uint32_t>{0, 2, 4});
        request.sort = {SortKey::Name, false};
        CHECK_FALSE(sortFileRows(rows, request).cancelled);
        CHECK(rows == std::vector<uint32_t>{2, 0, 4});
    }

    SUBCASE("missing input is a live no-op but still observes a stale ticket") {
        SUBCASE("index") {
            request.index = nullptr;
        }
        SUBCASE("entries") {
            request.entries = nullptr;
        }
        SUBCASE("names") {
            request.names = nullptr;
        }
        const auto before = rows;
        CHECK_FALSE(sortFileRows(rows, request).cancelled);
        CHECK(rows == before);
        request.cancel.ticket = 8;
        CHECK(sortFileRows(rows, request).cancelled);
        CHECK(rows == before);
    }
}

TEST_CASE("cancellation: a stale single ranked hit cannot publish rows or tiers") {
    Tree tree("/tiny");
    tree.file(tree.root, "only");
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 23);
    REQUIRE(index);
    const auto parsed = parseFileQuery("only");
    QueryRequest request = makeRequest(tree, *index, 0, &parsed.query, 1);
    request.rankMatches = true;
    const std::atomic<uint64_t> current{2};
    request.cancel = {&current, 2};
    const QueryResult live = runFileQuery(request);
    REQUIRE(live.rows == std::vector<uint32_t>{0});
    REQUIRE(live.ranking.nameHits == live.rows);
    REQUIRE(live.ranking.tierCount[static_cast<size_t>(MatchTier::NameIs)] == 1);

    request.cancel.ticket = 1;
    const QueryResult stale = runFileQuery(request);
    CHECK(stale.cancelled);
    CHECK_FALSE(stale.invalid);
    CHECK(stale.generation == 23);
    CHECK(stale.rows.empty());
    CHECK(stale.ranking.nameHits.empty());
    CHECK(stale.ranking.nameHitTiers.empty());
    CHECK(stale.ranking.tierCount == MatchRanking{}.tierCount);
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

TEST_CASE("cancellation: workers scale at full groups and run zero on the caller") {
    CHECK(detail::workerCount(-2, 100000) == 1);
    CHECK(detail::workerCount(0, 100000) == 1);
    CHECK(detail::workerCount(8, 0) == 1);
    CHECK(detail::workerCount(8, 32767) == 1);
    CHECK(detail::workerCount(8, 32768) == 2);
    CHECK(detail::workerCount(8, 65536) == 3);
    CHECK(detail::workerCount(2, 65536) == 2);

    const auto caller = std::this_thread::get_id();
    std::array<std::atomic<int>, 3> visits{};
    detail::runWorkers(3, [&](uint32_t worker) {
        if (worker < visits.size() && (worker == 0) == (std::this_thread::get_id() == caller)) ++visits[worker];
    });
    for (const auto &count : visits)
        CHECK(count.load() == 1);
}

TEST_CASE("cancellation: workers claim uneven tasks once and reuse state on its creating thread") {
    struct State {
        std::thread::id owner;
        size_t used = 0;
    };
    for (uint32_t threads : {1u, 4u, 12u}) {
        for (size_t tasks : {0, 3, 37}) {
            CAPTURE(threads);
            CAPTURE(tasks);
            std::array<std::atomic<int>, 37> visits{};
            std::atomic<size_t> created{0};
            std::atomic<size_t> reused{0};
            auto makeState = [&](uint32_t) {
                ++created;
                return State{std::this_thread::get_id()};
            };
            auto task = [&](size_t i, State &state) {
                if (state.owner != std::this_thread::get_id() || i >= tasks) return false;
                if (state.used++ != 0) ++reused;
                ++visits[i];
                return true;
            };
            REQUIRE(detail::runTasks<true>(threads, tasks, {}, makeState, task));
            const auto limit = std::min<size_t>(threads, tasks);
            if (tasks == 0)
                CHECK(created.load() == 1);
            else
                CHECK(created.load() <= limit);
            CHECK(reused.load() >= tasks - limit);
            for (size_t i = 0; i < tasks; ++i)
                CHECK(visits[i].load() == 1);
        }
    }
}

TEST_CASE("cancellation: workers report false and respect stale tickets when enabled") {
    const std::atomic<uint64_t> current{5};
    const CancelTicket stale{&current, 4};
    std::atomic<int> calls{0};
    auto task = [&](size_t, uint32_t worker) {
        ++calls;
        return worker < 3;
    };
    for (size_t count : {0, 1, 7}) {
        CAPTURE(count);
        std::atomic<size_t> created{0};
        auto makeState = [&](uint32_t worker) {
            ++created;
            return worker;
        };
        const bool completed = detail::runTasks<true>(4, count, stale, makeState, task);
        CHECK(completed == (count == 0));
        CHECK(created.load() == (count <= 1 ? 1 : 4));
    }
    CHECK_FALSE(detail::runTasks<true>(3, 11, stale, task));
    CHECK(calls.load() == 0);
    CHECK(detail::runTasks<false>(3, 11, stale, task));
    CHECK(calls.load() == 11);

    for (uint32_t threads : {1u, 3u}) {
        CAPTURE(threads);
        CHECK_FALSE(detail::runTasks<true>(threads, 11, {}, [](size_t i, uint32_t) { return i != 3; }));
    }
}

TEST_CASE("cancellation: workers join peers before propagating a worker exception") {
    struct WorkerError {};
    std::promise<void> peer;
    const auto exited = peer.get_future();
    auto work = [&](uint32_t worker) {
        if (worker == 1) throw WorkerError{};
        if (worker == 2) peer.set_value_at_thread_exit();
    };
    CHECK_THROWS_AS(detail::runWorkers(3, work), WorkerError);
    CHECK(exited.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
}

TEST_CASE("cancellation: workers charge before each full entry slice") {
    std::atomic<uint64_t> current{0};
    CancelPoll<true> poll({&current, 0});
    std::vector<uint32_t> bounds;
    auto visit = [&](uint32_t first, uint32_t last) {
        bounds.push_back(first);
        bounds.push_back(last);
        ++current;
    };
    CHECK_FALSE(detail::forEachPolledSlice<true>(9, 138, poll, visit));
    CHECK(bounds == std::vector<uint32_t>{9, 73});
}

TEST_CASE("cancellation: workers append ranges and both element widths across slice boundaries") {
    auto check = []<bool enabled>() {
        const std::atomic<uint64_t> current{9};
        CancelPoll<enabled> poll({&current, 9});
        for (uint32_t count : {0u, 1u, 63u, 64u, 65u, 1023u, 1024u, 1025u, 2049u}) {
            CAPTURE(count);
            CAPTURE(enabled);
            std::vector<uint32_t> expected{7};
            for (uint32_t i = 0; i < count; ++i)
                expected.push_back(300 + i);
            std::vector<uint32_t> range{7};
            REQUIRE(detail::appendRowRange(range, 300, 300 + count, poll));
            CHECK(range == expected);

            const std::vector<uint32_t> source(expected.begin() + 1, expected.end());
            std::vector<uint32_t> rows{7};
            rows.reserve(count + 1);
            REQUIRE(detail::appendRows(rows, source, poll));
            CHECK(rows == expected);

            const std::vector<uint8_t> tiers(source.begin(), source.end());
            std::vector<uint8_t> bytes{7};
            bytes.reserve(count + 1);
            REQUIRE(detail::appendRows(bytes, tiers, poll));
            CHECK(bytes == std::vector<uint8_t>(expected.begin(), expected.end()));
        }
    };
    check.operator()<true>();
    check.operator()<false>();
}

TEST_CASE("cancellation: workers initialize an empty output in bounded blocks") {
    const std::atomic<uint64_t> current{1};
    for (size_t count : {0, 262143, 262144, 262145}) {
        CAPTURE(count);
        std::vector<uint32_t> rows;
        REQUIRE(detail::allocateRows<true>(rows, count, {&current, 1}));
        CHECK(rows == std::vector<uint32_t>(count));
        rows.clear();
        REQUIRE(detail::allocateRows<false>(rows, count, {&current, 0}));
        CHECK(rows == std::vector<uint32_t>(count));
    }
    std::vector<uint32_t> rows;
    CHECK_FALSE(detail::allocateRows<true>(rows, 262145, {&current, 0}));
    CHECK(rows.empty());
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

    SUBCASE("metadata filter") {
        FileQuery metaQuery;
        metaQuery.typeFilter = TypeFilter::byCategory(FileCategory::Video);
        metaQuery.modifiedTime = ModifiedTimeRange{1, 15'000'000};
        for (const int threads : {1, 4}) {
            QueryRequest request = makeRequest(tree, *index, 0, &metaQuery, threads);
            auto fullTime = std::chrono::microseconds::max();
            for (int rep = 0; rep < 2; ++rep) {
                const auto start = Clock::now();
                REQUIRE_FALSE(runFileQuery(request).cancelled);
                fullTime = std::min(fullTime, std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start));
            }
            bool sawCancel = false;
            for (int attempt = 0; attempt < 8 && !sawCancel; ++attempt) {
                const QueryResult result = runBumped([&](CancelTicket ticket) {
                    request.cancel = ticket;
                    return runFileQuery(request);
                }, std::max(std::chrono::microseconds(50), fullTime / (5 + attempt)));
                if (result.cancelled) {
                    CHECK(result.rows.empty());
                    sawCancel = true;
                }
                CHECK(processThreadCount() == threadsBefore);
            }
            CHECK(sawCancel);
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

TEST_CASE("ranking: a later exact dot match wins over an earlier substring") {
    Tree tree("root");
    tree.file(tree.root, "a.so.so.6");
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const ParsedQuery parsed = parseFileQuery(".so");
    const QueryResult result = rankedQuery(tree, *index, 0, parsed.query, 1);
    CHECK(tierAt(tree, *index, result, "a.so.so.6") == MatchTier::NameIs);

    std::array<TermHit, 1> hits{};
    CHECK(classifyFileRow(parsed.query, "", "a.so.so.6", hits) == MatchTier::NameIs);
    CHECK(hits[0].kind == TermHit::Kind::Exact);
    CHECK(hits[0].name.begin == 4);
    CHECK(hits[0].name.end == 7);
}

TEST_CASE("ranking: crossing byte spans and tiers respect output capacity") {
    const ParsedQuery parsed = parseFileQuery("re/fi core");
    std::array<TermHit, 3> hits{};
    hits[1].folder = {1, 2};
    hits[2].folder = {3, 4};
    CHECK(classifyFileRow(parsed.query, "Ä/core", "File", {}) == MatchTier::ViaFolders);
    CHECK(classifyFileRow(parsed.query, "Ä/core", "File", std::span(hits).first(1)) == MatchTier::NameContains);
    CHECK(hits[0].kind == TermHit::Kind::Contains);
    CHECK(hits[0].name.begin == 5);
    CHECK(hits[0].name.end == 10);
    CHECK(hits[0].folder.empty());
    CHECK(hits[1].folder.begin == 1);
    CHECK(hits[1].folder.end == 2);

    CHECK(classifyFileRow(parsed.query, "Ä/core", "File", hits) == MatchTier::SomeInName);
    CHECK(hits[1].kind == TermHit::Kind::Folder);
    CHECK(hits[1].folder.begin == 3);
    CHECK(hits[1].folder.end == 7);
    CHECK(hits[2].folder.begin == 3);
    CHECK(hits[2].folder.end == 4);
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

TEST_CASE("filter: type and category parity with FileCategoryCounter, Unknown excludes non-regular entries") {
    Tree tree("/classified");
    const EntryRef sub = tree.dir(tree.root, "sub");
    const EntryRef emptySub = tree.dir(tree.root, "empty");

    // Representative extensions covering every category, plus special scanner-assigned types.
    struct Sample {
        EntryRef parent;
        const char *name = nullptr;
        uint64_t size = 0;
        uint32_t links = 1;
        std::optional<FileType> overrideType;
    };
    const std::vector<Sample> samples{
        {tree.root, "archive.tar", 4096, 1, std::nullopt},
        {sub, "bundle.zip", 8192, 2, std::nullopt},
        {tree.root, "blob.zst", 1024, 1, std::nullopt},
        {sub, "store.sqlite3", 16384, 1, std::nullopt},
        {sub, "live.iso", 65536, 1, std::nullopt},
        {tree.root, "notes.pdf", 2048, 1, std::nullopt},
        {sub, "pkg.rpm", 32768, 1, std::nullopt},
        {sub, "photo.png", 12288, 1, std::nullopt},
        {tree.root, "draft.bak", 512, 1, std::nullopt},
        {sub, "cached_blob", 4096, 1, FileType::Cache},
        {tree.root, "libwidget.a", 24576, 1, std::nullopt},
        {sub, "libcore.so.1.2.3", 20480, 1, std::nullopt},
        {tree.root, "server.log", 4096, 1, std::nullopt},
        {sub, "track.flac", 49152, 1, std::nullopt},
        {sub, "unit.o", 4096, 1, std::nullopt},
        {tree.root, "engine.cpp", 8192, 1, std::nullopt},
        {sub, "clip.mp4", 131072, 1, std::nullopt},
        {sub, "scene.mkv", 262144, 1, std::nullopt},
        {tree.root, "runner.elf", 16384, 1, std::nullopt},
        {sub, "daemon_bin", 28672, 1, FileType::Executable},
        {tree.root, "README", 0, 1, std::nullopt},          // zero-byte Unknown regular file
        {sub, "mystery.unlistedext", 777, 1, std::nullopt}, // Unknown regular file
    };
    for (const Sample &s : samples) {
        const EntryRef ref = tree.file(s.parent, s.name, s.size, 120, s.links, EntryType::File);
        if (s.overrideType) tree.entries[ref].fileType = *s.overrideType;
    }

    // Non-regular entries: even with a ".mp4" name or FileType::Unknown, they must never match any TypeFilter.
    tree.file(tree.root, "link-to-clip.mp4", 4096, 120, 1, EntryType::Symlink);
    tree.file(sub, "plain-symlink", 512, 120, 1, EntryType::Symlink);
    tree.file(sub, "named-pipe", 0, 120, 1, EntryType::Other);
    tree.add(sub, "unscanned-mnt", EntryType::MountPoint);

    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 7);
    REQUIRE(index);

    // Query state helpers and classifyFileRow fast exit on metadata-only queries.
    FileQuery metaOnly;
    CHECK(metaOnly.empty());
    CHECK_FALSE(metaOnly.hasEntryFilter());
    metaOnly.typeFilter = TypeFilter::byCategory(FileCategory::Video);
    CHECK_FALSE(metaOnly.empty());
    CHECK_FALSE(metaOnly.hasText());
    CHECK(metaOnly.hasEntryFilter());
    CHECK_FALSE(metaOnly.needsNames());
    std::array<TermHit, 2> hits{};
    CHECK(classifyFileRow(metaOnly, "sub", "clip.mp4", hits) == MatchTier::ViaFolders);
    CHECK(hits[0].kind == TermHit::Kind::None);

    auto sumBytes = [&](const std::vector<uint32_t> &rows) {
        uint64_t total = 0;
        for (const uint32_t row : rows)
            total += layoutSizeOf(tree.entries[index->fileRef(row)]);
        return total;
    };

    FileCategoryCounter counter(tree.entries);
    for (const EntryRef scopeRef : {tree.root, sub, emptySub}) {
        const uint32_t scopeDir = *index->dirIndexOf(scopeRef);
        counter.countTree(scopeRef);

        for (size_t c = 0; c < FileCategorizer::kCategoryCount; ++c) {
            const auto category = static_cast<FileCategory>(c);
            FileQuery query;
            query.typeFilter = TypeFilter::byCategory(category);
            for (const int threads : {1, 4}) {
                QueryRequest request = makeRequest(tree, *index, scopeDir, &query, threads);
                request.rankMatches = true; // ignored when there are no text terms
                const QueryResult result = runFileQuery(request);
                REQUIRE_FALSE(result.cancelled);
                REQUIRE_FALSE(result.invalid);
                CHECK(result.ranking.empty());
                CHECK(std::is_sorted(result.rows.begin(), result.rows.end()));
                CHECK(result.rows.size() == counter.items()[c].count);
                CHECK(sumBytes(result.rows) == counter.items()[c].totalSize);
            }
        }

        for (size_t t = 0; t < FileCategorizer::kTypeCount; ++t) {
            const auto fileType = static_cast<FileType>(t);
            FileQuery query;
            query.typeFilter = TypeFilter::byType(fileType);
            const QueryResult result = runFileQuery(makeRequest(tree, *index, scopeDir, &query, 2));
            REQUIRE_FALSE(result.cancelled);
            REQUIRE_FALSE(result.invalid);
            CHECK(result.rows.size() == counter.typeItems()[t].count);
            CHECK(sumBytes(result.rows) == counter.typeItems()[t].totalSize);
        }
    }
}

TEST_CASE("filter: type and category combined with text, subtree skip, ranking, validation and cancellation") {
    RandomTree tree(1200, 18000, 19);
    // Assign diverse FileTypes across the random tree so every category, special type and Unknown is exercised.
    static constexpr std::array<FileType, 10> kAssignedTypes{
        FileType::Unknown,
        FileType::Executable,
        FileType::Cache,
        FileType::VersionedSharedLibrary,
        FileType::ExtCpp,
        FileType::ExtH,
        FileType::ExtMp4,
        FileType::ExtMkv,
        FileType::ExtPng,
        FileType::ExtZip,
    };
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    for (uint32_t row = 0; row < index->fileCount(); ++row) {
        DirEntry &entry = tree.entries[index->fileRef(row)];
        if (entry.isFile()) entry.fileType = kAssignedTypes[row % kAssignedTypes.size()];
    }

    const std::vector<TypeFilter> filters{
        TypeFilter::byCategory(FileCategory::Unknown),
        TypeFilter::byCategory(FileCategory::Video),
        TypeFilter::byCategory(FileCategory::Source),
        TypeFilter::byType(FileType::Cache),
        TypeFilter::byType(FileType::ExtMp4),
        TypeFilter::byType(FileType::Unknown),
    };
    const std::vector<std::string> texts{"", "common-prefix", "a", "/", "common-prefix a", "nomatch"};
    const std::vector<uint32_t> roots{0, index->dirCount() / 3};

    for (const uint32_t rootDir : roots) {
        for (const TypeFilter &tf : filters) {
            for (const std::string &text : texts) {
                FileQuery query = parseFileQuery(text).query;
                query.typeFilter = tf;
                const std::vector<uint32_t> expected = referenceFilter(tree, *index, rootDir, query);
                for (const bool rank : {false, true}) {
                    QueryRequest request = makeRequest(tree, *index, rootDir, &query, 1);
                    request.rankMatches = rank;
                    const QueryResult result = runFileQuery(request);
                    REQUIRE_FALSE(result.cancelled);
                    REQUIRE_FALSE(result.invalid);
                    REQUIRE(result.rows == expected);
                    if (rank && query.hasText()) {
                        uint32_t tierSum = 0;
                        for (const uint32_t count : result.ranking.tierCount)
                            tierSum += count;
                        CHECK(tierSum == expected.size());
                        for (const uint32_t hitRow : result.ranking.nameHits)
                            CHECK(referenceMatchesEntry(tree.entries[index->fileRef(hitRow)], query));
                        request.sort = {SortKey::Size, true};
                        for (const uint32_t stripRow : selectStrip(result.ranking, request))
                            CHECK(referenceMatchesEntry(tree.entries[index->fileRef(stripRow)], query));
                    } else {
                        CHECK(result.ranking.empty());
                    }
                }
            }
        }
    }

    // Invalid TypeFilter enum values and kinds are rejected.
    {
        FileQuery badCat;
        badCat.typeFilter = TypeFilter::byCategory(static_cast<FileCategory>(FileCategorizer::kCategoryCount));
        CHECK(runFileQuery(makeRequest(tree, *index, 0, &badCat, 1)).invalid);

        FileQuery badType;
        badType.typeFilter = TypeFilter::byType(static_cast<FileType>(FileCategorizer::kTypeCount));
        CHECK(runFileQuery(makeRequest(tree, *index, 0, &badType, 1)).invalid);

        FileQuery badKind;
        badKind.typeFilter.kind = static_cast<TypeFilter::Kind>(99);
        CHECK(runFileQuery(makeRequest(tree, *index, 0, &badKind, 1)).invalid);
    }

    // Pre-cancelled tickets cancel metadata-only and combined queries immediately.
    {
        const std::atomic<uint64_t> bumped{2};
        FileQuery metaQuery;
        metaQuery.typeFilter = TypeFilter::byCategory(FileCategory::Video);
        QueryRequest request = makeRequest(tree, *index, 0, &metaQuery, 4);
        request.cancel = CancelTicket{&bumped, 1};
        const QueryResult res1 = runFileQuery(request);
        CHECK(res1.cancelled);
        CHECK(res1.rows.empty());

        FileQuery combined = parseFileQuery("common-prefix").query;
        combined.typeFilter = TypeFilter::byType(FileType::ExtMp4);
        request.query = &combined;
        const QueryResult res2 = runFileQuery(request);
        CHECK(res2.cancelled);
        CHECK(res2.rows.empty());
    }
}

TEST_CASE("filter: modified time range parity with ModifiedTimeHistogramBuilder, bounds and sentinels") {
    Tree tree("/mtimes");
    const EntryRef sub = tree.dir(tree.root, "sub");
    const EntryRef unknownOnlySub = tree.dir(tree.root, "unknown-only");

    // Known and unknown timestamps across categories, boundary values (0, 1, UINT32_MAX), and hard links.
    tree.file(tree.root, "unknown-root.txt", 4096, 0, 1);
    tree.file(unknownOnlySub, "unknown-sub.mp4", 8192, 0, 1);
    tree.file(tree.root, "epoch-min.cpp", 1024, 1, 1);
    tree.file(sub, "t100-a.mp4", 32768, 100, 1);
    tree.file(sub, "t100-b.mkv", 65536, 100, 2);
    tree.file(sub, "t101-zero.log", 0, 101, 1);
    tree.file(tree.root, "t250.pdf", 12288, 250, 1);
    tree.file(sub, "t500.cpp", 16384, 500, 1);
    tree.file(tree.root, "t1000.unlisted", 2048, 1000, 1);
    tree.file(sub, "epoch-max.zip", 4096, UINT32_MAX, 1);

    // Non-regular entries with non-zero modifiedMinutes inside [100, 500] must still be excluded.
    tree.file(tree.root, "sym-in-range.mp4", 4096, 250, 1, EntryType::Symlink);
    tree.file(sub, "fifo-in-range", 512, 250, 1, EntryType::Other);
    tree.add(sub, "mnt", EntryType::MountPoint);

    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 3);
    REQUIRE(index);

    auto sumBytes = [&](const std::vector<uint32_t> &rows) {
        uint64_t total = 0;
        for (const uint32_t row : rows)
            total += layoutSizeOf(tree.entries[index->fileRef(row)]);
        return total;
    };

    ModifiedTimeHistogramBuilder builder(tree.entries);
    for (const EntryRef scopeRef : {tree.root, sub}) {
        const uint32_t scopeDir = *index->dirIndexOf(scopeRef);
        const ModifiedTimeHistogramBounds bounds = builder.bounds(scopeRef);
        REQUIRE(bounds.hasKnownFiles);

        const std::vector<ModifiedTimeRange> ranges{
            {bounds.earliestMinutes, bounds.latestMinutes},
            {1, 100},
            {100, 500},
            {101, 101},
            {102, 249}, // empty gap
            {500, UINT32_MAX},
        };
        for (const ModifiedTimeRange &range : ranges) {
            const ModifiedTimeHistogram hist = builder.build(scopeRef, range.minMinutes, range.maxMinutes);
            uint64_t histCount = 0;
            uint64_t histBytes = 0;
            std::array<uint64_t, FileCategorizer::kCategoryCount> catCount{};
            std::array<uint64_t, FileCategorizer::kCategoryCount> catBytes{};
            for (const ModifiedTimeHistogramBin &bin : hist) {
                histCount += bin.fileCount;
                histBytes += bin.totalSize;
                for (size_t c = 0; c < FileCategorizer::kCategoryCount; ++c) {
                    catCount[c] += bin.categories[c].count;
                    catBytes[c] += bin.categories[c].totalSize;
                }
            }

            FileQuery timeOnly;
            timeOnly.modifiedTime = range;
            CHECK_FALSE(timeOnly.empty());
            CHECK_FALSE(timeOnly.hasText());
            CHECK(timeOnly.hasEntryFilter());
            CHECK_FALSE(timeOnly.needsNames());

            for (const int threads : {1, 4}) {
                const QueryResult result = runFileQuery(makeRequest(tree, *index, scopeDir, &timeOnly, threads));
                REQUIRE_FALSE(result.cancelled);
                REQUIRE_FALSE(result.invalid);
                CHECK(std::is_sorted(result.rows.begin(), result.rows.end()));
                CHECK(result.rows.size() == histCount);
                CHECK(sumBytes(result.rows) == histBytes);
            }

            // Per-bin parity: each bin's exact inclusive [startMinutes, endMinutes] matches its count and bytes.
            for (const ModifiedTimeHistogramBin &bin : hist) {
                if (!bin.hasMinutes) {
                    CHECK(bin.fileCount == 0);
                    CHECK(bin.totalSize == 0);
                    continue;
                }
                FileQuery binQuery;
                binQuery.modifiedTime = ModifiedTimeRange{bin.startMinutes, bin.endMinutes};
                const QueryResult binResult = runFileQuery(makeRequest(tree, *index, scopeDir, &binQuery, 2));
                REQUIRE_FALSE(binResult.cancelled);
                REQUIRE_FALSE(binResult.invalid);
                CHECK(binResult.rows.size() == bin.fileCount);
                CHECK(sumBytes(binResult.rows) == bin.totalSize);
            }

            // Category + modified-time intersection matches per-category histogram bin sums.
            for (size_t c = 0; c < FileCategorizer::kCategoryCount; ++c) {
                FileQuery catAndTime;
                catAndTime.typeFilter = TypeFilter::byCategory(static_cast<FileCategory>(c));
                catAndTime.modifiedTime = range;
                const QueryResult result = runFileQuery(makeRequest(tree, *index, scopeDir, &catAndTime, 2));
                REQUIRE_FALSE(result.cancelled);
                REQUIRE_FALSE(result.invalid);
                CHECK(result.rows.size() == catCount[c]);
                CHECK(sumBytes(result.rows) == catBytes[c]);
            }
        }
    }

    // Boundary & zero-sentinel checks.
    const uint32_t rootDir = 0;
    {
        // [0, 500] is valid and matches [1, 500], excluding modifiedMinutes == 0.
        FileQuery fromZero;
        fromZero.modifiedTime = ModifiedTimeRange{0, 500};
        FileQuery fromOne;
        fromOne.modifiedTime = ModifiedTimeRange{1, 500};
        const QueryResult r0 = runFileQuery(makeRequest(tree, *index, rootDir, &fromZero, 1));
        const QueryResult r1 = runFileQuery(makeRequest(tree, *index, rootDir, &fromOne, 1));
        REQUIRE_FALSE(r0.invalid);
        CHECK(r0.rows == r1.rows);
        for (const uint32_t row : r0.rows)
            CHECK(tree.entries[index->fileRef(row)].modifiedMinutes() >= 1);
    }
    {
        // [0, 0] (e.g. bounds of a subtree with no known timestamps) is valid and matches 0 files,
        // while still reporting cancelled on a stale ticket.
        const ModifiedTimeHistogramBounds emptyBounds = builder.bounds(unknownOnlySub);
        CHECK_FALSE(emptyBounds.hasKnownFiles);
        FileQuery zeroRange = parseFileQuery("sub").query;
        zeroRange.modifiedTime = ModifiedTimeRange{emptyBounds.earliestMinutes, emptyBounds.latestMinutes};
        const QueryResult okEmpty = runFileQuery(makeRequest(tree, *index, rootDir, &zeroRange, 4));
        CHECK_FALSE(okEmpty.invalid);
        CHECK_FALSE(okEmpty.cancelled);
        CHECK(okEmpty.rows.empty());

        const std::atomic<uint64_t> bumped{5};
        QueryRequest staleReq = makeRequest(tree, *index, rootDir, &zeroRange, 4);
        staleReq.cancel = CancelTicket{&bumped, 4};
        const QueryResult cancelledEmpty = runFileQuery(staleReq);
        CHECK(cancelledEmpty.cancelled);
        CHECK(cancelledEmpty.rows.empty());
    }
    {
        // Single-minute [UINT32_MAX, UINT32_MAX] matches only epoch-max.zip.
        FileQuery maxMinute;
        maxMinute.modifiedTime = ModifiedTimeRange{UINT32_MAX, UINT32_MAX};
        const QueryResult rMax = runFileQuery(makeRequest(tree, *index, rootDir, &maxMinute, 1));
        REQUIRE(rMax.rows.size() == 1);
        CHECK(tree.nameOf(index->fileRef(rMax.rows[0])) == "epoch-max.zip");
    }
    {
        // Inverted range minMinutes > maxMinutes is rejected as invalid.
        FileQuery inverted;
        inverted.modifiedTime = ModifiedTimeRange{500, 499};
        const QueryResult rInv = runFileQuery(makeRequest(tree, *index, rootDir, &inverted, 1));
        CHECK(rInv.invalid);
        CHECK(rInv.rows.empty());
    }
}

TEST_CASE("filter: modified time combined with text and type/category, ranking and strip") {
    RandomTree tree(1000, 15000, 29);
    static constexpr std::array<FileType, 8> kTypes{
        FileType::Unknown,
        FileType::Executable,
        FileType::Cache,
        FileType::ExtCpp,
        FileType::ExtMp4,
        FileType::ExtMkv,
        FileType::ExtPdf,
        FileType::ExtZip,
    };
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    for (uint32_t row = 0; row < index->fileCount(); ++row) {
        DirEntry &entry = tree.entries[index->fileRef(row)];
        if (entry.isFile()) entry.fileType = kTypes[row % kTypes.size()];
    }

    const std::vector<ModifiedTimeRange> ranges{
        {0, 0},
        {0, 10'000'000},
        {10'000'000, 20'000'000},
        {15'000'000, 15'000'000},
        {1, 30'000'000},
    };
    const std::vector<TypeFilter> typeFilters{
        TypeFilter::none(),
        TypeFilter::byCategory(FileCategory::Video),
        TypeFilter::byCategory(FileCategory::Unknown),
        TypeFilter::byType(FileType::ExtCpp),
    };
    const std::vector<std::string> texts{"", "common-prefix", "a", "/"};

    for (const uint32_t rootDir : {0u, index->dirCount() / 4}) {
        for (const ModifiedTimeRange &range : ranges) {
            for (const TypeFilter &tf : typeFilters) {
                for (const std::string &text : texts) {
                    FileQuery query = parseFileQuery(text).query;
                    query.typeFilter = tf;
                    query.modifiedTime = range;
                    const std::vector<uint32_t> expected = referenceFilter(tree, *index, rootDir, query);
                    for (const bool rank : {false, true}) {
                        QueryRequest request = makeRequest(tree, *index, rootDir, &query, 1);
                        request.rankMatches = rank;
                        const QueryResult result = runFileQuery(request);
                        REQUIRE_FALSE(result.cancelled);
                        REQUIRE_FALSE(result.invalid);
                        REQUIRE(result.rows == expected);
                        if (rank && query.hasText()) {
                            uint32_t tierSum = 0;
                            for (const uint32_t count : result.ranking.tierCount)
                                tierSum += count;
                            CHECK(tierSum == expected.size());
                            request.sort = {SortKey::Modified, true};
                            for (const uint32_t stripRow : selectStrip(result.ranking, request))
                                CHECK(referenceMatchesEntry(tree.entries[index->fileRef(stripRow)], query));
                        } else {
                            CHECK(result.ranking.empty());
                        }
                    }
                }
            }
        }
    }
}

TEST_CASE("filter: multi-worker chunk ordering across metadata-only, filtered subtree and ranked paths") {
    // kMinWorkPerThread is 32,768 (1 << 15): >= 98,304 files ensures workerCount(4, work) == 4 workers (16 chunks)
    // in both filterEntriesOnly and PathFilterWorker.
    RandomTree tree(3000, 75000, 37);

    // Add a 35,000-file subtree so a single matched ancestor directory spans ~5 worker chunks (exercising both
    // walk()'s emitSubtree and enterChunk()'s rebuilt-ancestor emitSubtree with EntryFilter active), followed
    // by a trailing sibling so matches occur before, across and after the spanned subtree.
    const EntryRef spannedRoot = tree.dir(tree.root, "spanned-subtree");
    std::vector<EntryRef> spannedDirs{spannedRoot};
    spannedDirs.reserve(601);
    for (uint32_t d = 0; d < 600; ++d) {
        const EntryRef parent = spannedDirs[d % spannedDirs.size()];
        spannedDirs.push_back(tree.dir(parent, "sub-" + std::to_string(d)));
    }
    for (uint32_t f = 0; f < 35000; ++f) {
        const EntryRef parent = spannedDirs[f % spannedDirs.size()];
        const EntryType entryType = (f % 47 == 0) ? EntryType::Symlink : ((f % 97 == 0) ? EntryType::Other : EntryType::File);
        const uint32_t minutes = (f % 13 == 0) ? 0 : (1'000'000 + (f * 7919u) % 28'000'000);
        const std::string name = (f % 9 == 0 ? "spanned-hit-" : "item-") + std::to_string(f);
        tree.file(parent, name, (uint64_t(f % 32) + 1) * 4096, minutes, 1, entryType);
    }
    const EntryRef tailDir = tree.dir(tree.root, "after-spanned");
    for (uint32_t f = 0; f < 5000; ++f) {
        const uint32_t minutes = (f % 11 == 0) ? 0 : (2'000'000 + (f * 6151u) % 26'000'000);
        const std::string name = (f % 7 == 0 ? "spanned-tail-" : "tail-") + std::to_string(f);
        tree.file(tailDir, name, (uint64_t(f % 16) + 1) * 4096, minutes, 1, EntryType::File);
    }

    static constexpr std::array<FileType, 8> kTypes{
        FileType::Unknown,
        FileType::Executable,
        FileType::Cache,
        FileType::ExtCpp,
        FileType::ExtH,
        FileType::ExtMp4,
        FileType::ExtMkv,
        FileType::ExtPdf,
    };
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    REQUIRE(index->fileCount() == 115000);
    for (uint32_t row = 0; row < index->fileCount(); ++row) {
        DirEntry &entry = tree.entries[index->fileRef(row)];
        if (entry.isFile()) entry.fileType = kTypes[row % kTypes.size()];
    }

    auto makeQuery = [](std::string_view text, TypeFilter tf, std::optional<ModifiedTimeRange> mtime = std::nullopt) {
        FileQuery q = parseFileQuery(text).query;
        q.typeFilter = tf;
        q.modifiedTime = mtime;
        return q;
    };

    const std::vector<FileQuery> queries{
        // Metadata-only (filterEntriesOnly): sparse, dense (> 50 %), Unknown regular-only, and category + mtime.
        makeQuery("", TypeFilter::byType(FileType::ExtMp4)),
        makeQuery("", TypeFilter::none(), ModifiedTimeRange{1, 25'000'000}),
        makeQuery("", TypeFilter::byCategory(FileCategory::Unknown)),
        makeQuery("", TypeFilter::byCategory(FileCategory::Video), ModifiedTimeRange{5'000'000, 20'000'000}),
        // Filtered whole-subtree shortcut across chunk boundaries (spanned-subtree spans ~5 chunks).
        makeQuery("spanned-subtree", TypeFilter::byCategory(FileCategory::Video), ModifiedTimeRange{5'000'000, 25'000'000}),
        makeQuery("common-prefix", TypeFilter::byCategory(FileCategory::Source)),
        // Per-file scanFiles + multi-chunk ranking join (both folder-only and name hits across early, middle and tail chunks).
        makeQuery("spanned", TypeFilter::byCategory(FileCategory::Video), ModifiedTimeRange{1, 22'000'000}),
        makeQuery("a", TypeFilter::byType(FileType::ExtCpp), ModifiedTimeRange{1, 25'000'000}),
    };

    for (size_t qi = 0; qi < queries.size(); ++qi) {
        CAPTURE(qi);
        const FileQuery &query = queries[qi];
        const std::vector<uint32_t> expected = referenceFilter(tree, *index, 0, query);
        REQUIRE_FALSE(expected.empty());
        CHECK(std::is_sorted(expected.begin(), expected.end()));

        for (const bool rank : {false, true}) {
            if (rank && !query.hasText()) continue;
            CAPTURE(rank);

            QueryRequest serialReq = makeRequest(tree, *index, 0, &query, 1);
            serialReq.rankMatches = rank;
            const QueryResult serial = runFileQuery(serialReq);
            REQUIRE_FALSE(serial.cancelled);
            REQUIRE_FALSE(serial.invalid);
            REQUIRE(serial.rows == expected);

            serialReq.sort = {SortKey::Size, true};
            const std::vector<uint32_t> serialStrip = rank ? selectStrip(serial.ranking, serialReq) : std::vector<uint32_t>{};

            for (const int threads : {2, 4, 8}) {
                CAPTURE(threads);
                QueryRequest parallelReq = makeRequest(tree, *index, 0, &query, threads);
                parallelReq.rankMatches = rank;
                const QueryResult parallel = runFileQuery(parallelReq);
                REQUIRE_FALSE(parallel.cancelled);
                REQUIRE_FALSE(parallel.invalid);
                REQUIRE(parallel.rows == expected);
                CHECK(parallel.ranking.nameHits == serial.ranking.nameHits);
                CHECK(parallel.ranking.nameHitTiers == serial.ranking.nameHitTiers);
                CHECK(parallel.ranking.tierCount == serial.ranking.tierCount);
                if (rank) {
                    parallelReq.sort = {SortKey::Size, true};
                    CHECK(selectStrip(parallel.ranking, parallelReq) == serialStrip);
                }
            }
        }
    }
}

TEST_CASE("filter: eight terms across a long path and a short sibling") {
    Tree tree("/root");
    EntryRef parent = tree.dir(tree.root, "base");
    for (int i = 0; i < 24; ++i)
        parent = tree.dir(parent, std::string(200, 'A'));
    parent = tree.dir(parent, "alpha");
    const EntryRef sub = tree.dir(parent, "sub");
    const EntryRef match = tree.file(sub, "data.txt");
    tree.file(sub, "data.bin");
    const EntryRef sibling = tree.dir(tree.root, "short");
    tree.file(sibling, "data.txt");
    REQUIRE(tree.relativePath(match, tree.root).size() > 4096);

    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const auto parsed = parseFileQuery("base aa a/alpha alpha/sub sub/ ha/sub/da data .txt");
    REQUIRE(parsed.ok());
    REQUIRE(parsed.query.terms.size() == kMaxTextTerms);
    const auto expected = referenceFilter(tree, *index, 0, parsed.query);
    REQUIRE(expected == std::vector<uint32_t>{0});
    const QueryResult plain = runFileQuery(makeRequest(tree, *index, 0, &parsed.query, 1));
    CHECK(plain.rows == expected);
    const QueryResult ranked = rankedQuery(tree, *index, 0, parsed.query, 1);
    CHECK(ranked.rows == expected);
    CHECK(ranked.ranking.nameHits == expected);
    CHECK(ranked.ranking.nameHitTiers == std::vector<uint8_t>{static_cast<uint8_t>(MatchTier::SomeInName)});
    checkRankingAgainstBruteForce(tree, {"base", "a/alpha", "short/data.txt", "ha/sub/data", "short/"});
}

TEST_CASE("ranking: matched build ancestor spans chunks and ends before a short sibling") {
    Tree tree("/root");
    const EntryRef build = tree.dir(tree.root, "build");
    tree.file(build, "build.ninja", 0, 10);
    tree.file(build, "other", 0, 20);
    for (int d = 0; d < 40; ++d) {
        const EntryRef sub = tree.dir(build, "part-" + std::to_string(d));
        for (int i = 0; i < 1000; ++i)
            tree.file(sub, i == 0 ? "build" : "item-" + std::to_string(i), 0, i % 2 == 0 ? 10 : 9);
    }
    const EntryRef tail = tree.dir(tree.root, "tail");
    tree.file(tail, "other", 0, 10);
    tree.file(tail, "build", 0, 20);

    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    for (const std::string_view text : {"build", "build/"}) {
        CAPTURE(text);
        FileQuery query = parseFileQuery(text).query;
        query.modifiedTime = ModifiedTimeRange{10, 20};
        const auto expected = referenceFilter(tree, *index, 0, query);
        MatchRanking tiers;
        for (const uint32_t row : expected) {
            const auto kind = referenceKind(text, folderOf(tree, *index, 0, row), std::string(tree.nameOf(index->fileRef(row))));
            const auto tier = referenceTier({kind});
            ++tiers.tierCount[static_cast<size_t>(tier)];
            if (tier == MatchTier::ViaFolders) continue;
            tiers.nameHits.push_back(row);
            tiers.nameHitTiers.push_back(static_cast<uint8_t>(tier));
        }
        for (const int threads : {1, 4}) {
            CAPTURE(threads);
            const QueryResult plain = runFileQuery(makeRequest(tree, *index, 0, &query, threads));
            REQUIRE(plain.rows == expected);
            const QueryResult ranked = rankedQuery(tree, *index, 0, query, threads);
            REQUIRE(ranked.rows == expected);
            CHECK(ranked.ranking.nameHits == tiers.nameHits);
            CHECK(ranked.ranking.nameHitTiers == tiers.nameHitTiers);
            CHECK(ranked.ranking.tierCount == tiers.tierCount);
        }
    }
}

TEST_CASE("sort: boundaries - equal keys always break ties by ascending global row") {
    Tree tree("/equal");
    for (unsigned i = 0; i < 10; ++i)
        tree.file(tree.root, i % 2 ? "dup" : "DUP", UINT64_MAX);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    QueryRequest request = makeRequest(tree, *index, 0, nullptr, 1);
    for (const SortKey key : {SortKey::None,
                              SortKey::Size,
                              SortKey::Name,
                              SortKey::Folder,
                              SortKey::Modified,
                              SortKey::Links,
                              SortKey::Permissions,
                              SortKey::Owner,
                              SortKey::Group}) {
        for (const bool descending : {false, true}) {
            request.sort = {key, descending};
            std::vector<uint32_t> rows{9, 4, 2};
            REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
            CHECK(rows == std::vector<uint32_t>{2, 4, 9});
        }
    }
}

TEST_CASE("sort: boundaries - known zero permissions and high metadata alongside missing values") {
    Tree tree("/metadata");
    tree.file(tree.root, "unknown");
    DirEntry &high = tree.entries[tree.file(tree.root, "high", UINT64_MAX, UINT32_MAX, UINT32_MAX)];
    high.mode = S_IFREG;
    high.uid = UINT32_MAX - 1;
    high.gid = UINT32_MAX - 1;
    tree.entries[tree.file(tree.root, "root", 1, 1)].mode = S_IFREG | 07777;
    tree.file(tree.root, "missing");
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    QueryRequest request = makeRequest(tree, *index, 0, nullptr, 1);
    for (const SortKey key :
         {SortKey::Size, SortKey::Links, SortKey::Modified, SortKey::Owner, SortKey::Group, SortKey::Permissions}) {
        for (const bool descending : {false, true}) {
            request.sort = {key, descending};
            std::vector<uint32_t> rows{3, 0, 1, 2};
            const auto expected = referenceSort(tree, *index, rows, request.sort);
            REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
            CHECK(rows == expected);
        }
    }
}

TEST_CASE("sort: boundaries - sparse high rows and tied blocks at the packing limit") {
    // 18 row bits leave 46 key bits. Only the last row introduces the top varying bit.
    constexpr uint32_t last = 2 * 65536;
    for (const int topBit : {50, 51}) {
        CAPTURE(topBit);
        Tree tree("/blocks");
        for (uint32_t row = 0; row <= last; ++row) {
            const uint64_t size = row == last ? uint64_t{1} << topBit : (row % 2) << 5;
            tree.file(tree.root, "same", size);
        }
        const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
        REQUIRE(index);
        std::vector<uint32_t> all(index->fileCount());
        std::iota(all.begin(), all.end(), 0u);
        std::atomic<uint64_t> current{0};
        for (const bool descending : {false, true}) {
            const SortSpec sort{SortKey::Size, descending};
            const auto expected = referenceSort(tree, *index, all, sort);
            for (const int threads : {1, 8}) {
                QueryRequest request = makeRequest(tree, *index, 0, nullptr, threads);
                request.sort = sort;
                request.cancel = {&current, 0};
                REQUIRE(runFileQuery(request).rows == expected);
                std::vector<uint32_t> rows(all.rbegin(), all.rend());
                REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
                REQUIRE(rows == expected);

                rows = {last, 65537, 65536, 1, 0};
                const auto sparse = referenceSort(tree, *index, rows, sort);
                REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
                CHECK(rows == sparse);
                rows = {65538, 65536, 2, 0};
                REQUIRE_FALSE(sortFileRows(rows, request).cancelled);
                CHECK(rows == std::vector<uint32_t>{0, 2, 65536, 65538});
            }
        }
    }
}

TEST_CASE("strip: re-pick from saved ranking with no query, missing stores and size limits") {
    ProjectsTree tree;
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const auto result = rankedQuery(tree, *index, 0, parseFileQuery("ldirstat").query, 1, {SortKey::Size, true});
    const auto &ranking = result.ranking;
    REQUIRE(ranking.nameHits == std::vector<uint32_t>{0, 2, 8, 9});
    QueryRequest request = makeRequest(tree, *index, 0, nullptr, 8);
    request.sort = {SortKey::Size, true};
    CHECK(selectStrip(ranking, request, 0).empty());
    CHECK(selectStrip({}, request).empty());
    CHECK(selectStrip(ranking, request) == std::vector<uint32_t>{8, 2, 9, 0});
    request.sort = {SortKey::Folder, false};
    CHECK(selectStrip(ranking, request, 20) == std::vector<uint32_t>{2, 8, 0, 9});
    CHECK(ranking.nameHits == std::vector<uint32_t>{0, 2, 8, 9});

    auto missing = request;
    missing.index = nullptr;
    CHECK(selectStrip(ranking, missing).empty());
    missing = request;
    missing.entries = nullptr;
    CHECK(selectStrip(ranking, missing).empty());
    missing = request;
    missing.names = nullptr;
    CHECK(selectStrip(ranking, missing).empty());
}

TEST_CASE("strip: equal tiers with the same folded prefix can displace earlier winners across partitions") {
    Tree tree("/tails");
    for (uint32_t row = 0; row < 65536; ++row) {
        const auto tail = row == 32767 ? "a" : row == 65534 ? "A" : row == 65535 ? "0" : "z";
        tree.file(tree.root, std::string("longname") + tail);
    }
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const auto result = rankedQuery(tree, *index, 0, parseFileQuery("longname").query, 1);
    REQUIRE(result.ranking.nameHits.size() == 65536);
    for (const int threads : {1, 8}) {
        auto request = makeRequest(tree, *index, 0, nullptr, threads);
        request.sort = {SortKey::Name, false};
        CHECK(selectStrip(result.ranking, request, 3) == std::vector<uint32_t>{65535, 32767, 65534});
    }
}

TEST_CASE("strip: a mixed name and folder ranking hides only the identical prefix") {
    MatchRanking ranking;
    const std::array<uint32_t, 2> main{7, 3};
    const std::array<uint32_t, 2> reversed{3, 7};
    ranking.tierCount = {0, 2, 0, 1};
    CHECK_FALSE(stripVisible(ranking, main, main));
    CHECK(stripVisible(ranking, main, reversed));
    ranking.tierCount = {0, 2, 0, 0};
    CHECK_FALSE(stripVisible(ranking, main, main));
    CHECK_FALSE(stripVisible(ranking, main, reversed));
}

TEST_CASE("cancellation: strip can finish a single hit before polling a stale ticket") {
    ProjectsTree tree;
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const auto result = rankedQuery(tree, *index, 0, parseFileQuery(".appimage").query, 1);
    REQUIRE(result.ranking.nameHits == std::vector<uint32_t>{9});
    std::atomic<uint64_t> current{2};
    auto request = makeRequest(tree, *index, 0, nullptr, 8);
    request.cancel = {&current, 1};
    CHECK(selectStrip(result.ranking, request) == std::vector<uint32_t>{9});
}

TEST_CASE("cancellation: strip discards all local winners when a large selection sees a stale ticket") {
    Tree tree("/many");
    for (uint32_t row = 0; row < 65536; ++row)
        tree.file(tree.root, row < 5 ? "match" : "match.log", row);
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    const auto result = rankedQuery(tree, *index, 0, parseFileQuery("match").query, 1);
    REQUIRE(result.ranking.nameHits.size() == 65536);
    std::atomic<uint64_t> current{2};
    for (const int threads : {1, 8}) {
        auto request = makeRequest(tree, *index, 0, nullptr, threads);
        request.sort = {SortKey::Size, true};
        request.cancel = {&current, 2};
        CHECK(selectStrip(result.ranking, request) == std::vector<uint32_t>{4, 3, 2, 1, 0});
        request.cancel = {&current, 1};
        CHECK(selectStrip(result.ranking, request).empty());
    }
}

namespace {

// Independent name-only reference scan. Applies the same regular-file rule as referenceMatchesEntry:
// non-regular entries match when no entry filter is active and are excluded once Type or Modified is set.
std::vector<uint32_t> referenceFileNameFilter(const Tree &tree,
                                              const FileIndex &index,
                                              uint32_t rootDir,
                                              const FileQuery &query) {
    std::vector<uint32_t> rows;
    const FileIndex::RowRange range = index.rowsUnder(rootDir, ListMode::Files);
    for (uint32_t row = range.begin; row < range.end; ++row) {
        const EntryRef ref = index.fileRef(row);
        if (!referenceMatchesEntry(tree.entries[ref], query)) continue;
        if (!query.terms.empty()) {
            const std::string name = folded(tree.nameOf(ref));
            const bool all = std::all_of(query.terms.begin(), query.terms.end(), [&](const QueryTerm &term) {
                return name.find(term.text) != std::string::npos;
            });
            if (!all) continue;
        }
        rows.push_back(row);
    }
    return rows;
}

FileQuery fileNameQuery(std::string_view text,
                        TypeFilter typeFilter = TypeFilter::none(),
                        std::optional<ModifiedTimeRange> modifiedTime = std::nullopt) {
    FileQuery query = parseFileQuery(text).query;
    query.typeFilter = typeFilter;
    query.modifiedTime = modifiedTime;
    query.scope = TextScope::FileName;
    return query;
}

} // namespace

TEST_CASE("filter: filename semantics, dotfiles, versioned suffixes, slash terms and non-regular entries") {
    // Scope alone is not a predicate.
    {
        FileQuery scopeOnly;
        scopeOnly.scope = TextScope::FileName;
        CHECK(scopeOnly.empty());
        CHECK_FALSE(scopeOnly.hasText());
        CHECK_FALSE(scopeOnly.hasEntryFilter());
        CHECK_FALSE(scopeOnly.needsNames());
    }

    Tree tree("/workspace");
    const EntryRef buildDir = tree.dir(tree.root, "build");
    tree.file(buildDir, "other", 100, 500);
    tree.file(buildDir, "BUILD", 200, 500);
    const EntryRef srcDir = tree.dir(tree.root, "src");
    tree.file(srcDir, "build.ninja", 5000, 500);
    tree.file(srcDir, "main.cpp", 300, 500);
    const EntryRef coreDir = tree.dir(srcDir, "core");
    tree.file(coreDir, "fileindex.cpp", 2000, 500);
    const EntryRef otherDir = tree.dir(tree.root, "other");
    tree.file(otherDir, "src-main.cpp", 400, 500);
    const EntryRef homeDir = tree.dir(tree.root, "home");
    tree.file(homeDir, ".bashrc", 50, 500);
    const EntryRef libDir = tree.dir(tree.root, "lib");
    tree.file(libDir, "lib.so.6.1", 1000, 500);
    // Matching symlink and FIFO (EntryType::Other) plus a regular file with unknown modified time (0).
    tree.file(srcDir, "build-link", 0, 500, 1, EntryType::Symlink);
    tree.file(srcDir, "build-fifo", 0, 500, 1, EntryType::Other);
    tree.file(srcDir, "build-unknown.txt", 120, 0);

    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);

    auto runNamePaths = [&](const FileQuery &query, bool rank) {
        QueryRequest request = makeRequest(tree, *index, 0, &query, 1);
        request.rankMatches = rank;
        const QueryResult result = runFileQuery(request);
        REQUIRE_FALSE(result.cancelled);
        REQUIRE_FALSE(result.invalid);
        CHECK(result.rows == referenceFileNameFilter(tree, *index, 0, query));
        std::set<std::string> paths;
        for (const uint32_t row : result.rows)
            paths.insert(tree.relativePath(index->fileRef(row), tree.root));
        return std::pair{paths, result};
    };

    // Single term "build": build/other excluded; BUILD -> NameIs; build.ninja, symlink, FIFO, unknown-time -> NameContains.
    {
        const FileQuery query = fileNameQuery("build");
        const auto [plainPaths, plain] = runNamePaths(query, false);
        const auto [rankedPaths, ranked] = runNamePaths(query, true);
        const std::set<std::string> expected{
            "build/BUILD",
            "src/build.ninja",
            "src/build-link",
            "src/build-fifo",
            "src/build-unknown.txt",
        };
        CHECK(plainPaths == expected);
        CHECK(rankedPaths == expected);
        CHECK(plain.rows == ranked.rows);
        CHECK(tierAt(tree, *index, ranked, "build/BUILD") == MatchTier::NameIs);
        CHECK(tierAt(tree, *index, ranked, "src/build.ninja") == MatchTier::NameContains);
        CHECK(tierAt(tree, *index, ranked, "src/build-link") == MatchTier::NameContains);
        CHECK(tierAt(tree, *index, ranked, "src/build-fifo") == MatchTier::NameContains);
        CHECK(ranked.ranking.tierCount[static_cast<size_t>(MatchTier::NameIs)] == 1);
        CHECK(ranked.ranking.tierCount[static_cast<size_t>(MatchTier::NameContains)] == 4);
        CHECK(ranked.ranking.tierCount[static_cast<size_t>(MatchTier::SomeInName)] == 0);
        CHECK(ranked.ranking.tierCount[static_cast<size_t>(MatchTier::ViaFolders)] == 0);
    }

    // Activating Type or Modified excludes non-regular entries (symlink and FIFO) and unknown timestamps (0).
    {
        const FileQuery withType = fileNameQuery("build", TypeFilter::byCategory(FileCategory::Unknown));
        const auto [typePlain, rTypePlain] = runNamePaths(withType, false);
        const auto [typeRanked, rTypeRanked] = runNamePaths(withType, true);
        CHECK(typePlain == std::set<std::string>{"build/BUILD", "src/build.ninja"});
        CHECK(typeRanked == typePlain);
        CHECK(rTypePlain.rows == rTypeRanked.rows);

        const FileQuery withMod = fileNameQuery("build", TypeFilter::none(), ModifiedTimeRange{0, 1000});
        const auto [modPlain, rModPlain] = runNamePaths(withMod, false);
        const auto [modRanked, rModRanked] = runNamePaths(withMod, true);
        CHECK(modPlain == std::set<std::string>{"build/BUILD", "src/build.ninja"});
        CHECK(modRanked == modPlain);
        CHECK(rModPlain.rows == rModRanked.rows);
    }

    // Multi-word "src main": src/main.cpp excluded, other/src-main.cpp included.
    {
        const FileQuery query = fileNameQuery("src main");
        const auto [plainPaths, plain] = runNamePaths(query, false);
        const auto [rankedPaths, ranked] = runNamePaths(query, true);
        CHECK(plainPaths == std::set<std::string>{"other/src-main.cpp"});
        CHECK(rankedPaths == plainPaths);
        CHECK(tierAt(tree, *index, ranked, "other/src-main.cpp") == MatchTier::NameContains);
    }

    // Slash terms return empty with zero ranking entries.
    for (const std::string_view text : {"c/core/f", "/", "build/BUILD", "build /"}) {
        CAPTURE(text);
        const FileQuery query = fileNameQuery(text);
        for (const bool rank : {false, true}) {
            const auto [paths, result] = runNamePaths(query, rank);
            CHECK(paths.empty());
            CHECK(result.ranking.empty());
            CHECK(result.ranking.tierCount == MatchRanking{}.tierCount);
        }
    }

    // Dotfiles and versioned shared-library suffixes preserve exact-match classification.
    {
        const FileQuery dotfile = fileNameQuery("bashrc");
        const auto [paths, ranked] = runNamePaths(dotfile, true);
        CHECK(paths == std::set<std::string>{"home/.bashrc"});
        CHECK(tierAt(tree, *index, ranked, "home/.bashrc") == MatchTier::NameIs);
    }
    {
        const FileQuery suffix = fileNameQuery(".so");
        const auto [paths, ranked] = runNamePaths(suffix, true);
        CHECK(paths == std::set<std::string>{"lib/lib.so.6.1"});
        CHECK(tierAt(tree, *index, ranked, "lib/lib.so.6.1") == MatchTier::NameIs);
    }
}

TEST_CASE("filter: filename parity across nested roots, threads, metadata filters and ranking") {
    // 100,000 files >= 3 * kMinWorkPerThread so multi-worker scheduling runs 4 workers (16 chunks).
    RandomTree tree(2000, 100000, 41);
    // Add matching symlink and FIFO entries under both the root and a nested directory.
    const EntryRef extraDir = tree.dir(tree.root, "extra-nonreg");
    tree.file(tree.root, "common-prefix-sym", 0, 5'000'000, 1, EntryType::Symlink);
    tree.file(extraDir, "common-prefix-fifo", 0, 5'000'000, 1, EntryType::Other);
    tree.file(extraDir, "common-prefix-zero.cpp", 4096, 0, 1, EntryType::File);

    static constexpr std::array<FileType, 6> kTypes{
        FileType::Unknown,
        FileType::ExtCpp,
        FileType::ExtH,
        FileType::ExtMp4,
        FileType::ExtPng,
        FileType::Cache,
    };
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    REQUIRE(index);
    for (uint32_t row = 0; row < index->fileCount(); ++row) {
        DirEntry &entry = tree.entries[index->fileRef(row)];
        if (entry.isFile()) entry.fileType = kTypes[row % kTypes.size()];
    }

    // Pick a nested root with a nontrivial subtree.
    uint32_t nestedRoot = 1;
    for (uint32_t d = 1; d < index->dirCount(); ++d) {
        if (index->rowsUnder(d, ListMode::Files).size() > index->rowsUnder(nestedRoot, ListMode::Files).size()) nestedRoot = d;
    }
    REQUIRE(index->rowsUnder(nestedRoot, ListMode::Files).size() > 1000);
    const uint32_t extraRoot = *index->dirIndexOf(extraDir);

    const std::vector<FileQuery> queries{
        fileNameQuery("a"),
        fileNameQuery("zq"),
        fileNameQuery("common-prefix"),
        fileNameQuery("x y"),
        fileNameQuery(".1"),
        fileNameQuery("a/b"),
        fileNameQuery("common-prefix", TypeFilter::byCategory(FileCategory::Unknown)),
        fileNameQuery("common-prefix", TypeFilter::byType(FileType::ExtCpp), ModifiedTimeRange{0, 15'000'000}),
        fileNameQuery("a", TypeFilter::none(), ModifiedTimeRange{0, 0}),
        fileNameQuery("common-prefix", TypeFilter::none(), ModifiedTimeRange{1, 15'000'000}),
    };

    for (const uint32_t rootDir : {0u, nestedRoot, extraRoot}) {
        CAPTURE(rootDir);
        for (size_t qi = 0; qi < queries.size(); ++qi) {
            CAPTURE(qi);
            const FileQuery &query = queries[qi];
            const std::vector<uint32_t> expected = referenceFileNameFilter(tree, *index, rootDir, query);

            QueryRequest serialOffReq = makeRequest(tree, *index, rootDir, &query, 1);
            const QueryResult serialOff = runFileQuery(serialOffReq);
            REQUIRE_FALSE(serialOff.cancelled);
            REQUIRE_FALSE(serialOff.invalid);
            REQUIRE(serialOff.rows == expected);
            CHECK(serialOff.ranking.empty());

            QueryRequest serialOnReq = serialOffReq;
            serialOnReq.rankMatches = true;
            const QueryResult serialOn = runFileQuery(serialOnReq);
            REQUIRE_FALSE(serialOn.cancelled);
            REQUIRE_FALSE(serialOn.invalid);
            REQUIRE(serialOn.rows == expected);
            REQUIRE(serialOn.ranking.nameHits == expected);
            REQUIRE(serialOn.ranking.nameHitTiers.size() == expected.size());
            CHECK(serialOn.ranking.tierCount[static_cast<size_t>(MatchTier::SomeInName)] == 0);
            CHECK(serialOn.ranking.tierCount[static_cast<size_t>(MatchTier::ViaFolders)] == 0);
            CHECK(serialOn.ranking.tierCount[static_cast<size_t>(MatchTier::NameIs)]
                      + serialOn.ranking.tierCount[static_cast<size_t>(MatchTier::NameContains)]
                  == expected.size());

            // Spot-check classifyFileRow agreement with ranked tiers on every hit for small results or sampled hits.
            const size_t step = std::max<size_t>(1, expected.size() / 64);
            for (size_t i = 0; i < expected.size(); i += step) {
                std::array<TermHit, kMaxTextTerms> hits{};
                const MatchTier tier = classifyFileRow(query, "", tree.nameOf(index->fileRef(expected[i])), hits);
                REQUIRE(static_cast<uint8_t>(tier) == serialOn.ranking.nameHitTiers[i]);
            }

            for (const int threads : {2, 4}) {
                CAPTURE(threads);
                const QueryResult parallelOff = runFileQuery(makeRequest(tree, *index, rootDir, &query, threads));
                REQUIRE_FALSE(parallelOff.cancelled);
                REQUIRE(parallelOff.rows == expected);

                QueryRequest parallelOnReq = makeRequest(tree, *index, rootDir, &query, threads);
                parallelOnReq.rankMatches = true;
                const QueryResult parallelOn = runFileQuery(parallelOnReq);
                REQUIRE_FALSE(parallelOn.cancelled);
                REQUIRE(parallelOn.rows == expected);
                CHECK(parallelOn.ranking.nameHits == serialOn.ranking.nameHits);
                CHECK(parallelOn.ranking.nameHitTiers == serialOn.ranking.nameHitTiers);
                CHECK(parallelOn.ranking.tierCount == serialOn.ranking.tierCount);
            }
        }
    }
}

TEST_CASE("ranking: filename mixed tiers, strip visibility, ties, classifyFileRow and invalid scope") {
    // Mixed-tier fixture: larger partial match (src/build.ninja) precedes exact matches under Size desc.
    Tree tree("/proj");
    const EntryRef src = tree.dir(tree.root, "src");
    tree.file(src, "build.ninja", 50'000, 100);
    const EntryRef build = tree.dir(tree.root, "build");
    tree.file(build, "other", 99'000, 100);
    tree.file(build, "BUILD", 1'000, 100);
    const EntryRef aDir = tree.dir(tree.root, "a");
    tree.file(aDir, "build", 1'000, 100); // same size and folded name as build/BUILD; higher row
    const EntryRef zDir = tree.dir(tree.root, "z");
    tree.file(zDir, "BUILD", 1'000, 100); // highest row among the three tied NameIs matches

    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 77);
    REQUIRE(index);

    const FileQuery mixedQuery = fileNameQuery("build");
    const SortSpec bySizeDesc{SortKey::Size, true};
    const QueryResult mixed = rankedQuery(tree, *index, 0, mixedQuery, 1, bySizeDesc);
    using V = std::vector<std::string>;
    CHECK(pathsOf(tree, *index, mixed.rows) == V{"src/build.ninja", "build/BUILD", "a/build", "z/BUILD"});
    CHECK(mixed.ranking.tierCount == std::array<uint32_t, kMatchTierCount>{3, 1, 0, 0});
    CHECK(mixed.ranking.tierCount[static_cast<size_t>(MatchTier::SomeInName)] == 0);
    CHECK(mixed.ranking.tierCount[static_cast<size_t>(MatchTier::ViaFolders)] == 0);

    {
        QueryRequest req = makeRequest(tree, *index, 0, &mixedQuery, 1);
        req.sort = bySizeDesc;
        const std::vector<uint32_t> strip = selectStrip(mixed.ranking, req);
        CHECK(pathsOf(tree, *index, strip) == V{"build/BUILD", "a/build", "z/BUILD", "src/build.ninja"});
        CHECK(stripVisible(mixed.ranking, mixed.rows, strip));
    }

    // Ties on Name and Size always break by ascending row in both sort directions.
    for (const SortSpec sort : {SortSpec{SortKey::Size, false}, SortSpec{SortKey::Name, false}, SortSpec{SortKey::Name, true}}) {
        const QueryResult res = rankedQuery(tree, *index, 0, mixedQuery, 1, sort);
        QueryRequest req = makeRequest(tree, *index, 0, &mixedQuery, 1);
        req.sort = sort;
        const std::vector<uint32_t> strip = selectStrip(res.ranking, req);
        CHECK(pathsOf(tree, *index, strip) == V{"build/BUILD", "a/build", "z/BUILD", "src/build.ninja"});
    }

    // Single-tier fixtures: strip is hidden even when multiple rows match.
    {
        Tree single("/single");
        single.file(single.root, "one-build.ninja", 100);
        single.file(single.root, "two-build.ninja", 200);
        const auto singleIdx = FileIndex::build(single.entries, single.names, single.root, 1);
        REQUIRE(singleIdx);
        const FileQuery q = fileNameQuery("build");
        const QueryResult res = rankedQuery(single, *singleIdx, 0, q, 1, bySizeDesc);
        CHECK(res.ranking.tierCount == std::array<uint32_t, kMatchTierCount>{0, 2, 0, 0});
        QueryRequest req = makeRequest(single, *singleIdx, 0, &q, 1);
        req.sort = bySizeDesc;
        const std::vector<uint32_t> strip = selectStrip(res.ranking, req);
        CHECK_FALSE(stripVisible(res.ranking, res.rows, strip));
    }

    // classifyFileRow in FileName scope: folder spans stay empty, UTF-8 folder length shifts name spans accurately.
    {
        const FileQuery q = fileNameQuery("file core");
        std::array<TermHit, 3> hits{};
        hits[0].folder = {1, 2};
        hits[1].folder = {3, 4};
        hits[2].folder = {5, 6};
        // "\xC3\x84/core" is 7 bytes ("Ä" = 2 bytes + "/core" = 5 bytes); offset to name is 8 bytes.
        const std::string_view utf8Folder = "\xC3\x84/core";
        REQUIRE(utf8Folder.size() == 7);
        CHECK(classifyFileRow(q, utf8Folder, "FileIndex", std::span(hits).first(2)) == MatchTier::SomeInName);
        CHECK(hits[0].kind == TermHit::Kind::Contains);
        CHECK(hits[0].name.begin == 8);
        CHECK(hits[0].name.end == 12);
        CHECK(hits[0].folder.empty());
        CHECK(hits[1].kind == TermHit::Kind::None);
        CHECK(hits[1].name.empty());
        CHECK(hits[1].folder.empty());
        // Beyond the passed span is untouched.
        CHECK(hits[2].folder.begin == 5);
        CHECK(hits[2].folder.end == 6);

        // Empty folder: 0-based byte offsets in name, exact match with UTF-8.
        const FileQuery exactUtf8 = fileNameQuery("\xC3\x84PFEL");
        std::array<TermHit, 1> utf8Hit{};
        utf8Hit[0].folder = {1, 2};
        CHECK(classifyFileRow(exactUtf8, "", "\xC3\x84pfel", utf8Hit) == MatchTier::NameIs);
        CHECK(utf8Hit[0].kind == TermHit::Kind::Exact);
        CHECK(utf8Hit[0].name.begin == 0);
        CHECK(utf8Hit[0].name.end == 6);
        CHECK(utf8Hit[0].folder.empty());

        // Non-empty UTF-8 folder + UTF-8 name.
        CHECK(classifyFileRow(exactUtf8, utf8Folder, "\xC3\x84pfel", utf8Hit) == MatchTier::NameIs);
        CHECK(utf8Hit[0].name.begin == 8);
        CHECK(utf8Hit[0].name.end == 14);
        CHECK(utf8Hit[0].folder.empty());

        // Slash term in FileName scope yields no hit.
        const FileQuery slashQ = fileNameQuery("core/file");
        CHECK(classifyFileRow(slashQ, utf8Folder, "FileIndex", utf8Hit) == MatchTier::ViaFolders);
        CHECK(utf8Hit[0].kind == TermHit::Kind::None);
        CHECK(utf8Hit[0].name.empty());
        CHECK(utf8Hit[0].folder.empty());
    }

    // Invalid TextScope is rejected while retaining the index generation (and takes precedence over a stale ticket).
    {
        FileQuery badScope = parseFileQuery("build").query;
        badScope.scope = static_cast<TextScope>(99);
        const std::atomic<uint64_t> current{5};
        for (const uint64_t ticket : {5u, 4u}) {
            QueryRequest req = makeRequest(tree, *index, 0, &badScope, 1);
            req.rankMatches = true;
            req.cancel = {&current, ticket};
            const QueryResult res = runFileQuery(req);
            CHECK(res.invalid);
            CHECK_FALSE(res.cancelled);
            CHECK(res.generation == 77);
            CHECK(res.rows.empty());
            CHECK(res.ranking.empty());
        }

        // Also invalid when terms are empty.
        FileQuery badEmptyScope;
        badEmptyScope.scope = static_cast<TextScope>(2);
        const QueryResult resEmpty = runFileQuery(makeRequest(tree, *index, 0, &badEmptyScope, 1));
        CHECK(resEmpty.invalid);
        CHECK_FALSE(resEmpty.cancelled);
        CHECK(resEmpty.generation == 77);
    }
}

TEST_CASE("cancellation: filename stale ticket on entry and mid-scan cancellation") {
    // Stale ticket on entry, including slash-term early exit, ranked and unranked.
    {
        RepoTree tree;
        const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 31);
        REQUIRE(index);
        const std::atomic<uint64_t> current{3};
        const CancelTicket live{&current, 3};
        const CancelTicket stale{&current, 2};

        for (const std::string_view text : {"opus", "c/core/f", "/"}) {
            CAPTURE(text);
            const FileQuery query = fileNameQuery(text);
            for (const bool rank : {false, true}) {
                CAPTURE(rank);
                for (const int threads : {1, 4}) {
                    QueryRequest req = makeRequest(tree, *index, 0, &query, threads);
                    req.rankMatches = rank;
                    req.cancel = live;
                    const QueryResult ok = runFileQuery(req);
                    CHECK_FALSE(ok.cancelled);
                    CHECK_FALSE(ok.invalid);
                    CHECK(ok.generation == 31);

                    req.cancel = stale;
                    const QueryResult cancelled = runFileQuery(req);
                    CHECK(cancelled.cancelled);
                    CHECK_FALSE(cancelled.invalid);
                    CHECK(cancelled.generation == 31);
                    CHECK(cancelled.rows.empty());
                    CHECK(cancelled.ranking.empty());
                    CHECK(cancelled.ranking.tierCount == MatchRanking{}.tierCount);
                }
            }
        }
    }

    // Mid-scan cancellation (ranked and unranked, 1 and 4 workers).
    {
        RandomTree tree(20000, 800000, 43);
        const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
        REQUIRE(index);
        const FileQuery query = fileNameQuery("a b c d e f g h");
        const int threadsBefore = processThreadCount();
        using Clock = std::chrono::steady_clock;

        auto runBumped = [&](auto job, std::chrono::microseconds delay) {
            std::atomic<uint64_t> current{0};
            const CancelTicket ticket{&current, 0};
            std::jthread bumper([&] {
                std::this_thread::sleep_for(delay);
                current.fetch_add(1, std::memory_order_relaxed);
            });
            return job(ticket);
        };

        for (const bool rank : {false, true}) {
            CAPTURE(rank);
            for (const int threads : {1, 4}) {
                CAPTURE(threads);
                QueryRequest req = makeRequest(tree, *index, 0, &query, threads);
                req.rankMatches = rank;
                auto fullTime = std::chrono::microseconds::max();
                for (int rep = 0; rep < 2; ++rep) {
                    const auto start = Clock::now();
                    REQUIRE_FALSE(runFileQuery(req).cancelled);
                    fullTime = std::min(fullTime, std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start));
                }
                MESSAGE("filename filter rank=" << rank << " threads=" << threads << " full run " << fullTime.count() << " us");
                bool sawCancel = false;
                for (int attempt = 0; attempt < 8 && !sawCancel; ++attempt) {
                    const auto delay = std::max(std::chrono::microseconds(50), fullTime / (5 + attempt));
                    const QueryResult res = runBumped([&](CancelTicket ticket) {
                        req.cancel = ticket;
                        return runFileQuery(req);
                    }, delay);
                    if (res.cancelled) {
                        CHECK(res.rows.empty());
                        CHECK(res.ranking.empty());
                        CHECK(res.ranking.tierCount == MatchRanking{}.tierCount);
                        sawCancel = true;
                    }
                    CHECK(processThreadCount() == threadsBefore);
                }
                CHECK(sawCancel);
            }
        }
    }
}
