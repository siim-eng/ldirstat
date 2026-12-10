// Time FileIndex::build, runFileQuery and sortFileRows on a synthetic tree in DirEntryStore and NameStore.
//
// The tree has `dirs` directories whose parent is drawn uniformly or from the last 50
// directories (depth <= 40), `files` files with geometric counts per directory, names of 4-21 random
// letters with '_' and some capitals plus one of 14 extensions, 1 % of directories named node_modules,
// lognormal sizes in 4 KiB blocks, random mtimes (1 % unknown), 2 % with hardLinks = 2, owner and group
// from 4 ids and one of 4 modes (1 % unknown). Children of a directory are appended together in BFS
// order, like one scan worker per directory.
//
// Each measurement runs the code path with the cancel checks compiled out (null ticket, "off") and with a
// ticket that never fires ("on"), interleaved, and prints median / min / max in milliseconds.
//
// --rank sets QueryRequest::rankMatches on every query (the "Best name matches" path), prints the name hit
// count and times selectStrip on the result.
//
// Narrowing flags for quick before/after comparisons (bench/abcompare.sh, docs/agent-tooling.md); the
// defaults run index, filter, sort and latency:
//   --only LIST       comma-separated sections: index, filter, meta, strip, sort, latency. "strip" times only
//                     selectStrip (needs --rank); "filter" with --rank also times selectStrip, as before.
//                     "meta" (opt-in) times category, file-type, modified-time and combined filters.
//   --checks MODE     on, off or both (default): time only the run with or without cancel checks.
//   --sort-keys LIST  comma-separated subset of size, mtime, links, name, owner, group, perms, folder
//                     (default: size, mtime, links, name). "folder" also times the Folder sort after a
//                     Size sort and on the matches of each sparse query (--query; default 'adq',
//                     about 1 % of the default tree's files in some 19 K folders).
//   --no-std-sort     skip the serial std::sort reference timings in the sort section.
//
// Usage: filelistbench [--files N] [--dirs N] [--threads N] [--reps N] [--seed N] [--only LIST] [--rank] [--query TEXT]...
//                      [--checks on|off|both] [--sort-keys LIST] [--no-std-sort]

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/stat.h>

#include "direntrystore.h"
#include "filecategorizer.h"
#include "filelist/fileindex.h"
#include "filelist/filequery.h"
#include "filelist/filequeryrunner.h"
#include "filelist/filestrip.h"
#include "namestore.h"

namespace {

using namespace ldirstat;
using Clock = std::chrono::steady_clock;

struct Options {
    uint32_t files = 10'000'000;
    uint32_t dirs = 1'000'000;
    int threads = 8;
    int reps = 5;
    uint64_t seed = 42;
    std::vector<std::string> only;    // empty: every section
    std::vector<std::string> queries; // empty: the default query set
    bool rank = false;                // QueryRequest::rankMatches
    bool checksOff = true;            // time the run without cancel checks (null ticket)
    bool checksOn = true;             // time the run with a ticket that never fires
    std::vector<SortKey> sortKeys{SortKey::Size, SortKey::Modified, SortKey::Links, SortKey::Name};
    bool stdSort = true; // the serial std::sort reference in the sort section

    bool runs(std::string_view section) const {
        return only.empty() || std::find(only.begin(), only.end(), section) != only.end();
    }
    bool runsExplicit(std::string_view section) const { return std::find(only.begin(), only.end(), section) != only.end(); }
    bool sorts(SortKey key) const { return std::find(sortKeys.begin(), sortKeys.end(), key) != sortKeys.end(); }
};

std::vector<std::string> splitList(std::string_view text) {
    std::vector<std::string> items;
    while (!text.empty()) {
        const size_t comma = text.find(',');
        if (comma != 0) items.emplace_back(text.substr(0, comma));
        if (comma == std::string_view::npos) break;
        text.remove_prefix(comma + 1);
    }
    return items;
}

double msSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

struct Stats {
    double median = 0;
    double min = 0;
    double max = 0;
};

Stats statsOf(std::vector<double> samples) {
    std::sort(samples.begin(), samples.end());
    return {samples[samples.size() / 2], samples.front(), samples.back()};
}

void printStats(const char *label, const Stats &s) {
    std::printf("  %-6s median %8.1f  min %8.1f  max %8.1f ms\n", label, s.median, s.min, s.max);
}

long vmHwmKb() {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line))
        if (line.starts_with("VmHWM:")) return std::strtol(line.c_str() + 6, nullptr, 10);
    return -1;
}

struct Synthetic {
    DirEntryStore entries;
    NameStore names;
    EntryRef root;
    uint64_t nameBytes = 0;
    uint32_t maxDepth = 0;
};

