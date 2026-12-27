#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <zlib.h>

#include "savedscan/jsonwriter.h"
#include "savedscan/savedscan.h"
#include "scanner.h"

namespace {
std::function<int()> fsyncResult; // replaces the real call: 0, or an errno value to fail with
}

// Shadows the C library's function, so that tests can inject errors.
extern "C" int fsync(int fd) {
    if (!fsyncResult) return static_cast<int>(::syscall(SYS_fsync, fd));
    errno = fsyncResult();
    return errno == 0 ? 0 : -1;
}

namespace {

using namespace ldirstat;
using Kind = SavedScanError::Kind;

// Builds a tree by hand. The caller gives the size of an entry alone. finish() adds the totals.
struct Tree {
    DirEntryStore entries;
    NameStore names;
    DirEntryStore::AppendCursor entryCursor = entries.allocateAppendCursor();
    NameStore::AppendCursor nameCursor = names.allocateAppendCursor();
    EntryRef root = kNoEntry;
    std::vector<EntryRef> lastChild;
    std::vector<EntryRef> order;
    std::vector<std::pair<EntryRef, uint64_t>> devices;
    SavedScanInfo info{.program = {}, .version = "1.2.3", .scannedAt = 0, .exportedAt = 1797984910};

    explicit Tree(std::string_view rootName = "/data") {
        root = add(kNoEntry, rootName, EntryType::Directory, 040755);
        devices.emplace_back(root, 2049);
    }

    DirEntry &operator[](EntryRef ref) { return entries[ref]; }

    EntryRef add(EntryRef parent,
                 std::string_view name,
                 EntryType type,
                 uint16_t mode,
                 uint64_t apparent = 0,
                 uint64_t allocated = 0) {
        const EntryRef ref = entries.add(entryCursor);
        DirEntry &entry = entries[ref];
        entry.name = names.add(nameCursor, name);
        entry.type = type;
        entry.mode = mode;
        entry.apparentSize = apparent;
        entry.allocatedSize = allocated;
        entry.parent = parent;
        if (entry.isFile()) entry.hardLinks = 1;
        order.push_back(ref);
        lastChild.push_back(kNoEntry);
        if (parent.valid()) {
            EntryRef &last = lastChild[indexOf(parent)];
            (last.valid() ? entries[last].nextSibling : entries[parent].firstChild) = ref;
            last = ref;
            ++entries[parent].childCount;
        }
        return ref;
    }
    EntryRef file(EntryRef parent, std::string_view name, uint64_t apparent = 0, uint64_t allocated = 0) {
        return add(parent, name, EntryType::File, 0100644, apparent, allocated);
    }
    EntryRef dir(EntryRef parent, std::string_view name) { return add(parent, name, EntryType::Directory, 040755); }

    void finish() {
        for (size_t i = order.size(); i-- > 1;) {
            const DirEntry &entry = entries[order[i]];
            DirEntry &parent = entries[entry.parent];
            parent.allocatedSize += entry.allocatedSize;
            parent.apparentSize += apparentContribution(entry);
            if (entry.isDir()) {
                parent.fileCount += entry.fileCount;
                parent.dirCount += entry.dirCount + 1;
            } else if (entry.isFile()) {
                ++parent.fileCount;
            }
        }
    }

private:
    // One cursor fills the pages in order.
    static size_t indexOf(EntryRef ref) { return size_t{ref.pageId()} * DirEntryStore::kEntriesPerPage + ref.index(); }
};

struct Counters {
    std::atomic<uint64_t> entries{0};
    std::atomic<uint64_t> bytes{0};
};

SavedScanError save(const Tree &tree, int fd, Counters &counters, int workers = 4, const std::stop_token &stop = {}) {
    return saveScan(fd,
                    tree.entries,
                    tree.names,
                    tree.root,
                    tree.devices,
                    tree.info,
                    workers,
                    stop,
                    counters.entries,
                    counters.bytes);
}

struct TempFile {
    std::FILE *file = std::tmpfile();
    TempFile() { REQUIRE(file != nullptr); }
    TempFile(const TempFile &) = delete;
    TempFile &operator=(const TempFile &) = delete;
    ~TempFile() { std::fclose(file); }
    int fd() const { return ::fileno(file); }

