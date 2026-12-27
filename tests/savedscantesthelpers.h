#pragma once

#include "doctest/doctest.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "savedscan/savedscan.h"

// Shared by the tests that save scans and those that load them.
namespace ldirstat::test {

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

inline SavedScanError save(const Tree &tree, int fd, Counters &counters, int workers = 4, const std::stop_token &stop = {}) {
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

// About 150,000 entries: a wide directory, a deep chain, many small directories, and symlinks, which the
// directory counts leave out.
inline void fillLargeTree(Tree &tree) {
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

inline const Tree &largeTree() {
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

} // namespace ldirstat::test
