// Real-code benchmark for the DirEntry layout / store: builds a synthetic tree directly in the
// src/core DirEntryStore (no filesystem), then times Scanner::propagate(), a full tree walk and
// the PackedTreeMap / HeaderTreeMap / FlameGraph builds with the widgets' options.
//
// The source compiles against the old DirEntry (single `size` field) and the new one
// (`allocatedSize` + `apparentSize`), so one source measures before and after a layout change.
//
// Usage: graphbench [--entries N] [--seed S] [--reps R] [--workers W] [--only LIST]
//   --only LIST  comma-separated measurement groups: propagate, cold, walk, packed, header, flame (default:
//                all). "propagate (once)" is part of the tree setup and always printed, so --only propagate
//                prints just that line.
// Output: one "metric median min" line per measurement (microseconds), plus checksums.

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "direntrystore.h"
#include "filecategorizer.h"
#include "flamegraph.h"
#include "headertreemap.h"
#include "namestore.h"
#include "packedtreemap.h"
#include "scanner.h"

namespace {

using namespace ldirstat;
using Clock = std::chrono::steady_clock;

struct Options {
    uint64_t entries = 4u << 20;
    uint64_t seed = 42;
    int reps = 7;
    int workers = 16;
    std::vector<std::string> only; // empty: every group

    bool runs(std::string_view group) const { return only.empty() || std::find(only.begin(), only.end(), group) != only.end(); }
};

template<typename E> constexpr bool kHasAllocatedSize = requires(E e) { e.allocatedSize; };
constexpr bool kLayoutA = kHasAllocatedSize<DirEntry>;

// --- version-agnostic field access ---------------------------------------------------------------

template<typename E> uint64_t sortKey(const E &e) {
    if constexpr (requires { e.allocatedSize; })
        return e.allocatedSize;
    else
        return e.size;
}

template<typename E> uint64_t totalOf(const E &e) {
    return sortKey(e);
}

struct Record {
    EntryType type;
    uint64_t size;   // apparent bytes
    uint64_t blocks; // 512-byte blocks
    uint32_t nlink;
    uint32_t mtimeMinutes;
};

// Mirrors Scanner::scanDir() for one child; returns the child's contribution to the parent's
// direct totals (allocated, apparent).
template<typename E> void fillChild(E &e, const Record &r, uint64_t &parentAllocated, uint64_t &parentApparent) {
    e.type = r.type;
    uint64_t allocated = r.blocks * 512;
    if (r.type == EntryType::File && r.nlink > 1) allocated /= r.nlink;

    if constexpr (requires { e.allocatedSize; }) {
        e.mode = r.type == EntryType::Directory ? 040755 : 0100644;
        e.uid = 1000;
        e.gid = 1000;
        e.apparentSize = r.size;
        e.allocatedSize = allocated;
        if (r.type != EntryType::Directory) {
            parentAllocated += allocated;
            parentApparent += r.type == EntryType::File && r.nlink > 1 ? r.size / r.nlink : r.size;
        }
    } else {
        if (r.type == EntryType::Directory) {
            e.size = allocated;
        } else {
            e.size = r.size;
            parentAllocated += allocated;
        }
    }

    if (r.type == EntryType::File) {
        e.fileType = FileType::Unknown;
        e.hardLinks = static_cast<decltype(e.hardLinks)>(r.nlink);
        e.setModifiedMinutes(r.mtimeMinutes);
    }
}

template<typename E> void addDirTotals(E &e, uint64_t allocated, uint64_t apparent) {
    if constexpr (requires { e.allocatedSize; }) {
        e.allocatedSize += allocated;
        e.apparentSize += apparent;
    } else {
        (void)apparent;
        e.size += allocated;
    }
}

// --- generator -----------------------------------------------------------------------------------

class Generator {
public:
    Generator(DirEntryStore &store, const Options &options)
        : store_(store),
          options_(options),
          rng_(options.seed) {}