void generate(Synthetic &tree, const Options &options) {
    std::mt19937_64 rng(options.seed);
    const uint32_t dirCount = std::max<uint32_t>(options.dirs, 1);

    // Parents and depths.
    std::vector<uint32_t> parent(dirCount, UINT32_MAX);
    std::vector<uint8_t> depth(dirCount, 0);
    for (uint32_t i = 1; i < dirCount; ++i) {
        uint32_t p = 0;
        for (int attempt = 0; attempt < 8; ++attempt) {
            if (rng() % 2 == 0)
                p = static_cast<uint32_t>(rng() % i);
            else
                p = i - 1 - static_cast<uint32_t>(rng() % std::min<uint32_t>(i, 50));
            if (depth[p] < 40) break;
            p = 0;
        }
        parent[i] = p;
        depth[i] = static_cast<uint8_t>(depth[p] + 1);
        tree.maxDepth = std::max<uint32_t>(tree.maxDepth, depth[i]);
    }

    // Child lists (CSR) and geometric file counts.
    std::vector<uint32_t> childBegin(dirCount + 1, 0);
    for (uint32_t i = 1; i < dirCount; ++i)
        ++childBegin[parent[i] + 1];
    for (uint32_t i = 0; i < dirCount; ++i)
        childBegin[i + 1] += childBegin[i];
    std::vector<uint32_t> children(dirCount);
    {
        std::vector<uint32_t> fill(childBegin.begin(), childBegin.end() - 1);
        for (uint32_t i = 1; i < dirCount; ++i)
            children[fill[parent[i]]++] = i;
    }
    std::vector<uint32_t> fileCounts(dirCount, 0);
    std::geometric_distribution<uint32_t> geometric(1.0 / (1.0 + double(options.files) / dirCount));
    uint64_t assigned = 0;
    for (uint32_t i = 0; i < dirCount && assigned < options.files; ++i) {
        fileCounts[i] = static_cast<uint32_t>(std::min<uint64_t>(geometric(rng), options.files - assigned));
        assigned += fileCounts[i];
    }
    while (assigned < options.files) {
        ++fileCounts[rng() % dirCount];
        ++assigned;
    }

    static constexpr std::array<std::string_view, 14>
        kExtensions{".txt", ".cpp", ".h", ".jpg", ".png", ".mp4", ".iso", ".pdf", ".json", ".js", ".so", ".o", ".log", ".md"};
    std::string name;
    auto randomName = [&](bool isFile) {
        name.clear();
        const auto length = static_cast<size_t>(4 + rng() % 18);
        for (size_t i = 0; i < length; ++i) {
            const uint64_t r = rng() % 64;
            if (r < 52)
                name.push_back(static_cast<char>('a' + r % 26));
            else if (r < 58)
                name.push_back(static_cast<char>('A' + r % 26));
            else
                name.push_back('_');
        }
        if (isFile) name += kExtensions[rng() % kExtensions.size()];
        return std::string_view(name);
    };

    auto entryCursor = tree.entries.allocateAppendCursor();
    auto nameCursor = tree.names.allocateAppendCursor();
    auto addEntry = [&](EntryRef parentRef, EntryType type, std::string_view entryName) {
        const EntryRef ref = tree.entries.add(entryCursor);
        if (!ref.valid()) {
            std::fprintf(stderr, "entry store full\n");
            std::exit(1);
        }
        DirEntry &entry = tree.entries[ref];
        entry.type = type;
        entry.parent = parentRef;
        entry.name = tree.names.add(nameCursor, entryName);
        tree.nameBytes += entryName.size();
        return ref;
    };

    std::lognormal_distribution<double> lognormal(9.0, 2.5);
    // Owners, groups and modes come from their own generator, so the rest of the tree stays as before.
    std::mt19937_64 ownerRng(options.seed ^ 0x9e3779b97f4a7c15u);
    constexpr std::array<uint32_t, 4> kIds{0, 1000, 1001, 65534};
    constexpr std::array<uint16_t, 4> kModes{S_IFREG | 0644, S_IFREG | 0600, S_IFREG | 0755, S_IFREG | 0664};
    std::vector<EntryRef> dirRef(dirCount);
    dirRef[0] = addEntry(kNoEntry, EntryType::Directory, "/synthetic/root");
    DirEntry &rootEntry = tree.entries[dirRef[0]];
    rootEntry.fileCount = options.files;
    rootEntry.dirCount = dirCount - 1;
    tree.root = dirRef[0];

    std::vector<uint32_t> queue{0};
    queue.reserve(dirCount);
    for (size_t q = 0; q < queue.size(); ++q) {
        const uint32_t d = queue[q];
        uint32_t subLeft = childBegin[d + 1] - childBegin[d];
        uint32_t filesLeft = fileCounts[d];
        uint32_t nextSub = childBegin[d];
        EntryRef previous = kNoEntry;
        uint32_t childCount = 0;
        while (subLeft + filesLeft > 0) {
            EntryRef ref;
            if (rng() % (subLeft + filesLeft) < subLeft) {
                const uint32_t sub = children[nextSub++];
                --subLeft;
                const bool nodeModules = rng() % 100 == 0;
                ref =
                    addEntry(dirRef[d], EntryType::Directory, nodeModules ? std::string_view("node_modules") : randomName(false));
                dirRef[sub] = ref;
                queue.push_back(sub);
            } else {
                --filesLeft;
                const std::string_view fileName = randomName(true);
                ref = addEntry(dirRef[d], EntryType::File, fileName);
                DirEntry &entry = tree.entries[ref];
                entry.fileType = FileCategorizer::categorize(fileName);
                const auto blocks = static_cast<uint64_t>(lognormal(rng) / 4096.0) + 1;
                entry.allocatedSize = blocks * 4096;
                entry.apparentSize = entry.allocatedSize;
                entry.setModifiedMinutes(rng() % 100 == 0 ? 0 : static_cast<uint32_t>(20'000'000 + rng() % 9'000'000));
                entry.hardLinks = rng() % 50 == 0 ? 2 : 1;
                entry.uid = kIds[ownerRng() % kIds.size()];
                entry.gid = kIds[ownerRng() % kIds.size()];
                entry.mode = ownerRng() % 100 == 0 ? 0 : kModes[ownerRng() % kModes.size()]; // 1 % unknown
            }
            if (previous.valid())
                tree.entries[previous].nextSibling = ref;
            else
                tree.entries[dirRef[d]].firstChild = ref;
            previous = ref;
            ++childCount;
        }
        tree.entries[dirRef[d]].childCount = childCount;
    }
}

