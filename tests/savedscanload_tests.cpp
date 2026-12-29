#include "savedscantesthelpers.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <thread>

#include <zlib.h>

#include "filecategorizer.h"
#include "savedscan/gzip.h"
#include "savedscan/jsonreader.h"
#include "savedscan/treebuilder.h"
#include "scanner.h"
#include "treeops.h"

namespace {

using namespace ldirstat;
using namespace ldirstat::test;

struct Loaded {
    std::unique_ptr<LoadProgress> progress = std::make_unique<LoadProgress>();
    std::unique_ptr<LoadedScan> scan = std::make_unique<LoadedScan>();
    SavedScanError error;

    const DirEntry &root() const { return scan->entries[scan->root]; }
    std::string_view name(const DirEntry &entry) const { return scan->names.get(entry.name); }

    // The entry at a path below the root, such as "sub/file".
    const DirEntry &at(std::string_view path) const {
        EntryRef ref = scan->root;
        while (!path.empty()) {
            const std::string_view part = path.substr(0, path.find('/'));
            path.remove_prefix(std::min(part.size() + 1, path.size()));
            REQUIRE(scan->entries[ref].isDir());
            ref = scan->entries[ref].firstChild;
            while (ref.valid() && name(scan->entries[ref]) != part)
                ref = scan->entries[ref].nextSibling;
            CAPTURE(part);
            REQUIRE(ref.valid());
        }
        return scan->entries[ref];
    }
};

Loaded loadFrom(int fd, int workers = 4, const std::stop_token &stop = {}) {
    Loaded result;
    result.error = loadScan(fd, *result.scan, workers, stop, *result.progress);
    return result;
}

void writeAll(int fd, std::string_view data) {
    REQUIRE(::pwrite(fd, data.data(), data.size(), 0) == static_cast<ssize_t>(data.size()));
}

Loaded load(std::string_view file, int workers = 4) {
    const TempFile temp;
    writeAll(temp.fd(), file);
    return loadFrom(temp.fd(), workers);
}

Loaded loadValid(std::string_view file) {
    Loaded result = load(file);
    CAPTURE(result.error.offset);
    REQUIRE(result.error.kind == Kind::None);
    return result;
}

std::string savedFile(const Tree &tree) {
    const TempFile file;
    Counters counters;
    REQUIRE(save(tree, file.fd(), counters).kind == Kind::None);
    return file.contents();
}

// One gzip member, optionally with a header of its own.
std::string gzip(std::string_view text, gz_header *header = nullptr) {
    z_stream stream{};
    REQUIRE(deflateInit2(&stream, 6, Z_DEFLATED, 31, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    if (header != nullptr) REQUIRE(deflateSetHeader(&stream, header) == Z_OK);
    std::string out(text.size() + 200000, '\0');
    stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(text.data()));
    stream.avail_in = static_cast<uInt>(text.size());
    stream.next_out = reinterpret_cast<Bytef *>(out.data());
    stream.avail_out = static_cast<uInt>(out.size());
    REQUIRE(deflate(&stream, Z_FINISH) == Z_STREAM_END);
    out.resize(stream.total_out);
    deflateEnd(&stream);
    return out;
}

// A document with these entries below the root.
std::string document(std::string_view entries, std::string_view metadata = R"("progname":"x")") {
    return "[1,2,{" + std::string(metadata) + "},\n[{\"name\":\"/r\",\"dev\":1}" + std::string(entries) + "]]";
}
std::string nativeDocument(std::string_view entries) {
    return document(entries, R"("ld_version":1)");
}

std::string repeat(std::string_view text, size_t count) {
    std::string out;
    out.reserve(text.size() * count);
    for (size_t i = 0; i < count; ++i)
        out += text;
    return out;
}

// Checks everything that a load restores, without recursion.
void checkSame(const DirEntryStore &entriesA,
               const NameStore &namesA,
               EntryRef rootA,
               const DirEntryStore &entriesB,
               const NameStore &namesB,
               EntryRef rootB) {
    size_t differences = 0;
    std::vector<std::pair<EntryRef, EntryRef>> stack{{rootA, rootB}};
    while (!stack.empty() && differences < 10) {
        const auto [refA, refB] = stack.back();
        stack.pop_back();
        const DirEntry &a = entriesA[refA];
        const DirEntry &b = entriesB[refB];
        bool same = namesA.get(a.name) == namesB.get(b.name) && a.type == b.type && a.flags == b.flags && a.mode == b.mode
                    && a.allocatedSize == b.allocatedSize && a.apparentSize == b.apparentSize && a.fileCount == b.fileCount
                    && a.dirCount == b.dirCount // also the modification time and the link count of a file
                    && a.fileType == b.fileType && a.scanErrno == b.scanErrno;
        if (a.isFile() && b.isFile() && a.hardLinks > 1) same = same && a.inode() == b.inode();
        if (a.isDir() && b.isDir()) {
            same = same && a.childCount == b.childCount;
            EntryRef childA = a.firstChild;
            EntryRef childB = b.firstChild;
            for (; childA.valid() && childB.valid();
                 childA = entriesA[childA].nextSibling, childB = entriesB[childB].nextSibling) {
                same = same && entriesB[childB].parent == refB;
                stack.emplace_back(childA, childB);
            }
            same = same && !childA.valid() && !childB.valid();
        }
        if (same) continue;
        ++differences;
        CAPTURE(namesA.get(a.name));
        CHECK(same);
    }
    CHECK(differences == 0);
}

// Scans store children by size, so only a sorted tree can be the same after loading.
void sortTree(Tree &tree) {
    std::vector<SortEntry> scratch;
    for (const EntryRef ref : tree.order)
        if (tree[ref].isDir()) sortDirectoryChildren(tree.entries, ref, scratch);
}

struct Parsed {
    LoadedScan scan;
    SavedScanInfo info;
    SavedScanError error;
};

// Parses text in chunks of the given sizes, each in memory of its own, so that sanitizers find any use of an old one.
std::unique_ptr<Parsed> parse(std::string_view text,
                              const std::function<size_t()> &chunkSize,
                              uint64_t memoryLimit = std::numeric_limits<uint64_t>::max()) {
    auto result = std::make_unique<Parsed>();
    LoadProgress progress;
    detail::TreeBuilder tree(result->scan, memoryLimit, progress);
    std::unique_ptr<char[]> buffer;
    detail::JsonReader reader([&](detail::TextChunk &chunk) -> SavedScanError {
        const size_t size = std::min(chunkSize(), text.size());
        buffer = std::make_unique_for_overwrite<char[]>(detail::TextChunk::kHeadroom + size + detail::TextChunk::kTailroom);
        chunk = {buffer.get() + detail::TextChunk::kHeadroom, size};
        text.copy(chunk.data, size);
        text.remove_prefix(size);
        return {};
    }, tree);
    result->error = reader.read();
    if (result->error.kind == Kind::None) result->error.kind = tree.finish(1, {});
    result->info = reader.info();
    return result;
}

} // namespace

TEST_CASE("load: a saved tree is the same after loading") {
    Tree tree("/home/x/.cache/y");
    tree.info.scannedAt = 1797984823;
    tree.info.modifiedAfterScan = true;
    tree[tree.root].apparentSize = 4096;
    tree[tree.root].allocatedSize = 4096;

    const EntryRef text = tree.file(tree.root, "a.txt", 1000, 4096);
    tree[text].setModifiedMinutes(29833333);
    const EntryRef tool = tree.add(tree.root, "tool", EntryType::File, 0104755, 10, 512);
    tree[tool].setModifiedMinutes(std::numeric_limits<uint32_t>::max());
    const EntryRef sub = tree.add(tree.root, "sub", EntryType::Directory, 041777, 6, 512);
    for (const uint32_t links : {2u, 3u, 513u}) {
        const EntryRef link = tree.file(sub, "link" + std::to_string(links), 30001, 12345 * uint64_t{512} / links);
        tree[link].hardLinks = links;
        tree[link].setInode(UINT64_MAX - links);
    }
    tree.add(sub, "symlink", EntryType::Symlink, 0120777, 4);
    tree.add(sub, "fifo", EntryType::Other, 0010600);
    tree.dir(sub, "empty");
    tree.add(tree.root, "mnt", EntryType::MountPoint, 040755);
    const EntryRef sameDevice = tree.add(tree.root, "bind", EntryType::Directory, 040755, 10, 20480);
    const EntryRef otherDevice = tree.add(tree.root, "usb", EntryType::Directory, 040755, 10, 16384);
    for (const EntryRef mount : {sameDevice, otherDevice}) {
        tree[mount].flags |= DirEntry::kContinuedMountFlag;
        tree.file(mount, "file", 5, 512);
    }
    tree.devices.emplace_back(sameDevice, 2049);
    tree.devices.emplace_back(otherDevice, UINT64_MAX);
    const EntryRef cache = tree.dir(tree.root, "cache");
    for (const std::string_view name :
         {"caf\xe9", "\xff\xfe", "p\xc3\xa4\xe6\x97\xa5\xf0\x9f\x93\x81", "q\"\\\b\n\x01\x7f", "[bytes-ff]", "...", " "})
        tree.file(cache, name, 1, 512);

    const EntryRef problems = tree.dir(tree.root, "problems");
    const auto problem = [&](std::string_view name, EntryType type, uint16_t mode, ScanProblem kind, uint16_t error) {
        const EntryRef ref = tree.add(problems, name, type, mode);
        tree[ref].setScanProblem(kind);
        tree[ref].scanErrno = error;
        if (type == EntryType::File) tree[ref].hardLinks = 0; // as after a failed stat
    };
    problem("f", EntryType::File, 0, ScanProblem::StatFailed, EACCES);
    problem("l", EntryType::Symlink, 0, ScanProblem::StatFailed, EIO);
    problem("o", EntryType::Other, 0, ScanProblem::StatFailed, 0);
    problem("d", EntryType::Directory, 0, ScanProblem::StatFailed, UINT16_MAX);
    problem("open", EntryType::Directory, 040700, ScanProblem::OpenFailed, EACCES);
    problem("read", EntryType::Directory, 040755, ScanProblem::ReadFailed, EIO);
    problem("cut", EntryType::Directory, 040755, ScanProblem::Truncated, 0);
    problem("skipped", EntryType::Directory, 040755, ScanProblem::NotScanned, 0);
    problem("foreign", EntryType::Directory, 040755, ScanProblem::ImportedError, 0);
    tree[problems].flags |= DirEntry::kIncompleteSubtreeFlag;
    tree[tree.root].flags |= DirEntry::kIncompleteSubtreeFlag;

    tree.finish();
    sortTree(tree);
    // What the scanner derives from names and places in the tree.
    for (const EntryRef ref : tree.order) {
        DirEntry &entry = tree[ref];
        if (entry.isDir()) entry.setCacheSubtree(true); // the root is below .cache
        if (entry.isFile()) entry.fileType = classifyFile(tree.names.get(entry.name), entry.mode, true);
    }

    // "foreign" has no reason in the file, so it loads like the error of another program.
    const std::string file = savedFile(tree);
    const Loaded loaded = loadValid(file);
    for (const EntryRef ref : tree.order)
        if (tree[ref].scanProblem() == ScanProblem::ImportedError) tree[ref].setScanProblem(ScanProblem::ReadFailed);
    checkSame(tree.entries, tree.names, tree.root, loaded.scan->entries, loaded.scan->names, loaded.scan->root);

    CHECK(loaded.at("a.txt").fileType != FileType::Cache);
    CHECK(loaded.at("tool").fileType == FileType::Executable);
    CHECK(loaded.at("bind").flags == (DirEntry::kContinuedMountFlag | DirEntry::kCacheSubtreeFlag));
    CHECK(loaded.scan->problems.refs.size() == 9);
    for (const EntryRef ref : loaded.scan->problems.refs)
        CHECK(loaded.scan->entries[ref].hasDirectProblem());

    const SavedScanInfo &info = loaded.scan->info;
    CHECK(info.program == "ldirstat");
    CHECK(info.version == "1.2.3");
    CHECK(info.scannedAt == 1797984823);
    CHECK(info.exportedAt == 1797984910);
    CHECK(info.modifiedAfterScan);
    CHECK_FALSE(info.hasForeignEstimates);
}

TEST_CASE("load: a live scan is the same after loading") {
    std::string path = "/tmp/ldirstat-savedscan-XXXXXX";
    REQUIRE(::mkdtemp(path.data()) != nullptr);
    const auto at = [&](std::string_view name) {
        return path + "/" + std::string(name);
    };
    const std::vector<std::string> dirs{at("d"), at("d/cache"), at("empty")};
    for (const std::string &dir : dirs)
        REQUIRE(::mkdir(dir.c_str(), 0700) == 0);
    std::vector<std::string> files;
    for (int i = 0; i < 100; ++i) {
        files.push_back(at((i % 3 == 0 ? "d/cache/f" : "d/f") + std::to_string(i)));
        const int fd = ::open(files.back().c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, i % 2 == 0 ? 0600 : 0700);
        REQUIRE(fd >= 0);
        REQUIRE(::ftruncate(fd, i * 1000) == 0);
        ::close(fd);
    }
    files.push_back(at("link"));
    REQUIRE(::link(files.front().c_str(), files.back().c_str()) == 0);
    files.push_back(at("caf\xe9"));
    REQUIRE(::symlink("target", files.back().c_str()) == 0);
    files.push_back(at("fifo"));
    REQUIRE(::mkfifo(files.back().c_str(), 0600) == 0);

    DirEntryStore entries;
    NameStore names;
    Scanner scanner(entries, names);
    const EntryRef root = scanner.scan(path, 4);
    for (const std::string &file : files)
        ::unlink(file.c_str());
    for (const std::string &dir : {dirs[1], dirs[0], dirs[2], path})
        ::rmdir(dir.c_str());
    REQUIRE(root.valid());
    scanner.propagate(root);
    scanner.sortBySize(4);

    const TempFile output;
    Counters counters;
    REQUIRE(saveScan(output.fd(), entries, names, root, scanner.devices(), {}, 4, {}, counters.entries, counters.bytes).kind
            == Kind::None);
    REQUIRE(::lseek(output.fd(), 0, SEEK_SET) == 0);
    const Loaded loaded = loadFrom(output.fd());
    REQUIRE(loaded.error.kind == Kind::None);
    checkSame(entries, names, root, loaded.scan->entries, loaded.scan->names, loaded.scan->root);
}

TEST_CASE("load: a large tree with any number of workers, compressed or plain") {
    // Without the chain of 20,000 directories, which is deeper than any scan can be.
    Tree tree;
    const EntryRef wide = tree.dir(tree.root, "wide");
    for (int i = 0; i < 50000; ++i)
        tree.file(wide, "file " + std::to_string(i * 7919LL), i, i % 1000 * 512);
    for (int i = 0; i < 1000; ++i) {
        const EntryRef dir = tree.dir(tree.root, "dir" + std::to_string(i));
        for (int k = 0; k < 40; ++k)
            tree.file(dir, "f" + std::to_string(k) + ".txt", 100, k * i % 37 * 4096);
    }
    tree.finish();
    const std::string file = savedFile(tree); // not in order of size
    sortTree(tree);
    for (const EntryRef ref : tree.order)
        if (tree[ref].isFile()) tree[ref].fileType = classifyFile(tree.names.get(tree[ref].name), tree[ref].mode, false);

    for (const int workers : {0, 1, 8, 100}) {
        CAPTURE(workers);
        const Loaded loaded = load(file, workers);
        REQUIRE(loaded.error.kind == Kind::None);
        checkSame(tree.entries, tree.names, tree.root, loaded.scan->entries, loaded.scan->names, loaded.scan->root);
    }

    // The same document from a pipe, without compression and with another program's compression.
    std::string text;
    std::atomic<uint64_t> bytesRead{0};
    {
        const TempFile temp;
        writeAll(temp.fd(), file);
        detail::GzipReader reader(temp.fd(), bytesRead);
        std::vector<char> buffer(100000);
        size_t count = 0;
        while (reader.read(buffer.data(), buffer.size(), count).kind == Kind::None && count != 0)
            text.append(buffer.data(), count);
        CHECK(bytesRead == file.size());
    }
    for (const std::string &data : {text, gzip(text)}) {
        Pipe pipe;
        const std::jthread writer([&] {
            for (std::string_view rest = data; !rest.empty();) {
                const ssize_t count = ::write(pipe.write, rest.data(), std::min<size_t>(rest.size(), 12345));
                if (count <= 0) break;
                rest.remove_prefix(static_cast<size_t>(count));
            }
            pipe.closeWrite();
        });
        const Loaded loaded = loadFrom(pipe.read);
        REQUIRE(loaded.error.kind == Kind::None);
        checkSame(tree.entries, tree.names, tree.root, loaded.scan->entries, loaded.scan->names, loaded.scan->root);
    }
}

// Exports of the same directory, except for shorter root names and rounded times. It had a tmpfs at "mnt" and a file
// of it mounted at "hosts".
TEST_CASE("load: ncdu exports") {
    const std::string extended = R"([1,2,{"progname":"ncdu","progver":"1.22","timestamp":1798360596},
[{"name":"/tree","asize":320,"dev":41,"uid":0,"gid":0,"mode":16877,"mtime":1798360596},
{"name":"hosts","dev":94,"uid":0,"gid":0,"mode":33188,"mtime":1798360596,"excluded":"otherfs"},
{"name":"big","asize":102400,"dsize":102400,"uid":0,"gid":0,"mode":33188,"mtime":1798360596},
{"name":"old","uid":0,"gid":0,"mode":33188,"mtime":18446744073551774416},
{"name":"script","asize":10,"dsize":4096,"uid":0,"gid":0,"mode":33261,"mtime":1798360596},
{"name":"del\u007f<&>","asize":1,"dsize":4096,"uid":0,"gid":0,"mode":33188,"mtime":1798360596},
{"name":"caf)"
                                 "\xe9"
                                 R"(","asize":1,"dsize":4096,"uid":0,"gid":0,"mode":33188,"mtime":1798360596},
{"name":"fifo","uid":0,"gid":0,"mode":4516,"mtime":1798360596,"notreg":true},
{"name":"sym","asize":5,"uid":0,"gid":0,"mode":41471,"mtime":1798360596,"notreg":true},
{"name":"a.txt","asize":6,"dsize":4096,"uid":0,"gid":0,"mode":33188,"mtime":1798360596,"ino":1881990,"hlnkc":true,"nlink":2},
[{"name":"mnt","dev":94,"uid":0,"gid":0,"mode":17407,"mtime":1798360596,"excluded":"otherfs"}],
[{"name":"locked","asize":40,"uid":0,"gid":0,"mode":16384,"mtime":1798360596,"read_error":true}],
[{"name":"sub","asize":80,"uid":0,"gid":0,"mode":16877,"mtime":1798360596},
{"name":"link","asize":6,"dsize":4096,"uid":0,"gid":0,"mode":33188,"mtime":1798360596,"ino":1881990,"hlnkc":true,"nlink":2},
[{"name":".cache","asize":60,"uid":0,"gid":0,"mode":16877,"mtime":1798360596},
{"name":"blob","asize":1,"dsize":4096,"uid":0,"gid":0,"mode":33188,"mtime":1798360596}]]]])";
    for (const std::string &file : {extended, gzip(extended)}) {
        const Loaded scan = loadValid(file);
        CHECK(scan.scan->info.program == "ncdu");
        CHECK(scan.scan->info.version == "1.22");
        CHECK(scan.scan->info.exportedAt == 1798360596);
        CHECK(scan.scan->info.scannedAt == 0);
        CHECK_FALSE(scan.scan->info.hasForeignEstimates);

        CHECK(scan.root().allocatedSize == 102400 + 5 * 4096); // both links together count once
        CHECK(scan.root().apparentSize == 320 + 102400 + 10 + 1 + 1 + 5 + 3 + 40 + 80 + 3 + 60 + 1);
        CHECK(scan.root().fileCount == 8);
        CHECK(scan.root().dirCount == 4);
        CHECK(scan.root().childCount == 12);
        CHECK(scan.root().hasIncompleteTotal());
        CHECK_FALSE(scan.root().hasDirectProblem());
        CHECK(scan.root().uid == DirEntry::kUnknownOwner);
        CHECK(scan.root().gid == DirEntry::kUnknownOwner);

        CHECK(scan.at("mnt").type == EntryType::MountPoint);
        CHECK_FALSE(scan.at("mnt").hasIncompleteTotal());
        CHECK(scan.at("hosts").type == EntryType::Other); // not a directory that a scan could continue in
        CHECK(scan.at("hosts").scanProblem() == ScanProblem::Excluded);
        CHECK(scan.at("locked").scanProblem() == ScanProblem::ReadFailed);
        CHECK(scan.scan->problems.refs.size() == 2);

        CHECK(scan.at("old").modifiedMinutes() == 0);
        CHECK(scan.at("big").modifiedMinutes() == 1798360596 / 60);
        CHECK(scan.at("script").fileType == FileType::Executable);
        CHECK(scan.at("sub/.cache/blob").fileType == FileType::Cache);
        CHECK(scan.at("del\x7f<&>").isFile());
        CHECK(scan.at("caf\xe9").isFile());
        CHECK(scan.at("fifo").type == EntryType::Other);
        CHECK(scan.at("sym").type == EntryType::Symlink);
        CHECK(scan.at("a.txt").allocatedSize == 2048);
        CHECK(scan.at("a.txt").hardLinks == 2);
        CHECK(scan.at("sub/link").inode() == 1881990);
        CHECK(scan.name(scan.scan->entries[scan.root().firstChild]) == "big");
    }

    // Without -e and -x.
    const Loaded scan = loadValid(R"([1,2,{"progname":"ncdu","progver":"1.22","timestamp":1798360596},
[{"name":"/tree","asize":320,"dev":41},
{"name":"hosts","asize":2,"dsize":4096,"dev":94},
{"name":"script","asize":10,"dsize":4096},
{"name":"sym","asize":5,"notreg":true},
{"name":"a.txt","asize":6,"dsize":4096,"ino":1881990,"hlnkc":true,"nlink":2},
[{"name":"mnt","asize":100,"dev":94},
{"name":"hostsrc","asize":2,"dsize":4096},
[{"name":"d","asize":40}]],
[{"name":"sub","asize":80}]]])");
    CHECK(scan.at("mnt").type == EntryType::Directory);
    CHECK(scan.at("mnt").isMountBoundary());
    CHECK_FALSE(scan.at("mnt/d").isMountBoundary());
    CHECK_FALSE(scan.at("sub").isMountBoundary());
    CHECK(scan.at("hosts").isFile());
    CHECK(scan.at("hosts").hardLinks == 1);
    CHECK(scan.at("sym").type == EntryType::Other);
    CHECK(scan.at("script").fileType == FileType::Unknown);
    CHECK(scan.at("a.txt").modifiedMinutes() == 0);
    CHECK(scan.scan->problems.refs.empty());
}