    std::string contents() const {
        struct stat st{};
        REQUIRE(::fstat(fd(), &st) == 0);
        std::string data(static_cast<size_t>(st.st_size), '\0');
        REQUIRE(::pread(fd(), data.data(), data.size(), 0) == st.st_size);
        return data;
    }
};

uint32_t littleEndian32(std::string_view data, size_t offset) {
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i)
        value |= uint32_t{static_cast<unsigned char>(data[offset + i])} << (8 * i);
    return value;
}

// Decompresses each member on its own, at the place its predecessor's LD field says.
std::vector<std::string> readMembers(std::string_view file) {
    std::vector<std::string> members;
    while (!file.empty()) {
        REQUIRE(file.size() > 32);
        CHECK(file.substr(0, 4) == std::string_view("\x1f\x8b\x08\x04", 4));
        CHECK(file.substr(10, 6) == std::string_view("\x0c\0LD\x08\0", 6));
        const uint32_t size = littleEndian32(file, 16);
        REQUIRE(size <= file.size());

        std::string text(littleEndian32(file, 20), '\0');
        z_stream stream{};
        REQUIRE(inflateInit2(&stream, 31) == Z_OK);
        stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(file.data()));
        stream.avail_in = size;
        stream.next_out = reinterpret_cast<Bytef *>(text.data());
        stream.avail_out = static_cast<uInt>(text.size());
        CHECK(inflate(&stream, Z_FINISH) == Z_STREAM_END); // checks the CRC and the size in the trailer
        CHECK(stream.avail_in == 0);
        CHECK(stream.avail_out == 0);
        inflateEnd(&stream);

        members.push_back(std::move(text));
        file.remove_prefix(size);
    }
    return members;
}

std::string join(const std::vector<std::string> &parts) {
    std::string all;
    for (const std::string &part : parts)
        all += part;
    return all;
}

std::string savedJson(const Tree &tree) {
    const TempFile file;
    Counters counters;
    REQUIRE(save(tree, file.fd(), counters).kind == Kind::None);
    CHECK(counters.entries == tree.order.size());
    const std::string data = file.contents();
    CHECK(counters.bytes == data.size());
    return join(readMembers(data));
}

constexpr std::string_view kHeader = R"([1,2,{"progname":"ldirstat","progver":"1.2.3","timestamp":1797984910,"ld_version":1},)"
                                     "\n";

// The entries as text, without the metadata.
std::string savedTree(const Tree &tree) {
    const std::string json = savedJson(tree);
    REQUIRE(json.starts_with(kHeader));
    REQUIRE(json.ends_with("]"));
    return json.substr(kHeader.size(), json.size() - kHeader.size() - 1);
}

// About 150,000 entries: a wide directory, a deep chain, many small directories, and symlinks, which the
// directory counts leave out.
void fillLargeTree(Tree &tree) {
    const EntryRef wide = tree.dir(tree.root, "wide");
    for (int i = 0; i < 50000; ++i)
        tree.file(wide, "file " + std::to_string(i * 7919LL), i, i / 512 * 512);
    EntryRef deep = tree.dir(tree.root, "deep");
    for (int i = 0; i < 20000; ++i)
        deep = tree.dir(deep, "d");
    tree.file(deep, "bottom", 1, 512);
    const EntryRef many = tree.dir(tree.root, "many");
    for (int i = 0; i < 1000; ++i) {
        const EntryRef dir = tree.dir(many, "dir" + std::to_string(i));
        for (int k = 0; k < 20; ++k)
            tree.file(dir, "f" + std::to_string(k), 100, 4096);
        for (int k = 0; k < 60; ++k)
            tree.add(dir, "link" + std::to_string(k), EntryType::Symlink, 0120777, 5);
    }
    tree.finish();
}

const Tree &largeTree() {
    static const std::unique_ptr<Tree> tree = [] {
        auto made = std::make_unique<Tree>();
        fillLargeTree(*made);
        return made;
    }();
    return *tree;
}