// Edge shapes for cancel latency: a chain of `levels` directories with one file each, one directory
// holding `flatFiles` files, or one directory holding `wideDirs` empty subdirectories. Names are short
// random letters, plus an extension for files.
void generateShape(Synthetic &tree, uint32_t levels, uint32_t flatFiles, uint32_t wideDirs = 0) {
    std::mt19937_64 rng(1);
    auto entryCursor = tree.entries.allocateAppendCursor();
    auto nameCursor = tree.names.allocateAppendCursor();
    std::string name;
    auto add = [&](EntryRef parentRef, EntryType type, bool withExtension) {
        name.assign(static_cast<size_t>(4 + rng() % 8), 'a');
        for (char &c : name)
            c = static_cast<char>('a' + rng() % 26);
        if (withExtension) name += ".dat";
        const EntryRef ref = tree.entries.add(entryCursor);
        if (!ref.valid()) {
            std::fprintf(stderr, "entry store full\n");
            std::exit(1);
        }
        DirEntry &entry = tree.entries[ref];
        entry.type = type;
        entry.parent = parentRef;
        entry.name = tree.names.add(nameCursor, name);
        if (type == EntryType::File) {
            entry.allocatedSize = 4096 * (1 + rng() % 1000);
            entry.setModifiedMinutes(1 + static_cast<uint32_t>(rng() % 1'000'000));
            entry.hardLinks = 1;
        }
        return ref;
    };
    auto link = [&](EntryRef parentRef, EntryRef previous, EntryRef ref) {
        if (previous.valid())
            tree.entries[previous].nextSibling = ref;
        else
            tree.entries[parentRef].firstChild = ref;
        ++tree.entries[parentRef].childCount;
    };
    tree.root = add(kNoEntry, EntryType::Directory, false);
    if (levels > 0) {
        tree.entries[tree.root].fileCount = levels;
        tree.entries[tree.root].dirCount = levels - 1;
        EntryRef dir = tree.root;
        for (uint32_t level = 0; level < levels; ++level) {
            const EntryRef file = add(dir, EntryType::File, true);
            link(dir, kNoEntry, file);
            if (level + 1 == levels) break;
            const EntryRef sub = add(dir, EntryType::Directory, false);
            link(dir, file, sub);
            dir = sub;
        }
        tree.maxDepth = levels - 1;
    }
    EntryRef previous = kNoEntry;
    for (uint32_t f = 0; f < flatFiles; ++f) {
        const EntryRef file = add(tree.root, EntryType::File, true);
        link(tree.root, previous, file);
        previous = file;
    }
    if (flatFiles > 0) tree.entries[tree.root].fileCount = flatFiles;
    previous = kNoEntry;
    for (uint32_t d = 0; d < wideDirs; ++d) {
        const EntryRef sub = add(tree.root, EntryType::Directory, false);
        link(tree.root, previous, sub);
        previous = sub;
    }
    if (wideDirs > 0) tree.entries[tree.root].dirCount = wideDirs;
}

// Runs fn(cancel) reps times with checks off and on, interleaved (or only one of them, see --checks).
template<typename Fn> void measureOffOn(const char *title, const Options &options, Fn &&fn) {
    std::atomic<uint64_t> never{0};
    std::vector<double> off;
    std::vector<double> on;
    for (int rep = 0; rep < options.reps; ++rep) {
        for (const bool enabled : {false, true}) {
            if (!(enabled ? options.checksOn : options.checksOff)) continue;
            const CancelTicket ticket = enabled ? CancelTicket{&never, 0} : CancelTicket{};
            const auto start = Clock::now();
            fn(ticket);
            (enabled ? on : off).push_back(msSince(start));
        }
    }
    std::printf("%s\n", title);
    if (!off.empty()) printStats("off", statsOf(off));
    if (!on.empty()) printStats("on", statsOf(on));
    if (!off.empty() && !on.empty())
        std::printf("  on/off median %+.1f %%\n", (statsOf(on).median / statsOf(off).median - 1.0) * 100.0);
}