// Exports of ncdu 2.9.1, unchanged except for the final line break. It ran without permission to read "locked" or to
// enter "nostat". The directory had a tmpfs at "mnt" and a file from another filesystem mounted at "hosts".
TEST_CASE("load: ncdu 2.9.1 export with -e, -x and an excluded pattern") {
    const std::string text = R"([1,2,{"progname":"ncdu","progver":"2.9.1","timestamp":1798367142},
[{"name":"/tree","asize":320,"dev":106,"uid":0,"gid":0,"mode":16877,"mtime":1798367142},
{"name":"skip.pat","excluded":"pattern"},
{"name":"sym","asize":5,"notreg":true,"uid":0,"gid":0,"mode":41471,"mtime":1798367142},
{"name":"fifo","notreg":true,"uid":0,"gid":0,"mode":4516,"mtime":1798367142},
{"name":"old","uid":0,"gid":0,"mode":33188,"mtime":0},
{"name":"del\u007f<&>","asize":1,"dsize":4096,"uid":0,"gid":0,"mode":33188,"mtime":1798367142},
{"name":"caf)"
                             "\xe9"
                             R"(","asize":1,"dsize":4096,"uid":0,"gid":0,"mode":33188,"mtime":1798367142},
{"name":"script","asize":10,"dsize":4096,"uid":0,"gid":0,"mode":33261,"mtime":1798367142},
{"name":"big","asize":102400,"dsize":102400,"uid":0,"gid":0,"mode":33188,"mtime":1798367142},
{"name":"a.txt","asize":6,"dsize":4096,"ino":8,"hlnkc":true,"nlink":2,"uid":0,"gid":0,"mode":33188,"mtime":1798367142},
[{"name":"hosts","excluded":"otherfs"}],
[{"name":"nostat","asize":60,"uid":0,"gid":0,"mode":16676,"mtime":1798367142},
{"name":"f","read_error":true}],
[{"name":"locked","asize":40,"uid":0,"gid":0,"mode":16384,"mtime":1798367142,"read_error":true}],
[{"name":"mnt","excluded":"otherfs"}],
[{"name":"sub","asize":80,"uid":0,"gid":0,"mode":16877,"mtime":1798367142},
{"name":"link","asize":6,"dsize":4096,"ino":8,"hlnkc":true,"nlink":2,"uid":0,"gid":0,"mode":33188,"mtime":1798367142},
[{"name":".cache","asize":60,"uid":0,"gid":0,"mode":16877,"mtime":1798367142},
{"name":"blob","asize":1,"dsize":4096,"uid":0,"gid":0,"mode":33188,"mtime":1798367142}]]]])";
    for (const std::string &file : {text, gzip(text)}) {
        const Loaded scan = loadValid(file);
        CHECK(scan.scan->info.program == "ncdu");
        CHECK(scan.scan->info.version == "2.9.1");
        CHECK(scan.scan->info.exportedAt == 1798367142);
        CHECK_FALSE(scan.scan->info.hasForeignEstimates);

        CHECK(scan.root().allocatedSize == 102400 + 5 * 4096); // both links together count once
        CHECK(scan.root().apparentSize == 320 + 5 + 1 + 1 + 10 + 102400 + 3 + 60 + 40 + 80 + 3 + 60 + 1);
        CHECK(scan.root().childCount == 14);
        CHECK(scan.root().fileCount == 9);
        CHECK(scan.root().dirCount == 6);
        CHECK(scan.root().hasIncompleteTotal());

        CHECK(scan.at("mnt").type == EntryType::MountPoint);
        CHECK(scan.at("hosts").type == EntryType::MountPoint); // ncdu 2 does not tell that it is a file
        CHECK(scan.at("skip.pat").type == EntryType::Other);
        CHECK(scan.at("skip.pat").scanProblem() == ScanProblem::Excluded);
        CHECK(scan.at("locked").scanProblem() == ScanProblem::ReadFailed);
        CHECK(scan.at("nostat/f").isFile());
        CHECK(scan.at("nostat/f").scanProblem() == ScanProblem::ImportedError);
        CHECK(scan.scan->problems.refs.size() == 3);

        CHECK(scan.root().mode == 16877);
        CHECK(scan.at("sym").type == EntryType::Symlink);
        CHECK(scan.at("fifo").type == EntryType::Other);
        CHECK(scan.at("script").fileType == FileType::Executable);
        CHECK(scan.at("old").modifiedMinutes() == 0);
        CHECK(scan.at("big").modifiedMinutes() == 1798367142 / 60);
        CHECK(scan.at("del\x7f<&>").isFile());
        CHECK(scan.at("caf\xe9").isFile());
        CHECK(scan.at("a.txt").hardLinks == 2);
        CHECK(scan.at("sub/link").allocatedSize == 2048);
        CHECK(scan.at("sub/link").inode() == 8);
    }
}