struct Pipe {
    int read = -1;
    int write = -1;
    Pipe() {
        int fds[2];
        REQUIRE(::pipe2(fds, O_CLOEXEC) == 0);
        read = fds[0];
        write = fds[1];
    }
    ~Pipe() {
        closeRead();
        closeWrite();
    }
    void closeRead() {
        if (read >= 0) ::close(std::exchange(read, -1));
    }
    void closeWrite() {
        if (write >= 0) ::close(std::exchange(write, -1));
    }
};

} // namespace

TEST_CASE("json: files and directories with their own sizes") {
    Tree tree;
    tree[tree.root].apparentSize = 4096;
    tree[tree.root].allocatedSize = 4096;
    const EntryRef a = tree.file(tree.root, "a.txt", 1000, 4096);
    tree[a].setModifiedMinutes(29833333);
    const EntryRef sub = tree.add(tree.root, "sub", EntryType::Directory, 040700, 6, 512);
    tree.file(sub, "b", 5000, 8192);
    tree.dir(sub, "empty");
    tree.file(tree.root, "zero");
    tree.finish();
    REQUIRE(tree[tree.root].allocatedSize == 4096 + 4096 + 512 + 8192);

    CHECK(savedJson(tree) == R"([1,2,{"progname":"ldirstat","progver":"1.2.3","timestamp":1797984910,"ld_version":1},
[{"name":"/data","asize":4096,"dsize":4096,"dev":2049,"mode":16877},
{"name":"a.txt","asize":1000,"dsize":4096,"mode":33188,"mtime":1789999980},
[{"name":"sub","asize":6,"dsize":512,"mode":16832},
{"name":"b","asize":5000,"dsize":8192,"mode":33188},
[{"name":"empty","mode":16877}]],
{"name":"zero","mode":33188}]])");
}

TEST_CASE("json: metadata") {
    Tree tree("/");
    tree.info.version = "1\"2";
    tree.info.scannedAt = 1797984823;
    tree.info.modifiedAfterScan = true;
    CHECK(
        savedJson(tree)
        == R"([1,2,{"progname":"ldirstat","progver":"1\"2","timestamp":1797984910,"ld_version":1,"ld_scan":1797984823,"ld_changed":true},
[{"name":"/","dev":2049,"mode":16877}]])");

    tree.info = {};
    CHECK(savedJson(tree) == R"([1,2,{"progname":"ldirstat","progver":"","ld_version":1},
[{"name":"/","dev":2049,"mode":16877}]])");
}

TEST_CASE("json: hard links have the full size of the file") {
    Tree tree;
    const auto link = [&](std::string_view name, uint64_t apparent, uint64_t allocated, uint32_t links, uint64_t inode) {
        const EntryRef ref = tree.file(tree.root, name, apparent, allocated / links);
        tree[ref].hardLinks = links;
        tree[ref].setInode(inode);
    };
    link("three", 30000, 32768, 3, 0x123456789abcdef0);
    link("max", 1, 512, 512, 7);
    link("sparse", 9000, 0, 2, 8);
    link("one", 10, 512, 1, 9);
    tree.finish();
    CHECK(savedTree(tree) == R"([{"name":"/data","dev":2049,"mode":16877},
{"name":"three","asize":30000,"dsize":32768,"mode":33188,"ino":1311768467463790320,"hlnkc":true,"nlink":3},
{"name":"max","asize":1,"dsize":512,"mode":33188,"ino":7,"hlnkc":true,"nlink":512},
{"name":"sparse","asize":9000,"mode":33188,"ino":8,"hlnkc":true,"nlink":2},
{"name":"one","asize":10,"dsize":512,"mode":33188}])");
}

TEST_CASE("json: every link count gives the same share after loading") {
    Tree tree;
    std::vector<std::pair<uint64_t, uint32_t>> expected;
    for (const uint32_t links : {2u, 3u, 7u, 511u, 512u, 513u, 1000u, 65000u}) {
        for (const uint64_t blocks : {0u, 1u, 8u, 12345u}) {
            const EntryRef ref = tree.file(tree.root, "x", 1, blocks * 512 / links);
            tree[ref].hardLinks = links;
            expected.emplace_back(blocks * 512, links);
        }
    }
    tree.finish();
    const std::string json = savedTree(tree);
    size_t at = json.find('\n');
    for (const auto &[full, links] : expected) {
        const std::string line = json.substr(at + 1, json.find('\n', at + 1) - at - 1);
        at = json.find('\n', at + 1);
        const size_t field = line.find("\"dsize\":");
        const uint64_t written = field == std::string::npos ? 0 : std::strtoull(line.c_str() + field + 8, nullptr, 10);
        CAPTURE(full);
        CAPTURE(links);
        CHECK(written / links == full / links);
        if (links <= 512) CHECK(written == full);
    }
}