    EntryRef run() {
        std::vector<DirEntryStore::AppendCursor> cursors;
        for (int i = 0; i < options_.workers; ++i)
            cursors.push_back(store_.allocateAppendCursor());

        EntryRef root = store_.add(cursors[0]);
        DirEntry &rootEntry = store_[root];
        uint64_t unusedA = 0;
        uint64_t unusedB = 0;
        fillChild(rootEntry, {EntryType::Directory, 4096, 8, 1, 0}, unusedA, unusedB);
        ++created_;

        std::vector<EntryRef> pending{root};
        size_t worker = 0;
        while (!pending.empty()) {
            // Directories are handed out in random order, each to the next worker.
            std::uniform_int_distribution<size_t> pick(0, pending.size() - 1);
            const size_t index = pick(rng_);
            const EntryRef dir = pending[index];
            pending[index] = pending.back();
            pending.pop_back();
            fillDirectory(dir, cursors[worker], pending);
            worker = (worker + 1) % cursors.size();
        }
        return root;
    }

private:
    uint32_t childCountFor(size_t pendingDirs) {
        if (created_ >= options_.entries) return 0;
        // Keep the branching process from dying out before the target size.
        if (pendingDirs < 64) return 40;
        if (std::uniform_int_distribution<int>(0, 9999)(rng_) == 0)
            return std::uniform_int_distribution<uint32_t>(2000, 30000)(rng_);
        std::lognormal_distribution<double> fanout(std::log(5.0), 1.25);
        return static_cast<uint32_t>(std::min(fanout(rng_), 5000.0));
    }

    Record makeRecord() {
        std::uniform_real_distribution<double> u(0.0, 1.0);
        const double kind = u(rng_);
        Record r{EntryType::File, 0, 0, 1, std::uniform_int_distribution<uint32_t>(20'000'000, 29'000'000)(rng_)};
        if (kind < 0.11) {
            r.type = EntryType::Directory;
            r.size = 4096;
            r.blocks = 8;
            return r;
        }
        if (kind < 0.13) {
            r.type = EntryType::Symlink;
            r.size = std::uniform_int_distribution<uint64_t>(5, 80)(rng_);
            return r;
        }
        if (kind < 0.133) {
            r.type = EntryType::Other;
            return r;
        }

        const double shape = u(rng_);
        std::lognormal_distribution<double> sizeDist(std::log(6000.0), 2.4);
        r.size = static_cast<uint64_t>(std::min(sizeDist(rng_), 8.0e9));
        const uint64_t fullBlocks = (r.size + 4095) / 4096 * 8;
        if (shape < 0.03) {
            r.size = 0;
        } else if (shape < 0.05) {
            r.size %= 2048; // inline data: no blocks
        } else if (shape < 0.06) {
            r.blocks = fullBlocks / 8; // sparse
        } else {
            r.blocks = fullBlocks;
        }
        if (u(rng_) < 0.015) r.nlink = std::uniform_int_distribution<uint32_t>(2, 4)(rng_);
        return r;
    }

    void fillDirectory(EntryRef dirRef, DirEntryStore::AppendCursor &cursor, std::vector<EntryRef> &pending) {
        const uint32_t count = childCountFor(pending.size());
        EntryRef prev;
        uint32_t files = 0;
        uint32_t dirs = 0;
        uint32_t childCount = 0;
        uint64_t allocated = 0;
        uint64_t apparent = 0;
        EntryRef first;

        for (uint32_t i = 0; i < count; ++i) {
            const EntryRef ref = store_.add(cursor);
            if (!ref.valid()) break;
            ++created_;
            DirEntry &entry = store_[ref];
            const Record r = makeRecord();
            fillChild(entry, r, allocated, apparent);
            entry.parent = dirRef;
            if (prev.valid())
                store_[prev].nextSibling = ref;
            else
                first = ref;
            prev = ref;
            ++childCount;
            if (r.type == EntryType::File) ++files;
            if (r.type == EntryType::Directory) {
                ++dirs;
                pending.push_back(ref);
            }
        }

        DirEntry &dir = store_[dirRef];
        dir.firstChild = first;
        dir.childCount = childCount;
        dir.fileCount = files;
        dir.dirCount = dirs;
        addDirTotals(dir, allocated, apparent);
    }