// Starts fn(ticket) on a thread, bumps the ticket after `delay`, and returns the ms from bump to return.
template<typename Fn> double cancelLatency(std::chrono::microseconds delay, Fn &&fn, bool &cancelled) {
    std::atomic<uint64_t> current{0};
    std::atomic<int64_t> finishedAt{0};
    std::atomic<bool> wasCancelled{false};
    Clock::time_point bumpedAt;
    {
        std::jthread job([&] {
            wasCancelled.store(fn(CancelTicket{&current, 0}));
            finishedAt.store(Clock::now().time_since_epoch().count());
        });
        std::this_thread::sleep_for(delay);
        bumpedAt = Clock::now();
        current.fetch_add(1);
    }
    cancelled = wasCancelled.load();
    const Clock::time_point finished{Clock::duration(finishedAt.load())};
    return std::chrono::duration<double, std::milli>(finished - bumpedAt).count();
}

const char *keyName(SortKey key) {
    switch (key) {
    case SortKey::None: return "none";
    case SortKey::Name: return "name";
    case SortKey::Size: return "size";
    case SortKey::Modified: return "mtime";
    case SortKey::Links: return "links";
    case SortKey::Owner: return "owner";
    case SortKey::Group: return "group";
    case SortKey::Permissions: return "perms";
    case SortKey::Folder: return "folder";
    }
    return "?";
}

// Serial gather and std::sort of (key, row) pairs on the same input.
struct PairItem {
    uint64_t key;
    uint32_t row;
    EntryRef ref;
};

double baselineSort(const Synthetic &tree,
                    const FileIndex &index,
                    const std::vector<uint32_t> &rows,
                    SortKey key,
                    bool descending) {
    std::vector<PairItem> items(rows.size());
    const auto start = Clock::now();
    for (size_t i = 0; i < rows.size(); ++i) {
        const EntryRef ref = index.fileRef(rows[i]);
        const DirEntry &entry = tree.entries[ref];
        uint64_t k = 0;
        switch (key) {
        case SortKey::Size: k = descending ? ~entry.allocatedSize : entry.allocatedSize; break;
        case SortKey::Modified: {
            const uint32_t m = entry.modifiedMinutes();
            k = m == 0 ? UINT32_MAX : (descending ? uint32_t(~m) : m - 1);
            break;
        }
        case SortKey::Links: k = descending ? uint32_t(~entry.hardLinks) : entry.hardLinks; break;
        case SortKey::Owner:
        case SortKey::Group: {
            const uint32_t id = key == SortKey::Owner ? entry.uid : entry.gid;
            k = entry.mode == 0 ? UINT32_MAX : (descending ? UINT32_MAX - 1 - id : id);
            break;
        }
        case SortKey::Permissions: {
            const uint32_t bits = entry.mode & 07777u;
            k = entry.mode == 0 ? 010000u : (descending ? 07777u - bits : bits);
            break;
        }
        case SortKey::Name:
        case SortKey::Folder: {
            // Name: 8 folded name bytes. Folder: the folder rank, then 4 folded name bytes.
            const std::string_view name = tree.names.getUnlocked(entry.name);
            const size_t bytes = key == SortKey::Name ? 8 : 4;
            if (key == SortKey::Folder) k = index.dirRank(index.dirOfFile(rows[i]));
            for (size_t b = 0; b < bytes; ++b)
                k = k << 8 | (b < name.size() ? static_cast<uint8_t>(foldAscii(name[b])) : 0u);
            if (descending) k = ~k;
            break;
        }
        case SortKey::None: break;
        }
        items[i] = {k, rows[i], ref};
    }
    if (key == SortKey::Name || key == SortKey::Folder) {
        const size_t tailFrom = key == SortKey::Name ? 8 : 4;
        std::sort(items.begin(), items.end(), [&](const PairItem &a, const PairItem &b) {
            if (a.key != b.key) return a.key < b.key;
            const std::string_view na = tree.names.getUnlocked(tree.entries[a.ref].name);
            const std::string_view nb = tree.names.getUnlocked(tree.entries[b.ref].name);
            const size_t common = std::min(na.size(), nb.size());
            for (size_t i = std::min(common, tailFrom); i < common; ++i) {
                const auto ca = static_cast<uint8_t>(foldAscii(na[i]));
                const auto cb = static_cast<uint8_t>(foldAscii(nb[i]));
                if (ca != cb) return descending ? ca > cb : ca < cb;
            }
            if (na.size() != nb.size()) return descending ? na.size() > nb.size() : na.size() < nb.size();
            return a.row < b.row;
        });
    } else {
        std::sort(items.begin(), items.end(), [](const PairItem &a, const PairItem &b) {
            return a.key != b.key ? a.key < b.key : a.row < b.row;
        });
    }
    return msSince(start);
}

} // namespace