TEST_CASE("json: mount points and continued mounts") {
    Tree tree;
    tree.add(tree.root, "mnt", EntryType::MountPoint, 040755);
    const EntryRef usb = tree.add(tree.root, "usb", EntryType::Directory, 040755, 4096, 4096);
    tree[usb].flags |= DirEntry::kContinuedMountFlag;
    tree.devices.emplace_back(usb, UINT64_MAX);
    tree.file(usb, "x", 1, 512);
    tree.finish();
    CHECK(savedTree(tree) == R"([{"name":"/data","dev":2049,"mode":16877},
[{"name":"mnt","mode":16877,"excluded":"otherfs"}],
[{"name":"usb","asize":4096,"dsize":4096,"dev":18446744073709551615,"ld_mount":true,"mode":16877},
{"name":"x","asize":1,"dsize":512,"mode":33188}]])");
}

TEST_CASE("json: scan problems and special files") {
    Tree tree;
    const auto problem = [&](std::string_view name, EntryType type, uint16_t mode, ScanProblem kind, uint16_t error) {
        DirEntry &entry = tree[tree.add(tree.root, name, type, mode)];
        entry.setScanProblem(kind);
        entry.scanErrno = error;
    };
    tree.add(tree.root, "link", EntryType::Symlink, 0120777, 4);
    tree.add(tree.root, "fifo", EntryType::Other, 0010600);
    problem("f", EntryType::File, 0, ScanProblem::StatFailed, EACCES);
    problem("l", EntryType::Symlink, 0, ScanProblem::StatFailed, EIO);
    problem("o", EntryType::Other, 0, ScanProblem::StatFailed, 0);
    problem("d", EntryType::Directory, 0, ScanProblem::StatFailed, EACCES);
    problem("open", EntryType::Directory, 040700, ScanProblem::OpenFailed, EACCES);
    problem("read", EntryType::Directory, 040755, ScanProblem::ReadFailed, EIO);
    problem("cut", EntryType::Directory, 040755, ScanProblem::Truncated, 0);
    problem("skipped", EntryType::Directory, 040755, ScanProblem::NotScanned, 0);
    problem("foreign", EntryType::Directory, 040755, ScanProblem::ImportedError, 0);
    tree.finish();
    CHECK(savedTree(tree) == R"([{"name":"/data","dev":2049,"mode":16877},
{"name":"link","asize":4,"mode":41471,"notreg":true},
{"name":"fifo","mode":4480,"notreg":true},
{"name":"f","read_error":true,"ld_problem":"stat","ld_errno":13,"ld_hint":"file"},
{"name":"l","notreg":true,"read_error":true,"ld_problem":"stat","ld_errno":5,"ld_hint":"symlink"},
{"name":"o","notreg":true,"read_error":true,"ld_problem":"stat","ld_hint":"other"},
[{"name":"d","read_error":true,"ld_problem":"stat","ld_errno":13}],
[{"name":"open","mode":16832,"read_error":true,"ld_problem":"open","ld_errno":13}],
[{"name":"read","mode":16877,"read_error":true,"ld_problem":"read","ld_errno":5}],
[{"name":"cut","mode":16877,"read_error":true,"ld_problem":"truncated"}],
[{"name":"skipped","mode":16877,"read_error":true,"ld_problem":"unscanned"}],
[{"name":"foreign","mode":16877,"read_error":true}]])");
}