    DirEntryStore &store_;
    const Options &options_;
    std::mt19937_64 rng_;
    uint64_t created_ = 0;
};

// Stable sort of every directory's children by the layout key (descending). Bench-side helper,
// only used to bring the synthetic tree into the order the scanner leaves it in.
void sortTree(DirEntryStore &store, EntryRef root) {
    struct Item {
        uint64_t key;
        EntryRef ref;
    };
    std::vector<Item> scratch;
    std::vector<EntryRef> stack{root};
    while (!stack.empty()) {
        const EntryRef dirRef = stack.back();
        stack.pop_back();
        DirEntry &dir = store[dirRef];
        scratch.clear();
        for (EntryRef c = dir.firstChild; c.valid(); c = store[c].nextSibling) {
            scratch.push_back({sortKey(store[c]), c});
            if (store[c].isDir()) stack.push_back(c);
        }
        if (scratch.size() < 2) continue;
        std::stable_sort(scratch.begin(), scratch.end(), [](const Item &a, const Item &b) { return a.key > b.key; });
        dir.firstChild = scratch[0].ref;
        for (size_t i = 0; i + 1 < scratch.size(); ++i)
            store[scratch[i].ref].nextSibling = scratch[i + 1].ref;
        store[scratch.back().ref].nextSibling = kNoEntry;
    }
}

// --- focus selection -----------------------------------------------------------------------------

struct Foci {
    EntryRef root;
    EntryRef deep;
    EntryRef largest;
};

Foci pickFoci(const DirEntryStore &store, EntryRef root) {
    struct Item {
        EntryRef ref;
        uint32_t depth;
    };
    std::vector<Item> dirs;
    std::vector<Item> stack{{root, 0}};
    uint32_t maxDepth = 0;
    while (!stack.empty()) {
        const Item item = stack.back();
        stack.pop_back();
        dirs.push_back(item);
        maxDepth = std::max(maxDepth, item.depth);
        const DirEntry &dir = store[item.ref];
        for (EntryRef c = dir.firstChild; c.valid(); c = store[c].nextSibling)
            if (store[c].isDir()) stack.push_back({c, item.depth + 1});
    }
    Foci foci{root, root, root};
    uint32_t bestSubtree = 0;
    uint32_t bestChildren = 0;
    for (const Item &item : dirs) {
        const DirEntry &dir = store[item.ref];
        const uint32_t subtree = dir.fileCount + dir.dirCount;
        if (item.depth == maxDepth / 2 && subtree > bestSubtree) {
            bestSubtree = subtree;
            foci.deep = item.ref;
        }
        if (dir.childCount > bestChildren) {
            bestChildren = dir.childCount;
            foci.largest = item.ref;
        }
    }
    return foci;
}

// --- graph builds --------------------------------------------------------------------------------

constexpr float kGraphWidth = 2560.0f;
constexpr float kGraphHeight = 1400.0f;

PackedTreeMapOptions packedOptions() {
    PackedTreeMapOptions o;
    o.width = kGraphWidth;
    o.height = kGraphHeight;
    o.minNodeArea = 16.0f;
    o.minNodeSide = 3.0f;
    o.minDirAreaForChildren = 96.0f;
    o.minDirSideForChildren = 10.0f;
    o.maxDepth = 64;
    return o;
}

HeaderTreeMapOptions headerOptions() {
    const float lineHeight = 17.0f;
    HeaderTreeMapOptions o;
    o.width = kGraphWidth;
    o.height = kGraphHeight;
    o.headerHeight = lineHeight + 4.0f;
    o.padding = std::max(3.0f, std::round(lineHeight * 0.25f));
    o.minNodeArea = 4.0f;
    o.minContentSide = std::max(10.0f, std::round(o.headerHeight * 0.7f));
    o.minContentArea = std::max(96.0f, o.headerHeight * 12.0f);
    o.maxDepth = 64;
    return o;
}

FlameGraphOptions flameOptions() {
    FlameGraphOptions o;
    o.width = kGraphWidth;
    o.maxDepth = FlameGraph::kMaxDepthLimit;
    return o;
}

uint64_t mix(uint64_t h, uint64_t v) {
    return (h ^ v) * 0x100000001b3ull;
}

uint64_t hashRect(uint64_t h, const TreeMapRect &r) {
    h = mix(h, std::bit_cast<uint32_t>(r.x));
    h = mix(h, std::bit_cast<uint32_t>(r.y));
    h = mix(h, std::bit_cast<uint32_t>(r.width));
    return mix(h, std::bit_cast<uint32_t>(r.height));
}

struct BuildResult {
    size_t nodes = 0;
    uint64_t hash = 0xcbf29ce484222325ull;
};

// Each graph type keeps one instance across builds, like the widgets do. Only build() is timed;
// the checksum is taken from the retained result afterwards.
struct PackedCase {
    PackedTreeMap map;
    void build(const DirEntryStore &store, EntryRef focus) { map.build(store, focus, packedOptions()); }
    BuildResult checksum() const {
        BuildResult r;
        r.nodes = map.nodes().size();
        for (const auto &n : map.nodes())
            r.hash = hashRect(r.hash, n.rect);
        return r;
    }
};

struct HeaderCase {
    HeaderTreeMap map;
    void build(const DirEntryStore &store, EntryRef focus) { map.build(store, focus, headerOptions()); }
    BuildResult checksum() const {
        BuildResult r;
        r.nodes = map.nodes().size();
        for (const auto &n : map.nodes())
            r.hash = hashRect(r.hash, n.rect);
        return r;
    }
};

struct FlameCase {
    FlameGraph graph;
    void build(const DirEntryStore &store, EntryRef focus) { graph.build(store, focus, flameOptions()); }
    BuildResult checksum() const {
        BuildResult r;
        for (int row = 0; row < graph.rowCount(); ++row) {
            for (const FlameRect &rect : graph.row(row)) {
                ++r.nodes;
                r.hash = mix(r.hash, std::bit_cast<uint32_t>(rect.x1));
                r.hash = mix(r.hash, std::bit_cast<uint32_t>(rect.x2));
            }
        }
        return r;
    }
};

double microsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

void report(const char *name, const std::vector<double> &samples) {
    std::printf("%-28s %12.2f %12.2f\n", name, median(samples), *std::min_element(samples.begin(), samples.end()));
}

// Evicts the entry pages from all cache levels (L3 is 96 MiB on the reference machine).
void flushCaches() {
    static std::vector<uint64_t> buffer(256u << 17); // 256 MiB
    uint64_t sum = 0;
    for (size_t i = 0; i < buffer.size(); i += 8) {
        buffer[i] += 1;
        sum += buffer[i];
    }
    asm volatile("" : : "r"(sum) : "memory");
}

template<typename Fn> double timeWarm(Fn &&fn) {
    // Batch tiny builds so timer resolution does not dominate.
    fn();
    auto t0 = Clock::now();
    int iterations = 0;
    do {
        fn();
        ++iterations;
    } while (microsSince(t0) < 20.0);
    return microsSince(t0) / iterations;
}

uint64_t walk(const DirEntryStore &store, EntryRef root) {
    uint64_t sum = 0;
    std::vector<EntryRef> stack{root};
    while (!stack.empty()) {
        const DirEntry &dir = store[stack.back()];
        stack.pop_back();
        for (EntryRef c = dir.firstChild; c.valid();) {
            const DirEntry &child = store[c];
            sum += layoutSizeOf(child);
            if (child.firstChild.valid()) stack.push_back(c);
            c = child.nextSibling;
        }
    }
    return sum;
}

bool parseArgs(int argc, char **argv, Options &options) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (i + 1 >= argc) return false;
        const char *value = argv[++i];
        if (arg == "--entries")
            options.entries = std::strtoull(value, nullptr, 10);
        else if (arg == "--seed")
            options.seed = std::strtoull(value, nullptr, 10);
        else if (arg == "--reps")
            options.reps = static_cast<int>(std::strtol(value, nullptr, 10));
        else if (arg == "--workers")
            options.workers = static_cast<int>(std::strtol(value, nullptr, 10));
        else if (arg == "--only") {
            for (std::string_view list = value; !list.empty();) {
                const std::string_view group = list.substr(0, list.find(','));
                list.remove_prefix(std::min(list.size(), group.size() + 1));
                if (group != "propagate" && group != "cold" && group != "walk" && group != "packed" && group != "header"
                    && group != "flame")
                    return false;
                options.only.emplace_back(group);
            }
        } else
            return false;
    }
    return options.entries > 0 && options.reps > 0 && options.workers > 0;
}

} // namespace