TEST_CASE("load: ncdu 2.9.1 export without options") {
    const std::string text = R"([1,2,{"progname":"ncdu","progver":"2.9.1","timestamp":1798367142},
[{"name":"/tree","asize":320,"dev":106},
{"name":"skip.pat","asize":2,"dsize":4096},
{"name":"sym","asize":5,"notreg":true},
{"name":"fifo","notreg":true},
{"name":"old"},
{"name":"del\u007f<&>","asize":1,"dsize":4096},
{"name":"caf)"
                             "\xe9"
                             R"(","asize":1,"dsize":4096},
{"name":"script","asize":10,"dsize":4096},
{"name":"big","asize":102400,"dsize":102400},
{"name":"a.txt","asize":6,"dsize":4096,"ino":8,"hlnkc":true,"nlink":2},
{"name":"hosts","asize":2,"dsize":4096},
[{"name":"nostat","asize":60},
{"name":"f","read_error":true}],
[{"name":"locked","asize":40,"read_error":true}],
[{"name":"mnt","asize":80,"dev":108},
[{"name":"d","asize":40}],
{"name":"hostsrc","asize":2,"dsize":4096}],
[{"name":"sub","asize":80},
{"name":"link","asize":6,"dsize":4096,"ino":8,"hlnkc":true,"nlink":2},
[{"name":".cache","asize":60},
{"name":"blob","asize":1,"dsize":4096}]]]])";
    for (const std::string &file : {text, gzip(text)}) {
        const Loaded scan = loadValid(file);
        CHECK(scan.scan->info.version == "2.9.1");
        CHECK_FALSE(scan.scan->info.hasForeignEstimates);

        CHECK(scan.root().allocatedSize == 102400 + 8 * 4096);
        CHECK(scan.root().apparentSize == 320 + 2 + 5 + 1 + 1 + 10 + 102400 + 3 + 2 + 60 + 40 + 80 + 40 + 2 + 80 + 3 + 60 + 1);
        CHECK(scan.root().childCount == 14);
        CHECK(scan.root().fileCount == 12);
        CHECK(scan.root().dirCount == 6);

        CHECK(scan.at("mnt").type == EntryType::Directory);
        CHECK(scan.at("mnt").isMountBoundary());
        CHECK_FALSE(scan.at("sub").isMountBoundary());
        CHECK(scan.at("hosts").isFile());
        CHECK(scan.at("sym").type == EntryType::Other); // no mode
        CHECK(scan.at("a.txt").modifiedMinutes() == 0);
        CHECK(scan.at("sub/link").allocatedSize == 2048);
        CHECK(scan.at("locked").scanProblem() == ScanProblem::ReadFailed);
        CHECK(scan.at("nostat/f").scanProblem() == ScanProblem::ImportedError);
        CHECK(scan.scan->problems.refs.size() == 2);
    }
}