TEST_CASE("json: names") {
    const auto written = [](std::string_view name) {
        Tree tree;
        tree.file(tree.root, name);
        tree.finish();
        const std::string json = savedTree(tree);
        const size_t start = json.find('\n') + 1;
        const size_t end = json.find(",\"mode\"", start);
        REQUIRE(end != std::string::npos);
        return json.substr(start + 1, end - start - 1);
    };
    const auto plain = [](std::string_view name) {
        return "\"name\":\"" + std::string(name) + "\"";
    };
    const auto hex = [](std::string_view digits) {
        return "\"name\":\"[bytes-" + std::string(digits) + "]\",\"ld_name_hex\":\"" + std::string(digits) + "\"";
    };

    CHECK(written("a/b") == plain("a/b"));
    CHECK(written("q\"b\\s") == plain(R"(q\"b\\s)"));
    CHECK(written("\b\f\n\r\t\x01\x1f\x7f") == plain(R"(\b\f\n\r\t\u0001\u001f\u007f)"));
    CHECK(written(std::string(5000, '\x01')).size() == 9 + 30000);
    CHECK(written("[bytes-ff]") == plain("[bytes-ff]"));

    // The first and last characters of each length, and those around the surrogates.
    for (const std::string_view name : {"\xc2\x80",
                                        "\xdf\xbf",
                                        "\xe0\xa0\x80",
                                        "\xed\x9f\xbf",
                                        "\xee\x80\x80",
                                        "\xef\xbf\xbf",
                                        "\xf0\x90\x80\x80",
                                        "\xf4\x8f\xbf\xbf",
                                        "p\xc3\xa4\xe6\x97\xa5\xf0\x9f\x93\x81"})
        CHECK(written(name) == plain(name));
    CHECK(written("\xc3\xa4\n") == plain("\xc3\xa4\\n"));

    CHECK(written("caf\xe9") == hex("636166e9"));
    CHECK(written("\"\xff") == hex("22ff"));
    CHECK(written("\x80") == hex("80"));
    CHECK(written("\xc3") == hex("c3"));                   // cut off
    CHECK(written("\xe6\x97") == hex("e697"));             // cut off
    CHECK(written("\xe6\x97z") == hex("e6977a"));          // bad last byte
    CHECK(written("\xc0\xaf") == hex("c0af"));             // overlong
    CHECK(written("\xe0\x9f\xbf") == hex("e09fbf"));       // overlong
    CHECK(written("\xf0\x8f\xbf\xbf") == hex("f08fbfbf")); // overlong
    CHECK(written("\xed\xa0\x80") == hex("eda080"));       // surrogate
    CHECK(written("\xf4\x90\x80\x80") == hex("f4908080")); // above U+10FFFF
    CHECK(written("\xf5\x80\x80\x80") == hex("f5808080"));

    Tree tree("/mnt/\xff");
    CHECK(savedTree(tree) == R"([{"name":"/[bytes-2f6d6e742fff]","ld_name_hex":"2f6d6e742fff","dev":2049,"mode":16877}])");
}

TEST_CASE("a tree that the reader would reject is not saved") {
    Tree tree;
    const EntryRef sub = tree.dir(tree.root, "sub");
    const EntryRef file = tree.file(sub, "file", 10, 512);
    tree.finish();
    const TempFile output;
    Counters counters;
    REQUIRE(save(tree, output.fd(), counters).kind == Kind::None);

    SUBCASE("file with a directory mode") {
        tree[file].mode = 040644;
    }
    SUBCASE("file with a symlink mode") {
        tree[file].mode = 0120777;
    }
    SUBCASE("file with a socket mode") {
        tree[file].mode = 0140777;
    }
    SUBCASE("symlink with a file mode") {
        tree[file].type = EntryType::Symlink;
    }
    SUBCASE("special file with a file mode") {
        tree[file].type = EntryType::Other;
    }
    SUBCASE("directory with a file mode") {
        tree[sub].mode = 0100755;
    }
    SUBCASE("mount point with a file mode") {
        tree.add(sub, "mnt", EntryType::MountPoint, 0100755);
    }
    SUBCASE("mount point with children") {
        tree[sub].type = EntryType::MountPoint;
    }
    SUBCASE("allocated size of the children above the total") {
        tree[sub].allocatedSize = 511;
    }
    SUBCASE("apparent size of the children above the total") {
        tree[sub].apparentSize = 9;
    }
    SUBCASE("size above the limit of the format") {
        tree[file].apparentSize = uint64_t{1} << 63;
        tree[sub].apparentSize = tree[tree.root].apparentSize = uint64_t{1} << 63;
    }
    SUBCASE("overflow of the full size") {
        tree[file].hardLinks = UINT32_MAX;
        tree[file].allocatedSize = tree[sub].allocatedSize = tree[tree.root].allocatedSize = uint64_t{1} << 40;
    }
    CHECK(save(tree, output.fd(), counters).kind == Kind::Damaged);
}

