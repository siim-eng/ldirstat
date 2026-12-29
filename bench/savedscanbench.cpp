// Times saveScan() and loadScan(), and measures the memory that they need.
//
// The scan is a synthetic tree, a live scan (--scan) or an existing file (--file, which is only loaded and can come
// from ncdu or gdu). It is saved to a file in memory, so the times contain no disk access and no wait for a disk sync.
//
// Output: one "metric median min" line per measurement, plus checksums, for bench/abcompare.sh.
//   save ms, load ms   wall time
//   save extra MiB     peak memory of the process above the level before the save
//   load extra MiB     the same for the load, without the pages of the loaded tree
//
// Usage: savedscanbench [--entries N | --scan DIR | --file PATH] [--workers N] [--reps N] [--output PATH]
//   --output PATH   also write the saved scan to this file, which must not exist

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <malloc.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "direntrystore.h"
#include "namestore.h"
#include "savedscan/savedscan.h"
#include "scanner.h"
#include "treeops.h"

namespace {

using namespace ldirstat;
using Clock = std::chrono::steady_clock;

struct Options {
    uint32_t entries = 5'000'000;
    std::string scanPath;
    std::string filePath;
    std::string outputPath;
    int workers = 8;
    int reps = 5;
};

struct Source {
    DirEntryStore entries;
    NameStore names;
    EntryRef root;
    std::vector<std::pair<EntryRef, uint64_t>> devices;
};

[[noreturn]] void fail(const char *what) {
    std::perror(what);
    std::exit(1);
}

void check(const char *what, const SavedScanError &error) {
    if (error.kind == SavedScanError::Kind::None) return;
    std::fprintf(stderr,
                 "%s failed: kind %d, %s, byte %llu\n",
                 what,
                 static_cast<int>(error.kind),
                 error.systemError != 0 ? std::strerror(error.systemError) : "no system error",
                 static_cast<unsigned long long>(error.offset));
    std::exit(1);
}

// --- synthetic tree ------------------------------------------------------------------------------

// About 1 directory per 10 files, names of 1 to 3 words, lognormal sizes, and 2 % of the files with 2 to 4 links.
// The children of a directory are appended together, as by a scan, and sorted by size at the end.
void generate(Source &tree, const Options &options) {
    static constexpr std::array<std::string_view, 24> kWords{
        "index", "config", "test",  "data",   "main",   "image",   "report", "backup", "utils", "module", "lib",    "photo",
        "cache", "notes",  "draft", "server", "client", "version", "build",  "locale", "font",  "theme",  "plugin", "archive"};
    static constexpr std::array<std::string_view, 12>
        kExtensions{".txt", ".cpp", ".h", ".jpg", ".png", ".mp4", ".pdf", ".json", ".js", ".so", ".log", ".md"};

    std::mt19937_64 rng(42);
    auto entryCursor = tree.entries.allocateAppendCursor();
    auto nameCursor = tree.names.allocateAppendCursor();
    std::string name;
    uint32_t created = 0;

    const auto add = [&](EntryRef parent, bool isDirectory) {
        const EntryRef ref = tree.entries.add(entryCursor);
        if (!ref.valid()) {
            std::fprintf(stderr, "entry store full\n");
            std::exit(1);
        }
        ++created;
        if (!parent.valid()) {
            name = "/synthetic";
        } else {
            name = kWords[rng() % kWords.size()];
            for (uint64_t more = rng() % 3; more > 0; --more)
                name.append("_").append(kWords[rng() % kWords.size()]);
            name += std::to_string(rng() % 10'000);
            if (!isDirectory) name += kExtensions[rng() % kExtensions.size()];
        }
        DirEntry &entry = tree.entries[ref];
        entry.name = tree.names.add(nameCursor, name);
        entry.parent = parent;
        entry.type = isDirectory ? EntryType::Directory : EntryType::File;
        entry.mode = isDirectory ? S_IFDIR | 0755 : (rng() % 10 == 0 ? S_IFREG | 0755 : S_IFREG | 0644);
        if (isDirectory) entry.allocatedSize = entry.apparentSize = 4096;
        return ref;
    };

    std::lognormal_distribution<double> fileSize(9.0, 2.5);
    std::geometric_distribution<uint32_t> fileCount(1.0 / 11.0);   // mean 10
    std::geometric_distribution<uint32_t> directoryCount(1 / 2.2); // mean 1.2, so that the tree keeps growing

    tree.root = add(kNoEntry, true);
    tree.devices.emplace_back(tree.root, 2049);
    std::vector<EntryRef> directories{tree.root};
    for (size_t next = 0; next < directories.size() && created < options.entries; ++next) {
        const EntryRef parent = directories[next];
        uint32_t subdirectories = directoryCount(rng);
        if (directories.size() - next < 64) subdirectories += 4; // the tree must not end early
        const uint32_t children = std::min(subdirectories + fileCount(rng), options.entries - created);
        EntryRef previous = kNoEntry;
        for (uint32_t i = 0; i < children; ++i) {
            const bool isDirectory = i < subdirectories;
            const EntryRef ref = add(parent, isDirectory);
            if (isDirectory) {
                directories.push_back(ref);
            } else {
                DirEntry &entry = tree.entries[ref];
                entry.apparentSize = static_cast<uint64_t>(fileSize(rng));
                entry.hardLinks = rng() % 50 == 0 ? static_cast<uint32_t>(2 + rng() % 3) : 1;
                entry.allocatedSize = (entry.apparentSize + 4095) / 4096 * 4096 / entry.hardLinks;
                entry.setModifiedMinutes(static_cast<uint32_t>(20'000'000 + rng() % 9'000'000));
                entry.setInode(created);
            }
            (previous.valid() ? tree.entries[previous].nextSibling : tree.entries[parent].firstChild) = ref;
            previous = ref;
        }
        tree.entries[parent].childCount = children;
    }

    // Subdirectories come after their parents.
    for (size_t i = directories.size(); i-- > 0;) {
        DirEntry &directory = tree.entries[directories[i]];
        for (EntryRef child = directory.firstChild; child.valid(); child = tree.entries[child].nextSibling) {
            const DirEntry &entry = tree.entries[child];
            directory.allocatedSize += entry.allocatedSize;
            directory.apparentSize += apparentContribution(entry);
            directory.fileCount += entry.isDir() ? entry.fileCount : 1;
            directory.dirCount += entry.isDir() ? entry.dirCount + 1 : 0;
        }
    }
    const std::atomic<bool> stop{false};
    sortTreeBySize(tree.entries, tree.root, options.workers, stop);
}

void scan(Source &tree, const Options &options) {
    Scanner scanner(tree.entries, tree.names);
    tree.root = scanner.scan(options.scanPath, options.workers);
    if (!tree.root.valid()) {
        std::fprintf(stderr, "scan failed: %s\n", options.scanPath.c_str());
        std::exit(1);
    }
    scanner.propagate(tree.root);
    scanner.sortBySize(options.workers);
    tree.devices = scanner.devices();
}

// --- measurement ---------------------------------------------------------------------------------

double statusMiB(std::string_view key) {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line))
        if (line.starts_with(key)) return std::strtod(line.c_str() + key.size(), nullptr) / 1024;
    return 0;
}