// Forms that the exports above do not have.
TEST_CASE("load: entries without a stat") {
    const Loaded scan = loadValid(document(R"(,{"name":"pat","excluded":"pattern"},{"name":"mnt","excluded":"otherfs"}
,{"name":"old","excluded":"othfs"},{"name":"proc","excluded":"kernfs"},{"name":"bad","read_error":true}
,[{"name":"dir","excluded":"kernfs","asize":4096,"dsize":4096}],[{"name":"fl","excluded":"frmlnk"}])"));
    CHECK(scan.at("mnt").type == EntryType::MountPoint);
    CHECK(scan.at("old").type == EntryType::MountPoint);
    CHECK(scan.at("pat").type == EntryType::Other);
    CHECK(scan.at("pat").scanProblem() == ScanProblem::Excluded);
    CHECK(scan.at("proc").scanProblem() == ScanProblem::Excluded);
    CHECK(scan.at("dir").type == EntryType::Directory);
    CHECK(scan.at("dir").scanProblem() == ScanProblem::Excluded);
    CHECK(scan.at("fl").type == EntryType::Directory);
    CHECK(scan.at("bad").isFile());
    CHECK(scan.at("bad").scanProblem() == ScanProblem::ImportedError);
    CHECK(scan.root().allocatedSize == 0);
    CHECK(scan.root().dirCount == 4);
    CHECK(scan.root().fileCount == 1);
    CHECK(scan.root().hasIncompleteTotal());
    CHECK(scan.scan->problems.refs.size() == 5);
}

TEST_CASE("load: gdu export") {
    const std::string text =
        "[1,2,{\"progname\":\"gdu\",\"progver\":\"5.36.1\",\"timestamp\":1798360596},\n"
        R"([{"name":"/tree","mtime":1798360596},
{"name":"a.txt","asize":6,"dsize":4096,"mtime":1798360596,"ino":1881990,"hlnkc":true},
{"name":"big","asize":102400,"dsize":102400,"mtime":1798360596},
)"
        "{\"name\":\"caf\xef\xbf\xbd\",\"asize\":1,\"dsize\":4096,\"mtime\":1798360596},\n"
        "{\"name\":\"del\x7f\\u003c\\u0026\\u003e\",\"asize\":1,\"dsize\":4096,\"mtime\":1798360596},\n"
        R"({"name":"fifo","mtime":1798360596},
{"name":"old","mtime":-157777200},
{"name":"sym","asize":5,"mtime":1798360596,"notreg":true},
[{"name":"locked","mtime":1798360596}
],
[{"name":"sub","mtime":1798360596},
{"name":"link","asize":6,"dsize":4096,"mtime":1798360596,"ino":1881990,"hlnkc":true},
[{"name":".cache","mtime":1798360596},
{"name":"blob","asize":1,"dsize":4096,"mtime":1798360596}]]]]
)";
    for (const std::string &file : {text, gzip(text)}) {
        const Loaded scan = loadValid(file);
        CHECK(scan.scan->info.program == "gdu");
        CHECK(scan.scan->info.hasForeignEstimates);
        CHECK(scan.root().allocatedSize == 102400 + 4 * 4096);
        CHECK(scan.root().apparentSize == 102400 + 1 + 1 + 5 + 3 + 3 + 1);
        CHECK(scan.at("a.txt").hardLinks == 2);
        CHECK(scan.at("sub/link").allocatedSize == 2048);
        CHECK(scan.at("sub").allocatedSize == 2048 + 4096);
        CHECK(scan.at("old").modifiedMinutes() == 0);
        CHECK(scan.at("fifo").isFile());
        CHECK(scan.at("del\x7f<&>").isFile());
        CHECK(scan.at("caf\xef\xbf\xbd").isFile());
    }
}