TEST_CASE("an invalid entry in a later range stops all workers") {
    Tree tree;
    fillLargeTree(tree);
    const std::vector<EntryRef> ranges = detail::splitTree(tree.entries, tree.root, {});
    REQUIRE(ranges.size() > 8);
    // The second range is never written, so workers with later ranges would wait forever without the error.
    DirEntry &invalid = tree[ranges[1]];
    REQUIRE(invalid.isFile());
    invalid.mode = 040644;
    for (const int workers : {1, 8}) {
        CAPTURE(workers);
        const TempFile file;
        Counters counters;
        CHECK(save(tree, file.fd(), counters, workers).kind == Kind::Damaged);
        CHECK(counters.entries < tree.order.size());
    }
}

TEST_CASE("only entries reachable from the root are saved") {
    Tree tree;
    const EntryRef gone = tree.dir(tree.root, "gone");
    tree.file(gone, "x", 1, 512);
    tree.file(tree.root, "kept", 1, 512);
    tree.finish();
    tree.entries.remove(gone);
    tree.order.resize(2); // the entries to expect
    CHECK(savedTree(tree) == R"([{"name":"/data","dev":2049,"mode":16877},
{"name":"kept","asize":1,"dsize":512,"mode":33188}])");
}

TEST_CASE("a scanned tree is saved with its hard links") {
    std::string path = "/tmp/ldirstat-savedscan-XXXXXX";
    REQUIRE(::mkdtemp(path.data()) != nullptr);
    const std::string file = path + "/a";
    const std::string link = path + "/b";
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(fd >= 0);
    REQUIRE(::write(fd, "hello", 5) == 5);
    REQUIRE(::fsync(fd) == 0);
    REQUIRE(::link(file.c_str(), link.c_str()) == 0);
    struct stat st{};
    REQUIRE(::fstat(fd, &st) == 0);
    ::close(fd);

    DirEntryStore entries;
    NameStore names;
    Scanner scanner(entries, names);
    const EntryRef root = scanner.scan(path, 2);
    ::unlink(file.c_str());
    ::unlink(link.c_str());
    ::rmdir(path.c_str());
    REQUIRE(root.valid());
    scanner.propagate(root);

    const TempFile output;
    Counters counters;
    const SavedScanInfo info{.program = {}, .version = "1", .scannedAt = scanner.startedAt()};
    REQUIRE(saveScan(output.fd(), entries, names, root, scanner.devices(), info, 2, {}, counters.entries, counters.bytes).kind
            == Kind::None);
    CHECK(counters.entries == 3);
    const std::string json = join(readMembers(output.contents()));
    CHECK(json.find("\"ld_scan\":" + std::to_string(scanner.startedAt())) != std::string::npos);
    CHECK(json.find("\"dev\":" + std::to_string(st.st_dev)) != std::string::npos);
    const std::string fields = ",\"asize\":5" + (st.st_blocks != 0 ? ",\"dsize\":" + std::to_string(st.st_blocks * 512) : "")
                               + ",\"mode\":33152,\"mtime\":" + std::to_string(st.st_mtim.tv_sec / 60 * 60)
                               + ",\"ino\":" + std::to_string(st.st_ino) + ",\"hlnkc\":true,\"nlink\":2}";
    CHECK(json.find("{\"name\":\"a\"" + fields) != std::string::npos);
    CHECK(json.find("{\"name\":\"b\"" + fields) != std::string::npos);
    CHECK(json.find("\"uid\"") == std::string::npos);
    CHECK(json.find("\"gid\"") == std::string::npos);
}