struct Sample {
    double ms = 0;
    double extraMiB = 0;
};

// Runs fn() and returns its time and its peak memory above the level before.
template<typename Fn> Sample measure(Fn &&fn) {
    ::malloc_trim(0);
    std::ofstream("/proc/self/clear_refs") << "5"; // restarts VmHWM, the peak of VmRSS
    const double before = statusMiB("VmRSS:");
    const auto start = Clock::now();
    fn();
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return {ms, statusMiB("VmHWM:") - before};
}

// Calls run(isLast) `reps` times, each in a new child process. In one process, only the first run would show the
// memory it needs, because malloc keeps the buffers of ended threads for later ones.
template<typename Fn> std::vector<Sample> repeatInChildren(int reps, Fn &&run) {
    std::vector<Sample> samples;
    for (int rep = 0; rep < reps; ++rep) {
        std::array<int, 2> pipe{};
        if (::pipe(pipe.data()) != 0) fail("pipe");
        std::fflush(stdout);
        const pid_t child = ::fork();
        if (child < 0) fail("fork");
        if (child == 0) {
            const Sample sample = run(rep + 1 == reps);
            std::fflush(stdout);
            ::_exit(::write(pipe[1], &sample, sizeof(sample)) == sizeof(sample) ? 0 : 1);
        }
        ::close(pipe[1]);
        Sample sample;
        const bool received = ::read(pipe[0], &sample, sizeof(sample)) == sizeof(sample);
        ::close(pipe[0]);
        int status = 0;
        if (::waitpid(child, &status, 0) != child || status != 0 || !received) std::exit(1); // the child told why
        samples.push_back(sample);
    }
    return samples;
}

void report(const char *operation, const std::vector<Sample> &samples) {
    const auto print = [&](const char *unit, double Sample::*value) {
        std::vector<double> values;
        for (const Sample &sample : samples)
            values.push_back(sample.*value);
        std::sort(values.begin(), values.end());
        std::printf("%s %-12s %10.2f %10.2f\n", operation, unit, values[values.size() / 2], values.front());
    };
    print("ms", &Sample::ms);
    print("extra MiB", &Sample::extraMiB);
}

Sample saveOnce(const Source &tree, int fd, const Options &options) {
    if (::ftruncate(fd, 0) != 0 || ::lseek(fd, 0, SEEK_SET) != 0) fail("reset file");
    const SavedScanInfo info{.program = {}, .version = "bench", .scannedAt = 1'797'984'823, .exportedAt = 1'797'984'910};
    std::atomic<uint64_t> entries{0};
    std::atomic<uint64_t> bytes{0};
    SavedScanError error;
    const Sample sample = measure([&] {
        error = saveScan(fd, tree.entries, tree.names, tree.root, tree.devices, info, options.workers, {}, entries, bytes);
    });
    check("save", error);
    return sample;
}