int main(int argc, char **argv) {
    Options options;
    if (!parseArgs(argc, argv, options)) {
        std::fprintf(
            stderr,
            "Usage: %s [--entries N] [--seed S] [--reps R] [--workers W] [--only propagate,cold,walk,packed,header,flame]\n",
            argv[0]);
        return 1;
    }

    DirEntryStore store;
    NameStore names;
    Scanner scanner(store, names);

    const EntryRef root = Generator(store, options).run();

    auto t0 = Clock::now();
    scanner.propagate(root);
    const double propagateUs = microsSince(t0);
    sortTree(store, root);

    const DirEntry &rootEntry = store[root];
    const Foci foci = pickFoci(store, root);
    std::printf("layout: %s, entries: %u files + %u dirs + root, pages: %u, root total: %llu\n",
                kLayoutA ? "A (allocatedSize/apparentSize)" : "legacy (size)",
                rootEntry.fileCount,
                rootEntry.dirCount,
                store.pageCount(),
                static_cast<unsigned long long>(totalOf(rootEntry)));
    std::printf("foci: deep dir %u children, largest dir %u children\n",
                store[foci.deep].childCount,
                store[foci.largest].childCount);
    std::printf("%-28s %12s %12s   (microseconds)\n", "metric", "median", "min");
    report("propagate (once)", {propagateUs});

    // Cold root PackedTreeMap build: the build users wait on after a scan. The widget starts from a
    // fresh map after a scan, so each rep builds into a new one; construction and destruction stay
    // outside the timed region.
    std::vector<double> cold;
    for (int rep = 0; rep < (options.runs("cold") ? options.reps : 0); ++rep) {
        PackedCase fresh;
        flushCaches();
        auto start = Clock::now();
        fresh.build(store, root);
        cold.push_back(microsSince(start));
        asm volatile("" : : "r"(fresh.map.nodes().data()) : "memory");
    }
    if (!cold.empty()) report("packed root (cold)", cold);

    std::vector<double> walkSamples;
    uint64_t walkSum = 0;
    for (int rep = 0; rep < (options.runs("walk") ? options.reps : 0); ++rep) {
        auto start = Clock::now();
        walkSum = walk(store, root);
        walkSamples.push_back(microsSince(start));
    }
    if (!walkSamples.empty()) report("walk", walkSamples);

    std::vector<std::pair<std::string, BuildResult>> checks;
    auto runWarm = [&](const char *name, auto &graph, EntryRef focus) {
        std::vector<double> samples;
        for (int rep = 0; rep < options.reps; ++rep) {
            std::vector<double> inner;
            for (int i = 0; i < 11; ++i)
                inner.push_back(timeWarm([&] { graph.build(store, focus); }));
            samples.push_back(median(inner));
        }
        report(name, samples);
        checks.emplace_back(name, graph.checksum());
    };
    PackedCase packed;
    HeaderCase header;
    FlameCase flame;
    if (options.runs("packed")) {
        runWarm("packed root", packed, foci.root);
        runWarm("packed deep", packed, foci.deep);
        runWarm("packed largest", packed, foci.largest);
    }
    if (options.runs("header")) {
        runWarm("header root", header, foci.root);
        runWarm("header deep", header, foci.deep);
        runWarm("header largest", header, foci.largest);
    }
    if (options.runs("flame")) {
        runWarm("flame root", flame, foci.root);
        runWarm("flame deep", flame, foci.deep);
        runWarm("flame largest", flame, foci.largest);
    }

    // THP backing of the process (entry pages dominate it).
    if (std::FILE *f = std::fopen("/proc/self/smaps_rollup", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), f))
            if (std::strncmp(line, "AnonHugePages:", 14) == 0) std::printf("thp %s", line + 14);
        std::fclose(f);
    }
    if (!walkSamples.empty()) std::printf("checksum walk %llu\n", static_cast<unsigned long long>(walkSum));
    for (const auto &[name, r] : checks)
        std::printf("checksum %-16s nodes %8zu hash %016llx\n", name.c_str(), r.nodes, static_cast<unsigned long long>(r.hash));
    return 0;
}