TEST_CASE("a large tree is the same with any number of workers") {
    const Tree &tree = largeTree();
    std::string whole;
    detail::JsonWriter
        writer(tree.entries, tree.names, tree.root, tree.devices, tree.info, {}, [&](std::string_view text, uint64_t) {
        whole += text;
        return true;
    });
    REQUIRE(writer.writeRange(tree.root, kNoEntry) == detail::JsonWriter::Result::Ok);
    CHECK(static_cast<size_t>(std::ranges::count(whole, '\n')) == tree.order.size());
    CHECK(std::ranges::count(whole, '[') == std::ranges::count(whole, ']'));

    std::string first;
    for (const int workers : {1, 2, 8}) {
        CAPTURE(workers);
        const TempFile file;
        Counters counters;
        REQUIRE(save(tree, file.fd(), counters, workers).kind == Kind::None);
        CHECK(counters.entries == tree.order.size());
        const std::string data = file.contents();
        CHECK(counters.bytes == data.size());
        if (first.empty()) {
            first = data;
            const std::vector<std::string> members = readMembers(data);
            CHECK(members.size() >= 10);
            for (size_t i = 0; i < members.size(); ++i) {
                CHECK(members[i].size() < (size_t{1} << 20) + 4096);
                if (i > 0) CHECK((members[i].front() == '{' || members[i].front() == '['));
                if (i + 1 < members.size()) CHECK(members[i].ends_with(",\n"));
            }
            CHECK(join(members) == whole);
        } else {
            CHECK(data == first);
        }
    }
}

TEST_CASE("a range with much more text than planned is cut into several members") {
    // The counts do not show the symlinks, so this is one range with about 12 MB of text.
    Tree tree;
    const std::string name(200, 'n');
    for (int i = 0; i < 1000; ++i) {
        const EntryRef dir = tree.dir(tree.root, std::to_string(i));
        for (int k = 0; k < 50; ++k)
            tree.add(dir, name + std::to_string(k), EntryType::Symlink, 0120777, 1);
    }
    tree.finish();
    REQUIRE(detail::splitTree(tree.entries, tree.root, {}).size() == 1);
    const TempFile file;
    Counters counters;
    REQUIRE(save(tree, file.fd(), counters).kind == Kind::None);
    const std::vector<std::string> members = readMembers(file.contents());
    CHECK(members.size() >= 10);
    CHECK(counters.entries == tree.order.size());
    CHECK(static_cast<size_t>(std::ranges::count(join(members), '\n')) == tree.order.size());
}

TEST_CASE("write errors stop the save") {
    const Tree &tree = largeTree();
    const auto saveTo = [&](int fd, int expectedError, int workers) {
        CAPTURE(workers);
        Counters counters;
        const SavedScanError error = save(tree, fd, counters, workers);
        CHECK(error.kind == Kind::Io);
        CHECK(error.systemError == expectedError);
        CHECK(counters.entries < tree.order.size());
        return counters.bytes.load();
    };
    SUBCASE("full disk") {
        const int fd = ::open("/dev/full", O_WRONLY | O_CLOEXEC);
        REQUIRE(fd >= 0);
        for (const int workers : {1, 8})
            CHECK(saveTo(fd, ENOSPC, workers) == 0);
        ::close(fd);
    }
    SUBCASE("bad file descriptor") {
        for (const int workers : {1, 8})
            CHECK(saveTo(-1, EBADF, workers) == 0);
    }
    SUBCASE("error in the middle") {
        const auto oldHandler = std::signal(SIGPIPE, SIG_IGN);
        for (const int workers : {1, 8}) {
            Pipe pipe;
            std::jthread reader([&pipe] {
                std::vector<char> buffer(100000);
                for (size_t total = 0; total < 200000;) {
                    const ssize_t count = ::read(pipe.read, buffer.data(), buffer.size());
                    if (count <= 0) break;
                    total += static_cast<size_t>(count);
                }
                pipe.closeRead();
            });
            CHECK(saveTo(pipe.write, EPIPE, workers) >= 200000);
        }
        std::signal(SIGPIPE, oldHandler);
    }
}