double treeMiB(const LoadedScan &scan) {
    const uint64_t entryBytes = uint64_t{scan.entries.pageCount()} * DirEntryStore::kEntriesPerPage * sizeof(DirEntry);
    const uint64_t nameBytes = uint64_t{scan.names.pageCount()} * 65536;
    return static_cast<double>(entryBytes + nameBytes) / (1024 * 1024);
}

bool sameTotals(const DirEntry &a, const DirEntry &b) {
    return a.allocatedSize == b.allocatedSize && a.apparentSize == b.apparentSize && a.fileCount == b.fileCount
           && a.dirCount == b.dirCount;
}

// Compares the totals with `expected`, unless that is null.
Sample loadOnce(int fd, const DirEntry *expected, const Options &options, bool printTree) {
    if (::lseek(fd, 0, SEEK_SET) != 0) fail("rewind file");
    LoadedScan loaded;
    LoadProgress progress;
    SavedScanError error;
    Sample sample = measure([&] { error = loadScan(fd, loaded, options.workers, {}, progress); });
    check("load", error);
    const DirEntry &root = loaded.entries[loaded.root];
    if (expected != nullptr && !sameTotals(root, *expected)) {
        std::fprintf(stderr, "the loaded scan has other totals than the saved one\n");
        std::exit(1);
    }
    const double tree = treeMiB(loaded);
    sample.extraMiB -= tree;
    if (printTree) {
        std::printf("loaded tree: %u files + %u dirs, %.1f MiB\n", root.fileCount, root.dirCount, tree);
        std::printf("checksum disk usage %llu\n", static_cast<unsigned long long>(root.allocatedSize));
    }
    return sample;
}

uint64_t fileSize(int fd) {
    struct stat st{};
    if (::fstat(fd, &st) != 0) fail("stat file");
    return static_cast<uint64_t>(st.st_size);
}

void copyFile(int fd, const std::string &path) {
    const int out = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0) fail(path.c_str());
    off_t offset = 0;
    for (const auto size = static_cast<off_t>(fileSize(fd)); offset < size;)
        if (::sendfile(out, fd, &offset, static_cast<size_t>(size - offset)) <= 0) fail(path.c_str());
    if (::close(out) != 0) fail(path.c_str());
}

bool parseArgs(int argc, char **argv, Options &options) {
    int sources = 0;
    for (int i = 1; i < argc; i += 2) {
        const std::string_view arg = argv[i];
        if (i + 1 >= argc) return false;
        const char *value = argv[i + 1];
        if (arg == "--entries") {
            options.entries = static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
            ++sources;
        } else if (arg == "--scan") {
            options.scanPath = value;
            ++sources;
        } else if (arg == "--file") {
            options.filePath = value;
            ++sources;
        } else if (arg == "--output")
            options.outputPath = value;
        else if (arg == "--workers")
            options.workers = static_cast<int>(std::strtol(value, nullptr, 10));
        else if (arg == "--reps")
            options.reps = static_cast<int>(std::strtol(value, nullptr, 10));
        else
            return false;
    }
    return sources <= 1 && options.entries > 0 && options.workers > 0 && options.reps > 0
           && (options.filePath.empty() || options.outputPath.empty());
}

} // namespace

int main(int argc, char **argv) {
    Options options;
    if (!parseArgs(argc, argv, options)) {
        std::fprintf(stderr,
                     "Usage: %s [--entries N | --scan DIR | --file PATH] [--workers N] [--reps N] [--output PATH]\n",
                     argv[0]);
        return 1;
    }

    if (!options.filePath.empty()) {
        const int fd = ::open(options.filePath.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) fail(options.filePath.c_str());
        std::printf("file: %s, %llu bytes\n", options.filePath.c_str(), static_cast<unsigned long long>(fileSize(fd)));
        report("load", repeatInChildren(options.reps, [&](bool last) { return loadOnce(fd, nullptr, options, last); }));
        ::close(fd);
        return 0;
    }

    Source tree;
    if (options.scanPath.empty())
        generate(tree, options);
    else
        scan(tree, options);
    const DirEntry &root = tree.entries[tree.root];
    std::printf("tree: %u files + %u dirs, %d workers\n", root.fileCount, root.dirCount, options.workers);

    const int fd = ::memfd_create("savedscanbench", MFD_CLOEXEC);
    if (fd < 0) fail("memfd_create");
    const auto save = repeatInChildren(options.reps, [&](bool) { return saveOnce(tree, fd, options); });
    std::printf("checksum file size %llu\n", static_cast<unsigned long long>(fileSize(fd)));
    const auto load = repeatInChildren(options.reps, [&](bool last) { return loadOnce(fd, &root, options, last); });
    report("save", save);
    report("load", load);
    if (!options.outputPath.empty()) copyFile(fd, options.outputPath);
    ::close(fd);
    return 0;
}