TEST_CASE("load: hard links without a link count") {
    // Before the shares are known, "a" is larger than "b".
    const Loaded scan = loadValid(document(R"(,[{"name":"a","asize":1},
{"name":"1","asize":301,"dsize":3072,"ino":7,"hlnkc":true},
[{"name":"deep"},{"name":"2","asize":301,"dsize":3072,"ino":7,"hlnkc":true}],
{"name":"3","asize":301,"dsize":3072,"ino":7,"hlnkc":true,"nlink":0}],
[{"name":"b"},{"name":"file","dsize":3584},{"name":"x","dsize":512,"ino":7,"dev":2,"hlnkc":true}],
[{"name":"usb","dev":2},{"name":"x","dsize":512,"ino":7,"hlnkc":true},{"name":"outside","dsize":512,"ino":8,"hlnkc":true}],
{"name":"unknown1","dsize":512,"hlnkc":true},{"name":"unknown2","dsize":512,"hlnkc":true,"ino":0},
{"name":"plain","dsize":512,"ino":7})"));
    CHECK(scan.scan->info.hasForeignEstimates);
    CHECK(scan.at("a/1").allocatedSize == 1024);
    CHECK(scan.at("a/deep/2").hardLinks == 3);
    CHECK(scan.at("a/3").hardLinks == 3);
    CHECK(scan.at("a/deep").allocatedSize == 1024);
    CHECK(scan.at("a").allocatedSize == 3072);
    CHECK(scan.at("a").apparentSize == 1 + 3 * 100);
    CHECK(scan.at("b/x").allocatedSize == 256); // on the same device as usb/x
    CHECK(scan.at("usb/x").hardLinks == 2);
    CHECK(scan.at("usb/outside").hardLinks == 1);
    CHECK(scan.at("usb").allocatedSize == 768);
    CHECK(scan.at("unknown1").allocatedSize == 512);
    CHECK(scan.at("unknown2").hardLinks == 1);
    CHECK(scan.at("plain").hardLinks == 1);
    CHECK(scan.root().allocatedSize == 3072 + 3840 + 768 + 3 * 512);

    std::vector<std::string_view> order;
    for (EntryRef ref = scan.root().firstChild; ref.valid(); ref = scan.scan->entries[ref].nextSibling)
        order.push_back(scan.name(scan.scan->entries[ref]));
    CHECK(order == std::vector<std::string_view>{"b", "a", "usb", "unknown1", "unknown2", "plain"});

    CHECK_FALSE(
        loadValid(document(R"(,{"name":"a","dsize":512,"nlink":2},[{"name":"d","asize":1}])")).scan->info.hasForeignEstimates);
    CHECK(loadValid(document(R"(,{"name":"a","dsize":512,"nlink":2})")).at("a").allocatedSize == 256);
}