TEST_CASE("sync errors fail the save of a regular file") {
    Tree tree;
    tree.finish();
    const TempFile file;
    const Pipe pipe;
    int expected = 0;
    fsyncResult = [&] {
        return expected;
    };
    for (const int error : {EIO, EROFS, EINVAL, ENOTSUP}) {
        CAPTURE(error);
        expected = error;
        Counters counters;
        const SavedScanError result = save(tree, file.fd(), counters);
        CHECK(result.kind == Kind::Io);
        CHECK(result.systemError == error);
        // A pipe can't be synced.
        CHECK(save(tree, pipe.write, counters).kind == (error == EIO ? Kind::Io : Kind::None));
    }
    fsyncResult = nullptr;
    Counters counters;
    CHECK(save(tree, pipe.write, counters).kind == Kind::None);
}

TEST_CASE("a save uses at most eight workers") {
    const auto threadCount = [] {
        const std::filesystem::directory_iterator threads("/proc/self/task");
        return std::ranges::distance(begin(threads), end(threads));
    };
    Pipe pipe;
    std::ptrdiff_t during = 0;
    std::jthread reader([&] {
        std::vector<char> buffer(100000);
        ssize_t count = ::read(pipe.read, buffer.data(), 1);
        // The pipe is full now or soon, so no worker can finish. Give all of them time to start.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        during = threadCount();
        while (count > 0)
            count = ::read(pipe.read, buffer.data(), buffer.size());
    });
    const std::ptrdiff_t before = threadCount();
    Counters counters;
    CHECK(save(largeTree(), pipe.write, counters, 32).kind == Kind::None);
    pipe.closeWrite();
    reader.join();
    CHECK(during > before);
    CHECK(during <= before + 7); // this thread is a worker too
}

TEST_CASE("a stop request ends the save") {
    const Tree &tree = largeTree();
    SUBCASE("in the middle of a wide directory") {
        std::stop_source stop;
        stop.request_stop();
        CHECK(detail::splitTree(tree.entries, tree.root, stop.get_token()).size() == 1);
        bool written = false;
        detail::JsonWriter writer(tree.entries,
                                  tree.names,
                                  tree.root,
                                  tree.devices,
                                  tree.info,
                                  stop.get_token(),
                                  [&](std::string_view, uint64_t) { return written = true; });
        CHECK(writer.writeRange(tree.entries[tree.root].firstChild, kNoEntry) == detail::JsonWriter::Result::Stopped);
        CHECK_FALSE(written);
    }
    SUBCASE("during the sync") {
        for (const int error : {0, EIO}) {
            CAPTURE(error);
            const TempFile file;
            Counters counters;
            std::stop_source stop;
            fsyncResult = [&] {
                stop.request_stop();
                return error;
            };
            const SavedScanError result = save(tree, file.fd(), counters, 8, stop.get_token());
            fsyncResult = nullptr;
            CHECK(counters.entries == tree.order.size());
            CHECK(result.kind == (error == 0 ? Kind::Cancelled : Kind::Io));
            CHECK(result.systemError == error);
        }
    }
    SUBCASE("before the start") {
        for (const int workers : {1, 8}) {
            CAPTURE(workers);
            const TempFile file;
            Counters counters;
            std::stop_source stop;
            stop.request_stop();
            CHECK(save(tree, file.fd(), counters, workers, stop.get_token()).kind == Kind::Cancelled);
            CHECK(file.contents().empty());
        }
    }
    SUBCASE("while one worker writes and the others wait for their turn") {
        for (const int workers : {1, 8}) {
            CAPTURE(workers);
            Pipe pipe;
            Counters counters;
            std::stop_source stop;
            std::jthread reader([&] {
                std::vector<char> buffer(4096);
                ssize_t count = ::read(pipe.read, buffer.data(), buffer.size());
                stop.request_stop();
                while (count > 0)
                    count = ::read(pipe.read, buffer.data(), buffer.size());
            });
            CHECK(save(tree, pipe.write, counters, workers, stop.get_token()).kind == Kind::Cancelled);
            pipe.closeWrite();
            reader.join();
            CHECK(counters.bytes > 0);
            CHECK(counters.entries < tree.order.size());
        }
    }
}