int main(int argc, char **argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto next = [&]() -> uint64_t {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", argv[i]);
                std::exit(2);
            }
            return std::strtoull(argv[++i], nullptr, 10);
        };
        if (arg == "--files")
            options.files = static_cast<uint32_t>(next());
        else if (arg == "--dirs")
            options.dirs = static_cast<uint32_t>(next());
        else if (arg == "--threads")
            options.threads = static_cast<int>(next());
        else if (arg == "--reps") {
            const uint64_t reps = next();
            if (reps < 1 || reps > 1000) {
                std::fprintf(stderr, "--reps must be 1..1000\n");
                return 2;
            }
            options.reps = static_cast<int>(reps);
        } else if (arg == "--seed")
            options.seed = next();
        else if (arg == "--only" && i + 1 < argc) {
            options.only = splitList(argv[++i]);
            for (const std::string &section : options.only) {
                if (section != "index" && section != "filter" && section != "meta" && section != "strip" && section != "sort"
                    && section != "latency") {
                    std::fprintf(stderr, "--only: unknown section '%s'\n", section.c_str());
                    return 2;
                }
            }
        } else if (arg == "--query" && i + 1 < argc)
            options.queries.emplace_back(argv[++i]);
        else if (arg == "--rank")
            options.rank = true;
        else if (arg == "--checks" && i + 1 < argc) {
            const std::string_view mode = argv[++i];
            if (mode != "on" && mode != "off" && mode != "both") {
                std::fprintf(stderr, "--checks must be on, off or both\n");
                return 2;
            }
            options.checksOn = mode != "off";
            options.checksOff = mode != "on";
        } else if (arg == "--sort-keys" && i + 1 < argc) {
            options.sortKeys.clear();
            for (const std::string &name : splitList(argv[++i])) {
                if (name == "size")
                    options.sortKeys.push_back(SortKey::Size);
                else if (name == "mtime")
                    options.sortKeys.push_back(SortKey::Modified);
                else if (name == "links")
                    options.sortKeys.push_back(SortKey::Links);
                else if (name == "name")
                    options.sortKeys.push_back(SortKey::Name);
                else if (name == "owner")
                    options.sortKeys.push_back(SortKey::Owner);
                else if (name == "group")
                    options.sortKeys.push_back(SortKey::Group);
                else if (name == "perms")
                    options.sortKeys.push_back(SortKey::Permissions);
                else if (name == "folder")
                    options.sortKeys.push_back(SortKey::Folder);
                else {
                    std::fprintf(stderr, "--sort-keys: unknown key '%s'\n", name.c_str());
                    return 2;
                }
            }
        } else if (arg == "--no-std-sort")
            options.stdSort = false;
        else {
            std::fprintf(stderr,
                         "usage: filelistbench [--files N] [--dirs N] [--threads N] [--reps N] [--seed N] [--only "
                         "index,filter,meta,strip,sort,latency] [--rank] [--query TEXT]... [--checks on|off|both] "
                         "[--sort-keys size,mtime,links,name,owner,group,perms,folder] [--no-std-sort]\n");
            return 2;
        }
    }
    if (options.runs("strip") && !options.runs("filter") && !options.rank) {
        std::fprintf(stderr, "--only strip needs --rank\n");
        return 2;
    }

    Synthetic tree;
    auto start = Clock::now();
    generate(tree, options);
    std::printf("synthetic tree: %u dirs, %u files, max depth %u, %u entry pages, %u name pages, avg name %.1f B, %.0f ms\n",
                options.dirs,
                options.files,
                tree.maxDepth,
                tree.entries.pageCount(),
                tree.names.pageCount(),
                double(tree.nameBytes) / (double(options.files) + options.dirs),
                msSince(start));
    std::printf("threads N = %d, reps = %d, kCancelCheckInterval = %u, rankMatches = %d\n\n",
                options.threads,
                options.reps,
                kCancelCheckInterval,
                options.rank ? 1 : 0);

    if (options.runs("index"))
        measureOffOn("FileIndex::build", options, [&](CancelTicket cancel) {
            auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1, cancel);
            if (!index) std::abort();
        });
    const auto index = FileIndex::build(tree.entries, tree.names, tree.root, 1);
    std::printf("index: %u dirs, %u files, memoryBytes %.1f MB (%.2f B per entry)\n\n",
                index->dirCount(),
                index->fileCount(),
                double(index->memoryBytes()) / (1 << 20),
                double(index->memoryBytes()) / (double(index->dirCount()) + index->fileCount()));

    auto request = [&](const FileQuery *query, int threads, SortSpec sort, CancelTicket cancel) {
        QueryRequest r;
        r.index = index.get();
        r.entries = &tree.entries;
        r.names = &tree.names;
        r.rootDir = 0;
        r.query = query;
        r.sort = sort;
        r.threadCount = threads;
        r.cancel = cancel;
        r.rankMatches = options.rank;
        return r;
    };

    const std::vector<std::string> queries =
        options.queries.empty() ? std::vector<std::string>{"zzzq", "qx", "node_modules", "a", ".iso", "list opus docs", ""}
                                : options.queries;
    const bool timeFilter = options.runs("filter");
    const bool timeStrip = options.rank && (timeFilter || options.runs("strip"));
    for (const std::string &text : timeFilter || timeStrip ? queries : std::vector<std::string>{}) {
        const ParsedQuery parsed = parseFileQuery(text);
        MatchRanking ranking;
        if (!timeFilter) // --only strip: the ranking comes from one untimed filter
            ranking = runFileQuery(request(&parsed.query, options.threads, {SortKey::None, false}, {})).ranking;
        for (const int threads : timeFilter ? std::vector<int>{1, options.threads} : std::vector<int>{}) {
            size_t rows = 0;
            char title[128];
            std::snprintf(title, sizeof(title), "filter '%s' threads=%d", text.c_str(), threads);
            measureOffOn(title, options, [&](CancelTicket cancel) {
                QueryResult result = runFileQuery(request(&parsed.query, threads, {SortKey::None, false}, cancel));
                rows = result.rows.size();
                ranking = std::move(result.ranking);
            });
            std::printf("  rows %zu\n", rows);
            if (options.rank) std::printf("  name hits %zu\n", ranking.nameHits.size());
        }
        if (timeStrip && !ranking.empty()) {
            // The strip re-pick after a header click, without the filter.
            for (const SortSpec sort : {SortSpec{SortKey::Size, true}, SortSpec{SortKey::Name, false}}) {
                char title[128];
                std::snprintf(title,
                              sizeof(title),
                              "selectStrip '%s' %s threads=%d",
                              text.c_str(),
                              keyName(sort.key),
                              options.threads);
                measureOffOn(title, options, [&](CancelTicket cancel) {
                    if (selectStrip(ranking, request(&parsed.query, options.threads, sort, cancel)).empty()) std::abort();
                });
            }
        }
    }
    std::printf("\n");

    if (options.runsExplicit("meta")) {
        struct MetaCase {
            const char *label = nullptr;
            FileQuery query;
        };
        auto makeCase =
            [](const char *label, std::string_view text, TypeFilter tf, std::optional<ModifiedTimeRange> mtime = std::nullopt) {
            FileQuery q = parseFileQuery(text).query;
            q.typeFilter = tf;
            q.modifiedTime = mtime;
            return MetaCase{label, std::move(q)};
        };
        const ModifiedTimeRange tenPercent{21'000'000, 21'900'000};
        const std::vector<MetaCase> cases{
            makeCase("category:document", "", TypeFilter::byCategory(FileCategory::Document)),
            makeCase("type:iso", "", TypeFilter::byType(FileType::ExtIso)),
            makeCase("mtime:10%", "", TypeFilter::none(), tenPercent),
            makeCase("category:source + mtime:10%", "", TypeFilter::byCategory(FileCategory::Source), tenPercent),
            makeCase("node_modules + category:source", "node_modules", TypeFilter::byCategory(FileCategory::Source)),
            makeCase("a + mtime:10%", "a", TypeFilter::none(), tenPercent),
        };
        for (const MetaCase &mc : cases) {
            for (const int threads : {1, options.threads}) {
                size_t rows = 0;
                MatchRanking ranking;
                char title[128];
                std::snprintf(title, sizeof(title), "meta '%s' threads=%d", mc.label, threads);
                measureOffOn(title, options, [&](CancelTicket cancel) {
                    QueryResult result = runFileQuery(request(&mc.query, threads, {SortKey::None, false}, cancel));
                    rows = result.rows.size();
                    ranking = std::move(result.ranking);
                });
                std::printf("  rows %zu\n", rows);
                if (options.rank) std::printf("  name hits %zu\n", ranking.nameHits.size());
            }
        }
        std::printf("\n");
    }

    // Sorts over every file (the empty query), the worst case.
    std::vector<uint32_t> all(index->fileCount());
    for (uint32_t i = 0; i < all.size(); ++i)
        all[i] = i;
    std::vector<uint32_t> shuffled = all;
    std::shuffle(shuffled.begin(), shuffled.end(), std::mt19937_64(7));
    for (const SortKey key : options.runs("sort") ? options.sortKeys : std::vector<SortKey>{}) {
        for (const bool descending : {true, false}) {
            for (const int threads : {1, options.threads}) {
                char title[128];
                std::snprintf(title,
                              sizeof(title),
                              "sortFileRows %s %s threads=%d (%zu rows, preorder input)",
                              keyName(key),
                              descending ? "desc" : "asc",
                              threads,
                              all.size());
                std::vector<uint32_t> rows;
                measureOffOn(title, options, [&](CancelTicket cancel) {
                    rows = all;
                    const SortResult result = sortFileRows(rows, request(nullptr, threads, {key, descending}, cancel));
                    if (result.cancelled) std::abort();
                });
            }
            if (!options.stdSort) continue;
            std::vector<double> base;
            for (int rep = 0; rep < std::max(1, options.reps / 2); ++rep)
                base.push_back(baselineSort(tree, *index, all, key, descending));
            printStats("std::sort", statsOf(base));
        }
    }
    if (options.runs("sort")) {
        std::vector<uint32_t> rows;
        if (options.sorts(SortKey::Size))
            measureOffOn("sortFileRows size desc threads=1 (shuffled input)", options, [&](CancelTicket cancel) {
                rows = shuffled;
                sortFileRows(rows, request(nullptr, 1, {SortKey::Size, true}, cancel));
            });
        if (options.sorts(SortKey::Name))
            measureOffOn("sortFileRows name asc threads=N (shuffled input)", options, [&](CancelTicket cancel) {
                rows = shuffled;
                sortFileRows(rows, request(nullptr, options.threads, {SortKey::Name, false}, cancel));
            });
    }
    if (options.runs("sort") && options.sorts(SortKey::Folder)) {
        // The window lists by Size first, so a click on Folder re-sorts rows that are out of preorder.
        std::vector<uint32_t> bySize = all;
        sortFileRows(bySize, request(nullptr, options.threads, {SortKey::Size, true}, {}));
        for (const int threads : {1, options.threads}) {
            char title[128];
            std::snprintf(title, sizeof(title), "sortFileRows folder asc threads=%d (size-sorted input)", threads);
            std::vector<uint32_t> rows;
            measureOffOn(title, options, [&](CancelTicket cancel) {
                rows = bySize;
                if (sortFileRows(rows, request(nullptr, threads, {SortKey::Folder, false}, cancel)).cancelled) std::abort();
            });
        }
        // Filter matches arrive in preorder with gaps of many directories.
        for (const std::string &text : options.queries.empty() ? std::vector<std::string>{"adq"} : options.queries) {
            const ParsedQuery parsed = parseFileQuery(text);
            const std::vector<uint32_t> matches =
                runFileQuery(request(&parsed.query, options.threads, {SortKey::None, false}, {})).rows;
            size_t folders = 0;
            for (size_t i = 0; i < matches.size(); ++i)
                folders += i == 0 || index->dirOfFile(matches[i]) != index->dirOfFile(matches[i - 1]);
            for (const int threads : {1, options.threads}) {
                char title[160];
                std::snprintf(title,
                              sizeof(title),
                              "sortFileRows folder asc threads=%d (matches of '%s': %zu rows = %.2f %% in %zu folders)",
                              threads,
                              text.c_str(),
                              matches.size(),
                              100.0 * double(matches.size()) / double(std::max<size_t>(all.size(), 1)),
                              folders);
                std::vector<uint32_t> rows;
                measureOffOn(title, options, [&](CancelTicket cancel) {
                    rows = matches;
                    if (sortFileRows(rows, request(nullptr, threads, {SortKey::Folder, false}, cancel)).cancelled) std::abort();
                });
            }
        }
    }
    std::printf("\n");

    if (options.runs("latency")) {
        const ParsedQuery zzzq = parseFileQuery("zzzq");
        struct Job {
            const char *label;
            int threads;
            const FileQuery *query;
            SortSpec sort;
            bool sortOnly;
        };
        const std::vector<Job> jobs{
            {"filter 'zzzq'", 1, &zzzq.query, {SortKey::None, false}, false},
            {"filter 'zzzq'", options.threads, &zzzq.query, {SortKey::None, false}, false},
            {"sort size", 1, nullptr, {SortKey::Size, true}, true},
            {"sort size", options.threads, nullptr, {SortKey::Size, true}, true},
            {"sort name", 1, nullptr, {SortKey::Name, false}, true},
            {"sort name", options.threads, nullptr, {SortKey::Name, false}, true},
            {"query '' + sort name", options.threads, nullptr, {SortKey::Name, false}, false},
        };
        for (const Job &job : jobs) {
            std::vector<uint32_t> rows;
            auto run = [&](CancelTicket cancel) {
                if (job.sortOnly) return sortFileRows(rows, request(nullptr, job.threads, job.sort, cancel)).cancelled;
                return runFileQuery(request(job.query, job.threads, job.sort, cancel)).cancelled;
            };
            rows = all;
            start = Clock::now();
            run(CancelTicket{});
            const double fullMs = msSince(start);
            std::vector<double> latencies;
            const int samples = 9;
            for (int s = 0; s < samples; ++s) {
                // Bump at 10 % .. 90 % of a full run. Samples where the job finished first are dropped.
                const auto delay = std::chrono::microseconds(static_cast<int64_t>(fullMs * 1000.0 * (s + 1) / (samples + 1)));
                rows = all;
                bool cancelled = false;
                const double latency = cancelLatency(delay, run, cancelled);
                if (cancelled) latencies.push_back(latency);
            }
            if (latencies.empty()) {
                std::printf("cancel latency %s threads=%d: no sample cancelled\n", job.label, job.threads);
                continue;
            }
            const Stats s = statsOf(latencies);
            const int cancelledCount = static_cast<int>(latencies.size());
            std::printf("cancel latency %s threads=%d (full run %.1f ms): median %.3f  min %.3f  max %.3f ms, cancelled %d/%d\n",
                        job.label,
                        job.threads,
                        fullMs,
                        s.median,
                        s.min,
                        s.max,
                        cancelledCount,
                        samples);
        }
    }

    if (options.runs("latency")) {
        // A request whose ticket fired before the call: time from call to return.
        const std::atomic<uint64_t> bumped{1};
        const CancelTicket stale{&bumped, 0};
        auto staleMs = [&](const char *label, auto &&fn) {
            std::vector<double> samples;
            for (int rep = 0; rep < 9; ++rep) {
                const auto t0 = Clock::now();
                if (!fn()) std::abort();
                samples.push_back(msSince(t0));
            }
            const Stats s = statsOf(samples);
            std::printf("stale start %s: median %.4f  max %.4f ms\n", label, s.median, s.max);
        };
        staleMs("FileIndex::build", [&] { return FileIndex::build(tree.entries, tree.names, tree.root, 1, stale) == nullptr; });
        staleMs("query '' + sort name threads=N",
                [&] { return runFileQuery(request(nullptr, options.threads, {SortKey::Name, false}, stale)).cancelled; });
        std::vector<uint32_t> rows = all;
        staleMs("sortFileRows name threads=N",
                [&] { return sortFileRows(rows, request(nullptr, options.threads, {SortKey::Name, false}, stale)).cancelled; });

        // Edge shapes, timed as above with the ticket bumped at 10 % .. 90 % of a full run.
        auto latencyOf = [](const char *label, auto &&run) {
            const auto t0 = Clock::now();
            run(CancelTicket{});
            const double fullMs = msSince(t0);
            std::vector<double> latencies;
            const int samples = 9;
            for (int s = 0; s < samples; ++s) {
                const auto delay = std::chrono::microseconds(static_cast<int64_t>(fullMs * 1000.0 * (s + 1) / (samples + 1)));
                bool cancelled = false;
                const double latency = cancelLatency(delay, run, cancelled);
                if (cancelled) latencies.push_back(latency);
            }
            if (latencies.empty()) {
                std::printf("cancel latency %s: no sample cancelled\n", label);
                return;
            }
            const Stats st = statsOf(latencies);
            std::printf("cancel latency %s (full run %.1f ms): median %.3f  min %.3f  max %.3f ms, cancelled %zu/%d\n",
                        label,
                        fullMs,
                        st.median,
                        st.min,
                        st.max,
                        latencies.size(),
                        samples);
        };
        latencyOf("FileIndex::build (main tree)", [&](CancelTicket cancel) {
            return FileIndex::build(tree.entries, tree.names, tree.root, 1, cancel) == nullptr;
        });
        {
            auto chain = std::make_unique<Synthetic>();
            generateShape(*chain, 1'000'000, 0);
            latencyOf("FileIndex::build (chain of 1 M directories)", [&](CancelTicket cancel) {
                return FileIndex::build(chain->entries, chain->names, chain->root, 1, cancel) == nullptr;
            });
        }
        {
            // The folder rank pass sorts the names of all 1 M siblings at once.
            auto wide = std::make_unique<Synthetic>();
            generateShape(*wide, 0, 0, 1'000'000);
            latencyOf("FileIndex::build (one directory with 1 M subdirectories)", [&](CancelTicket cancel) {
                return FileIndex::build(wide->entries, wide->names, wide->root, 1, cancel) == nullptr;
            });
        }
        {
            auto flat = std::make_unique<Synthetic>();
            generateShape(*flat, 0, 5'000'000);
            const auto flatIndex = FileIndex::build(flat->entries, flat->names, flat->root, 1);
            const ParsedQuery dat = parseFileQuery(".dat"); // matches every file
            for (const int threads : {1, options.threads}) {
                char label[96];
                std::snprintf(label, sizeof(label), "filter '.dat' (one directory, 5 M matches) threads=%d", threads);
                latencyOf(label, [&](CancelTicket cancel) {
                    QueryRequest r;
                    r.index = flatIndex.get();
                    r.entries = &flat->entries;
                    r.names = &flat->names;
                    r.query = &dat.query;
                    r.sort = {SortKey::None, false};
                    r.threadCount = threads;
                    r.cancel = cancel;
                    return runFileQuery(r).cancelled;
                });
            }
        }
    }

    std::printf("\nVmHWM: %ld kB\n", vmHwmKb());
    return 0;
}