TEST_CASE("load: hard links of which only some have a link count") {
    const std::string counted = R"(,{"name":"a","asize":4096,"dsize":4096,"ino":7,"hlnkc":true,"nlink":2})";
    const std::string missing = R"(,{"name":"b","asize":4096,"dsize":4096,"ino":7,"hlnkc":true})";
    for (const std::string &entries : {counted + missing, missing + counted}) {
        const Loaded scan = loadValid(document(entries));
        CHECK(scan.at("a").allocatedSize == 2048);
        CHECK(scan.at("b").allocatedSize == 2048);
        CHECK(scan.at("b").hardLinks == 2);
        CHECK(scan.root().allocatedSize == 4096);
        CHECK(scan.root().apparentSize == 4096);
        CHECK(scan.scan->info.hasForeignEstimates);
    }

    // Links on two devices in turn. A link count alone also marks a link, but not without an inode number.
    const Loaded scan = loadValid(document(R"(,{"name":"1","dsize":6144,"ino":7,"nlink":3},
[{"name":"usb","dev":2},{"name":"1","dsize":4096,"ino":7,"nlink":2},{"name":"2","dsize":4096,"ino":7,"hlnkc":true},
{"name":"other","dsize":512,"ino":8,"hlnkc":true}],
[{"name":"d"},{"name":"2","dsize":6144,"ino":7,"hlnkc":true,"nlink":3},{"name":"3","dsize":6144,"ino":7,"hlnkc":true}],
{"name":"plain","dsize":512,"ino":7,"nlink":1},{"name":"unknown","dsize":512,"nlink":2})"));
    CHECK(scan.at("1").allocatedSize == 2048);
    CHECK(scan.at("d/2").allocatedSize == 2048);
    CHECK(scan.at("d/3").allocatedSize == 2048);
    CHECK(scan.at("d/3").hardLinks == 3);
    CHECK(scan.at("d").allocatedSize == 4096);
    CHECK(scan.at("usb/2").allocatedSize == 2048);
    CHECK(scan.at("usb/2").hardLinks == 2);
    CHECK(scan.at("usb/other").allocatedSize == 512);
    CHECK(scan.at("usb").allocatedSize == 4608);
    CHECK(scan.root().allocatedSize == 6144 + 4608 + 512 + 256);

    // The recorded counts stay as they are, also if they include links outside of the scan.
    const Loaded partial = loadValid(document(R"(,{"name":"a","dsize":4096,"ino":7,"nlink":4},
{"name":"b","dsize":4096,"ino":7,"hlnkc":true})"));
    CHECK(partial.at("a").allocatedSize == 1024);
    CHECK(partial.at("a").hardLinks == 4);
    CHECK(partial.at("b").allocatedSize == 2048);
}

TEST_CASE("load: ld fields only count with ld_version 1") {
    const std::string entries = R"(,{"name":"[bytes-ff]","ld_name_hex":"ff"},[{"name":"m","ld_mount":true}],
{"name":"s","read_error":true,"ld_problem":"stat","ld_errno":13,"ld_hint":"symlink"},
[{"name":"new","read_error":true,"ld_problem":"from the future","ld_errno":13}],
{"name":"fine","ld_problem":"stat","ld_errno":13,"ld_hint":"symlink"})";
    const std::string scanTime = R"("ld_scan":5,"ld_changed":true,)";
    // The version can come last.
    const Loaded native = loadValid(document(entries, scanTime + R"("ld_version":1)"));
    CHECK(native.scan->info.scannedAt == 5);
    CHECK(native.scan->info.modifiedAfterScan);
    CHECK(native.at("\xff").isFile());
    CHECK(native.at("m").isMountBoundary());
    CHECK(native.at("s").type == EntryType::Symlink);
    CHECK(native.at("s").scanProblem() == ScanProblem::StatFailed);
    CHECK(native.at("s").scanErrno == 13);
    CHECK(native.at("new").scanProblem() == ScanProblem::ImportedError);
    CHECK(native.at("fine").isFile());
    CHECK_FALSE(native.at("fine").hasDirectProblem());

    for (const std::string_view version : {"\"x\":1",
                                           "\"ld_version\":2",
                                           "\"ld_version\":1.0",
                                           "\"ld_version\":10",
                                           "\"ld_version\":\"1\"",
                                           "\"ld_version\":-1",
                                           "\"ld_version\":null"}) {
        CAPTURE(version);
        const Loaded foreign = loadValid(document(entries, scanTime + std::string(version)));
        CHECK(foreign.scan->info.scannedAt == 0);
        CHECK_FALSE(foreign.scan->info.modifiedAfterScan);
        CHECK(foreign.at("[bytes-ff]").isFile());
        CHECK_FALSE(foreign.at("m").isMountBoundary());
        CHECK(foreign.at("s").isFile());
        CHECK(foreign.at("s").scanProblem() == ScanProblem::ImportedError);
        CHECK(foreign.at("s").scanErrno == 0);
        CHECK(foreign.at("new").scanProblem() == ScanProblem::ReadFailed);
    }

    // Values that would be invalid are fine as unknown fields.
    for (const std::string_view metadata : {R"("ld_scan":-1)",
                                            R"("ld_scan":"x")",
                                            R"("ld_scan":1,"ld_scan":2)",
                                            R"("ld_scan":1.5)",
                                            R"("ld_scan":9223372036854775808)",
                                            R"("ld_changed":1)",
                                            R"("ld_changed":true,"ld_changed":true)"}) {
        CAPTURE(metadata);
        CHECK(load(document("", metadata)).error.kind == Kind::None);
        CHECK(load(document("", std::string(metadata) + R"(,"ld_version":1)")).error.kind == Kind::Damaged);
    }
    for (const std::string_view field : {R"("ld_errno":0)",
                                         R"("ld_errno":65536)",
                                         R"("ld_errno":-1)",
                                         R"("ld_errno":"x")",
                                         R"("ld_mount":1)",
                                         R"("ld_problem":1)",
                                         R"("ld_hint":true)",
                                         R"("ld_name_hex":"ff")",
                                         R"("ld_name_hex":1)",
                                         R"("ld_mount":true,"ld_mount":true)"}) {
        CAPTURE(field);
        const std::string entry = ",{\"name\":\"a\"," + std::string(field) + "}";
        CHECK(load(document(entry)).error.kind == Kind::None);
        CHECK(load(nativeDocument(entry)).error.kind == Kind::Damaged);
    }
}

TEST_CASE("load: names as hexadecimal bytes") {
    const auto kindOf = [](std::string_view name, std::string_view hex) {
        return load(nativeDocument(",{\"ld_name_hex\":\"" + std::string(hex) + "\",\"name\":\"" + std::string(name) + "\"}"))
            .error.kind;
    };
    CHECK(kindOf("[bytes-61ff]", "61ff") == Kind::None);
    CHECK(kindOf("[bytes-61ff]", "61fe") == Kind::Damaged);
    CHECK(kindOf("[bytes-61FF]", "61FF") == Kind::Damaged);
    CHECK(kindOf("[bytes-f]", "f") == Kind::Damaged);
    CHECK(kindOf("[bytes-zz]", "zz") == Kind::Damaged);
    CHECK(kindOf("[bytes-]", "") == Kind::Damaged);
    CHECK(kindOf("[bytes-", "") == Kind::Damaged);
    CHECK(kindOf("ff", "ff") == Kind::Damaged);
    CHECK(kindOf("/[bytes-ff]", "ff") == Kind::Damaged);
    // The decoded name follows the same rules as any other.
    CHECK(kindOf("[bytes-2e2e]", "2e2e") == Kind::Damaged);
    CHECK(kindOf("[bytes-61002f]", "61002f") == Kind::Damaged);
    CHECK(kindOf("[bytes-612f62]", "612f62") == Kind::Damaged);
    CHECK(kindOf("[bytes-" + repeat("ff", 4096) + "]", repeat("ff", 4096)) == Kind::None);
    CHECK(kindOf("[bytes-" + repeat("ff", 4097) + "]", repeat("ff", 4097)) == Kind::Damaged);

    Tree tree("/mnt/\xff");
    const Loaded loaded = loadValid(savedFile(tree));
    CHECK(loaded.name(loaded.root()) == "/mnt/\xff");
}

TEST_CASE("load: accepted documents") {
    const std::string file = R"(,{"name":"a"})";
    const auto entryWith = [](std::string_view field) {
        return document(",{\"name\":\"a\"," + std::string(field) + "}");
    };
    for (const std::string &text : std::vector<std::string>{
             document(""),
             document(file) + " \r\n\t\n",
             " \n[ 1 , 10000 , { } , [ { \"name\" : \"/r\" , \"asize\" : 5 } , { \"dsize\" : 7 , \"name\" : \"b\" } , [ { "
             "\"name\" : \"d\" } ] ] ] ",
             entryWith(R"("x":{"a":[1,-2.5e+3,{"b":null}],"c":{},"d":[[]]},"y":[],"z":true,"w":"q\u0041\n\/")"),
             entryWith("\"x\":[1,\n{\"name\":\"fake\"},\n[{\"name\":\"fake\"}]]"),
             entryWith(R"("x":1,"x":2)"),
             entryWith("\"x\":\"" + std::string(1000000, 'a') + "\""),
             entryWith("\"x\":" + std::string(4096, '[') + std::string(4096, ']')),
             entryWith("\"asize\":9223372036854775807"),
             entryWith("\"ino\":18446744073709551615,\"dev\":18446744073709551615,\"nlink\":4294967295"),
             entryWith("\"uid\":4294967295,\"gid\":4294967295,\"mode\":420"),
             document("").substr(0, document("").size() - 1) + ",{\"x\":[1]},2]", // ncdu ignores these too
             document(",{\"name\":\"" + std::string(4096, 'a') + "\"}"),
             document(repeat(",\n[{\"name\":\"d\"}", 4095) + std::string(4095, ']')),
         }) {
        CAPTURE(text.substr(0, 200));
        const Loaded loaded = load(text);
        CHECK(loaded.error.kind == Kind::None);
    }

    CHECK(
        loadValid(document(R"(,{"n\u0061me":"\ud83d\udcc1\u00e4\u65e5"})")).at("\xf0\x9f\x93\x81\xc3\xa4\xe6\x97\xa5").isFile());
    CHECK(loadValid(document(R"(,{"name":"a\ud800b\udc00\ud800\u0041"})"))
              .at("a\xef\xbf\xbd"
                  "b\xef\xbf\xbd\xef\xbf\xbd"
                  "A")
              .isFile());
}

TEST_CASE("load: modification times") {
    const auto minutes = [](std::string_view time) {
        return loadValid(document(",{\"name\":\"a\",\"mtime\":" + std::string(time) + "}")).at("a").modifiedMinutes();
    };
    CHECK(minutes("119") == 1);
    CHECK(minutes("119.999") == 1);
    CHECK(minutes("60.000000000000000000000000001") == 1);
    CHECK(minutes("0") == 0);
    CHECK(minutes("-631162800") == 0);
    CHECK(minutes("-0.5") == 0);
    CHECK(minutes("18446744073078388816") == 0);
    CHECK(minutes("18446744073709551615") == 0);
    CHECK(minutes("9223372036854775808") == 0);
    CHECK(minutes("99999999999999999999999") == 0);
    CHECK(minutes("9223372036854775807") == UINT32_MAX);
    CHECK(minutes("257698037759") == UINT32_MAX);

    const auto exported = [](std::string_view time) {
        return loadValid(document("", "\"timestamp\":" + std::string(time))).scan->info.exportedAt;
    };
    CHECK(exported("1797984910") == 1797984910);
    CHECK(exported("1797984910.7") == 1797984910);
    CHECK(exported("-5") == 0);
    CHECK(exported("18446744073709551615") == 0);
}

TEST_CASE("load: rejected documents") {
    struct Case {
        std::string text;
        Kind kind;
        std::optional<uint64_t> offset = std::nullopt;
    };
    const auto entry = [](std::string_view fields, uint64_t errorAt = 0) {
        // Offsets are relative to the first field.
        const std::string text = document(",{" + std::string(fields) + "}");
        const size_t start = text.find(",{", text.find("/r")) + 2;
        return Case{text, Kind::Damaged, errorAt != 0 ? std::optional(start + errorAt) : std::nullopt};
    };
    const auto named = [&](std::string_view field) {
        return entry("\"name\":\"a\"," + std::string(field));
    };
    const std::vector<Case> cases{
        // Not a scan file at all.
        {"hello", Kind::NotAScan, 0},
        {"{}", Kind::NotAScan, 0},
        {"\x1f", Kind::NotAScan},
        {"[]", Kind::NotAScan, 1},
        {"[\"a\"]", Kind::NotAScan},
        {"[1]", Kind::NotAScan},
        {"[1,2]", Kind::NotAScan},
        {"[1,-1,{}]", Kind::NotAScan},
        {"[1,10001,{}]", Kind::NotAScan},
        {"[1,2,null,[{\"name\":\"/r\"}]]", Kind::NotAScan},
        {"[2,0,{},[{\"name\":\"/r\"}]]", Kind::OtherVersion},
        {"[0,0,{},[{\"name\":\"/r\"}]]", Kind::OtherVersion},

        // The outer structure.
        {"[1,2,{}]", Kind::Damaged, 7},
        {"[1,2,{},{\"name\":\"/r\"}]", Kind::Damaged, 8},
        {"[1,2,{},[]]", Kind::Damaged},
        {"[1,2,{},[{\"name\":\"/r\",\"excluded\":\"otherfs\"}]]", Kind::Damaged},
        {document("") + "x", Kind::Damaged, document("").size()},
        {document("") + std::string(1, '\0'), Kind::Damaged, document("").size()},
        {document("") + document(""), Kind::Damaged, document("").size()},
        {document("") + "]", Kind::Damaged},
        {document("", R"("progname":1)"), Kind::Damaged},
        {document("", R"("timestamp":"x")"), Kind::Damaged},
        {document("", R"("progname":"a","progname":"a")"), Kind::Damaged},
        {document("", R"("ld_version":1,"ld_version":1)"), Kind::Damaged},
        {document("", R"("a":1,)"), Kind::Damaged},

        // JSON.
        {document(","), Kind::Damaged},
        {document(",5"), Kind::Damaged},
        {document("{\"name\":\"a\"}"), Kind::Damaged},
        {document(",{\"name\":\"a\"}" + std::string(1, '\0')), Kind::Damaged},
        entry(R"("name":"a",)"),
        entry(R"(name":"a")"),
        entry(R"("name":"a",'asize':1)"),
        entry(R"("name" "a")"),
        entry("\"name\":\"a\nb\"", 9),
        entry(std::string("\"name\":\"a\0b\"", 12), 9),
        entry(R"("name":"a\x41")", 9),
        entry(R"("name":"a\u12")", 9),
        named(R"("x":"\x")"),
        named(R"("x":"\u00g0")"),
        named(R"("x":[1})"),
        named(R"("x":[1,])"),
        named(R"("x":{"a"})"),
        named(R"("x":{"a":1,})"),
        named(R"("x":tru)"),
        named(R"("x":nulL)"),
        named(R"("x":01)"),
        named(R"("x":1.)"),
        named(R"("x":.5)"),
        named(R"("x":-)"),
        named(R"("x":1e)"),
        named(R"("x":+1)"),
        named("\"x\":" + std::string(4097, '[') + std::string(4097, ']')),
        named("\"x\":" + std::string(100000, '1')),
        named("\"" + std::string(100000, 'x') + "\":1"),

        // Names.
        entry("\"asize\":1"),
        entry(""),
        entry(R"("name":"")"),
        entry(R"("name":1)"),
        entry(R"("name":".")"),
        entry(R"("name":"\u002e.")"),
        entry(R"("name":"a/b")"),
        entry(R"("name":"a\/b")"),
        entry(R"("name":"a\u0000b")"),
        entry("\"name\":\"" + std::string(4097, 'a') + "\""),
        entry("\"name\":\"" + std::string(70000, 'a') + "\""),
        {"[1,2,{},[{\"name\":\"\"}]]", Kind::Damaged},
        {"[1,2,{},[{\"name\":\"a\\u0000\"}]]", Kind::Damaged},

        // Values.
        named(R"("asize":-1)"),
        named(R"("asize":1.5)"),
        named(R"("asize":1e3)"),
        named(R"("asize":01)"),
        named(R"("asize":"1")"),
        named(R"("asize":9223372036854775808)"),
        named(R"("dsize":9223372036854775808)"),
        named(R"("dsize":18446744073709551616)"),
        named("\"asize\":" + std::string(400, '9')),
        named(R"("mode":65536)"),
        named(R"("uid":4294967296)"),
        named(R"("gid":4294967296)"),
        named(R"("gid":-1)"),
        named(R"("nlink":4294967296)"),
        named(R"("ino":18446744073709551616)"),
        named(R"("dev":18446744073709551616)"),
        named(R"("dev":-1)"),
        named(R"("mtime":1e9)"),
        named(R"("mtime":"1")"),
        named(R"("hlnkc":1)"),
        named(R"("notreg":null)"),
        named(R"("read_error":"true")"),
        named(R"("excluded":true)"),

        // Contradictions.
        named(R"("name":"b")"),
        named(R"("asize":1,"asize":1)"),
        named(R"("uid":1,"uid":1)"),
        named(R"("read_error":true,"read_error":true)"),
        named(R"("mode":16877)"), // an object with the mode of a directory
        named(R"("mode":16877,"excluded":"pattern")"),
        named(R"("mode":16877,"excluded":"kernfs")"),
        named(R"("mode":16877,"excluded":"otherfs")"),
        named(R"("mode":33188,"notreg":true)"), // a regular file that is not regular
        {document(R"(,[{"name":"a","mode":33188}])"), Kind::Damaged},
        {document(R"(,[{"name":"a","mode":41471}])"), Kind::Damaged},
        {document(R"(,[{"name":"a","mode":33188,"excluded":"otherfs"}])"), Kind::Damaged},
        {document(R"(,[{"name":"a","excluded":"otherfs"},{"name":"b"}])"), Kind::Damaged},
        {document(R"(,[{"name":"a","excluded":"pattern"},[{"name":"b"}]])"), Kind::Damaged},

        // Sums and depth.
        {document(repeat(R"(,{"name":"a","asize":9223372036854775807})", 3)), Kind::Damaged},
        {document(repeat(R"(,[{"name":"a","dsize":9223372036854775807}])", 3)), Kind::Damaged},
        {document(repeat(",\n[{\"name\":\"d\"}", 4096) + std::string(4096, ']')), Kind::Damaged},
        {document(repeat(",\n[{\"name\":\"d\"}", 200000)), Kind::Damaged},
    };
    for (const Case &c : cases) {
        CAPTURE(c.text.substr(0, 200));
        const Loaded loaded = load(c.text);
        CHECK(loaded.error.kind == c.kind);
        if (c.offset) CHECK(loaded.error.offset == *c.offset);
        CHECK(loaded.error.offset <= c.text.size());
        CHECK(load(gzip(c.text)).error.kind == c.kind);
    }
}

TEST_CASE("load: a file cut off at any byte is incomplete") {
    const std::string text = nativeDocument(R"(,
{"name":"a\u00e4\n\ud83d\udcc1","asize":12,"mtime":-1.5e,"x":[true,null,-1.25E+5,{"k":"\u0041\\"}]},
[{"name":"[bytes-ff]","ld_name_hex":"ff","read_error":true,"ld_problem":"read","ld_errno":5},
{"name":"b","ino":7,"hlnkc":true,"nlink":2}],{"name":"c","excluded":"otherfs"})");
    const std::string valid = [&] {
        std::string fixed = text;
        fixed.erase(fixed.find("1.5e") + 3, 1);
        return fixed;
    }();
    REQUIRE(load(text).error.kind == Kind::Damaged);
    REQUIRE(load(valid).error.kind == Kind::None);
    for (size_t size = 0; size < valid.size(); ++size) {
        CAPTURE(size);
        const SavedScanError error = load(std::string_view(valid).substr(0, size)).error;
        CHECK(error.kind == Kind::Truncated);
        CHECK(error.offset == size);
    }

    // Two members, cut in both and between them.
    const size_t middle = valid.find("\n[{\"name\":\"[bytes");
    const std::string first = gzip(std::string_view(valid).substr(0, middle));
    const std::string file = first + gzip(std::string_view(valid).substr(middle));
    REQUIRE(load(file).error.kind == Kind::None);
    for (size_t size = 2; size < file.size(); ++size) {
        CAPTURE(size);
        CHECK(load(std::string_view(file).substr(0, size)).error.kind == Kind::Truncated);
    }
}

TEST_CASE("load: damaged gzip files") {
    const std::string text = document(R"(,{"name":"a"})");
    const std::string valid = gzip(text);
    REQUIRE(load(valid).error.kind == Kind::None);

    const auto changed = [&](size_t at, char value) {
        std::string file = valid;
        file[at] = value;
        return load(file).error;
    };
    CHECK(changed(2, 7).kind == Kind::Damaged); // unknown method
    for (const int flag : {0x20, 0x40, 0x80}) {
        CAPTURE(flag);
        const SavedScanError error = changed(3, static_cast<char>(flag));
        CHECK(error.kind == Kind::Damaged);
        CHECK(error.offset <= 10); // in the header, not in the text
    }
    for (size_t i = 1; i <= 8; ++i) {
        CAPTURE(i);
        const SavedScanError error = changed(valid.size() - i, static_cast<char>(valid[valid.size() - i] ^ 1));
        CHECK(error.kind == Kind::Damaged); // the checksum or the size
        CHECK(error.offset > valid.size() - 9);
        CHECK(error.offset <= valid.size());
    }

    // Never read as plain JSON, and not as an empty file.
    CHECK(load("\x1f\x8b" + text).error.kind == Kind::Damaged);
    CHECK(load("\x1f\x8b").error.kind == Kind::Truncated);
    CHECK(load(gzip("")).error.kind == Kind::Truncated);
    CHECK(load(gzip("hello")).error.kind == Kind::NotAScan);
    CHECK(load(gzip(valid)).error.kind == Kind::NotAScan);

    SUBCASE("data after the last member") {
        for (const std::string &junk :
             {std::string("x"), std::string(1, '\0'), std::string(1000, '\0'), text, std::string("\x1f\x8c")}) {
            CAPTURE(junk);
            const SavedScanError error = load(valid + junk).error;
            CHECK(error.kind == Kind::Damaged);
            CHECK(error.offset >= valid.size());
            CHECK(error.offset <= valid.size() + 2);
        }
        CHECK(load(valid + "\x1f").error.kind == Kind::Truncated);
        CHECK(load(valid + valid.substr(0, 9)).error.kind == Kind::Truncated);
        CHECK(load(valid + valid).error.kind == Kind::Damaged); // a second document
        CHECK(load(valid + gzip("") + gzip(" \n")).error.kind == Kind::None);
    }
    SUBCASE("optional header fields") {
        std::vector<unsigned char> extra(65535, 'e');
        std::string name(1000, 'n');
        std::string comment = "comment";
        gz_header header{};
        header.hcrc = 1;
        header.name = reinterpret_cast<Bytef *>(name.data());
        header.comment = reinterpret_cast<Bytef *>(comment.data());
        const std::string file = gzip(text, &header);
        CHECK(load(file).error.kind == Kind::None);
        std::string wrongChecksum = file;
        wrongChecksum[20] ^= 1;
        CHECK(load(wrongChecksum).error.kind == Kind::Damaged);

        header = {};
        header.extra = extra.data();
        header.extra_len = static_cast<uInt>(extra.size());
        CHECK(load(gzip(text, &header)).error.kind == Kind::None);
        // zlib itself has no limit for the name.
        name.assign(70000, 'n');
        header = {};
        header.name = reinterpret_cast<Bytef *>(name.data());
        CHECK(load(gzip(text, &header)).error.kind == Kind::Damaged);
        CHECK(load(valid.substr(0, 3) + "\x08" + valid.substr(4, 6) + std::string(10000000, 'n')).error.kind == Kind::Damaged);
    }
    SUBCASE("any flipped bit") {
        // Some header bits, such as the time, have no meaning. Everything else must be found.
        Tree tree;
        for (int i = 0; i < 20; ++i)
            tree.file(tree.root, "file" + std::to_string(i), i, i * 512);
        tree.finish();
        const std::string file = savedFile(tree);
        size_t accepted = 0;
        for (size_t bit = 0; bit < file.size() * 8; ++bit) {
            std::string damaged = file;
            damaged[bit / 8] = static_cast<char>(damaged[bit / 8] ^ 1 << bit % 8);
            const Loaded loaded = load(damaged);
            if (loaded.error.kind != Kind::None) continue;
            ++accepted;
            CAPTURE(bit);
            CHECK(bit / 8 < 24); // the header, with the LD field
            CHECK(loaded.root().allocatedSize == tree[tree.root].allocatedSize);
        }
        CHECK(accepted <= 24 * 8);
    }
}

TEST_CASE("load: chunk sizes make no difference") {
    std::vector<std::string> documents{
        nativeDocument(R"(, {"name":"plain.txt","asize":12,"dsize":512,"mtime":1797984910,"mode":33188},
{"asize":3,"name":"a\u00e4\ud83d\udcc1\n","x":[true,{"k":"\u0041"},-1.5e3],"ino":7,"hlnkc":true},
[{"ld_name_hex":"ff","name":"[bytes-ff]","dev":18446744073709551615},{"name":"b","mtime":1.5,"ino":7,"hlnkc":true}])"),
        document(",{\"name\":\"" + std::string(4096, 'n') + "\",\"asize\":5}"),
        document(R"(,{"name":"a","asize":12x})"),
        document(R"(,{"name":"a","name":"b"})"),
        document(R"(,{"name":"a\q"})"),
    };
    // Damage a valid document in random places. The seed is fixed, so failures can be repeated.
    std::mt19937 random(1);
    constexpr std::array<std::string_view, 14>
        tokens{"\"", "\\", "{", "}", "[", "]", ",", ":", "\n[", "-", "\\ud800", "\"nlink\":2", "\"x\":[{}]", "\xff"};
    for (int i = 0; i < 200; ++i) {
        std::string text = documents.front();
        for (uint32_t n = 1 + random() % 3; n > 0 && !text.empty(); --n) {
            const size_t at = random() % text.size();
            switch (random() % 5) {
            case 0: text[at] = static_cast<char>(random()); break;
            case 1: text.erase(at, 1 + random() % 8); break;
            case 2: text.insert(at, tokens[random() % tokens.size()]); break;
            case 3: text.insert(at, text.substr(random() % text.size(), random() % 60)); break;
            default: text.resize(at);
            }
        }
        documents.push_back(std::move(text));
    }

    for (const std::string &text : documents) {
        CAPTURE(text.substr(0, 1000));
        const auto whole = parse(text, [&] { return text.size(); });
        for (const size_t size : {size_t{1}, size_t{7}, size_t{0}}) {
            CAPTURE(size);
            const auto parts = parse(text, [&] { return size != 0 ? size : 1 + random() % 40; });
            REQUIRE(parts->error.kind == whole->error.kind);
            REQUIRE(parts->error.offset == whole->error.offset);
            if (whole->error.kind != Kind::None) continue;
            CHECK(parts->info.program == whole->info.program);
            checkSame(whole->scan.entries,
                      whole->scan.names,
                      whole->scan.root,
                      parts->scan.entries,
                      parts->scan.names,
                      parts->scan.root);
        }
    }
}

TEST_CASE("load: limits for memory and entries") {
    const std::string text = document(repeat(R"(,{"name":"a"})", 40000));
    const auto whole = [&] {
        return text.size();
    };
    CHECK(parse(text, whole)->error.kind == Kind::None);
    CHECK(parse(text, whole, 4 << 20)->error.kind == Kind::TooLarge); // one page of entries has 2 MiB
    // Hard links without a count need memory of their own.
    const std::string links = document(repeat(R"(,{"name":"a","hlnkc":true,"ino":1})", 30000));
    CHECK(parse(links, whole, 5 << 19)->error.kind == Kind::TooLarge);

    LoadedScan scan{.entries = DirEntryStore(1), .names = {}, .root = {}, .problems = {}, .info = {}};
    LoadProgress progress;
    detail::TreeBuilder tree(scan, std::numeric_limits<uint64_t>::max(), progress);
    REQUIRE(tree.add({.name = "/"}, true) == Kind::None);
    for (uint32_t i = 1; i < DirEntryStore::kEntriesPerPage; ++i)
        REQUIRE(tree.add({.name = "a"}, false) == Kind::None);
    CHECK(tree.add({.name = "a"}, false) == Kind::TooLarge);
}

TEST_CASE("load: read errors") {
    const Loaded closed = loadFrom(-1);
    CHECK(closed.error.kind == Kind::Io);
    CHECK(closed.error.systemError == EBADF);
    const int directory = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    REQUIRE(directory >= 0);
    const Loaded notAFile = loadFrom(directory);
    ::close(directory);
    CHECK(notAFile.error.kind == Kind::Io);
    CHECK(notAFile.error.systemError == EISDIR);
}

TEST_CASE("load: progress reports the phase, all entries and the sorted directories") {
    // The links without a count reduce the size of both directories, so both are sorted again.
    const std::string text = document(R"(,[{"name":"d"},{"name":"a","dsize":4096,"hlnkc":true,"ino":1},)"
                                      R"({"name":"b","dsize":4096,"hlnkc":true,"ino":1}],{"name":"c","dsize":8192})");
    const Loaded loaded = loadValid(text);
    const LoadProgress &progress = *loaded.progress;
    CHECK(progress.bytesRead == text.size());
    CHECK(progress.entries == 5);
    CHECK(progress.phase == LoadProgress::Phase::Sorting);
    CHECK(progress.total == 2);
    CHECK(progress.done == 2);
}

TEST_CASE("load: a stop request ends the load") {
    std::stop_source stop;
    SUBCASE("before the start") {
        stop.request_stop();
        const TempFile file;
        writeAll(file.fd(), document(""));
        const Loaded loaded = loadFrom(file.fd(), 4, stop.get_token());
        CHECK(loaded.error.kind == Kind::Cancelled);
        CHECK_FALSE(loaded.scan->root.valid());
    }
    SUBCASE("while the file is read") {
        Pipe pipe;
        const std::jthread writer([&] {
            const std::string start = "[1,2,";
            const std::string more(100000, ' ');
            bool open = ::write(pipe.write, start.data(), start.size()) > 0;
            for (int i = 0; open && i < 200; ++i) {
                if (i == 100) stop.request_stop();
                open = ::write(pipe.write, more.data(), more.size()) > 0;
            }
            pipe.closeWrite();
        });
        // Read what is left, so that the writer can finish.
        CHECK(loadFrom(pipe.read, 4, stop.get_token()).error.kind == Kind::Cancelled);
        std::vector<char> buffer(100000);
        while (::read(pipe.read, buffer.data(), buffer.size()) > 0) {}
    }
    SUBCASE("before hard links are resolved and directories sorted") {
        LoadedScan scan;
        LoadProgress progress;
        detail::TreeBuilder tree(scan, std::numeric_limits<uint64_t>::max(), progress);
        REQUIRE(tree.add({.name = "/"}, true) == Kind::None);
        for (int i = 0; i < 2; ++i)
            REQUIRE(tree.add({.name = "a", .allocatedSize = 512, .inode = 1, .isHardLink = true}, false) == Kind::None);
        tree.closeDirectory();
        stop.request_stop();
        CHECK(tree.finish(4, stop.get_token()) == Kind::Cancelled);
        CHECK(progress.phase == LoadProgress::Phase::Links);
        CHECK(progress.entries == 3);
        CHECK(progress.total == 2);
    }
}
