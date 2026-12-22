#include "duplicatefinder.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <memory>
#include <mutex>
#include <numeric>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>

#include "fileparallel.h"

namespace ldirstat {
namespace {

using detail::CheckedFile;
using detail::CompareStatus;
using detail::kReadSize;
using detail::ReadStatus;

// Paths in one directory are adjacent in tree order, so its prefix is built once.
class PathWriter {
public:
    PathWriter(const DirEntryStore &entries, const NameStore &names, std::vector<char> &out)
        : entries_(entries),
          names_(names),
          out_(out) {}

    uint64_t append(EntryRef ref) {
        const DirEntry &entry = entries_[ref];
        if (entry.parent != parent_) {
            parent_ = entry.parent;
            buildPrefix();
        }
        const uint64_t offset = out_.size();
        out_.insert(out_.end(), prefix_.begin(), prefix_.end());
        const std::string_view name = names_.getUnlocked(entry.name);
        out_.insert(out_.end(), name.begin(), name.end());
        out_.push_back('\0');
        return offset;
    }

private:
    void buildPrefix() {
        chain_.clear();
        for (EntryRef dir = parent_; dir.valid(); dir = entries_[dir].parent)
            chain_.push_back(dir);
        prefix_.clear();
        // The root's name is its full path, which can already end with a slash.
        for (size_t i = chain_.size(); i-- > 0;) {
            const std::string_view name = names_.getUnlocked(entries_[chain_[i]].name);
            prefix_.insert(prefix_.end(), name.begin(), name.end());
            if (prefix_.empty() || prefix_.back() != '/') prefix_.push_back('/');
        }
    }

    const DirEntryStore &entries_;
    const NameStore &names_;
    std::vector<char> &out_;
    EntryRef parent_;
    std::vector<EntryRef> chain_;
    std::vector<char> prefix_;
};

// A Trash folder of the freedesktop.org specification, or `.Trash` on a drive used with macOS.
bool isTrash(const DirEntryStore &entries, const NameStore &names, EntryRef dir) {
    const std::string_view name = names.getUnlocked(entries[dir].name);
    if (name == ".Trash") return true;
    if (constexpr std::string_view prefix = ".Trash-"; name.starts_with(prefix)) {
        const std::string_view user = name.substr(prefix.size());
        return !user.empty() && user.find_first_not_of("0123456789") == std::string_view::npos;
    }
    // The home Trash has no dot and moves with XDG_DATA_HOME, so recognize it by its `files` folder.
    if (name != "Trash") return false;
    for (EntryRef child = entries[dir].firstChild; child.valid(); child = entries[child].nextSibling)
        if (entries[child].isDir() && names.getUnlocked(entries[child].name) == "files") return true;
    return false;
}

class ProgressReporter {
public:
    ProgressReporter(const DedupProgressFn &callback, std::chrono::nanoseconds interval)
        : callback_(callback),
          interval_(interval.count()) {}

    // Call only while no worker is running.
    void beginStage(DedupStage stage, uint64_t filesTotal, uint64_t bytesTotal = 0) {
        std::lock_guard lock(mutex_);
        stage_ = stage;
        filesTotal_ = filesTotal;
        bytesTotal_ = bytesTotal;
        filesDone_.store(0, std::memory_order_relaxed);
        bytesDone_.store(0, std::memory_order_relaxed);
        report();
    }

    void addFiles(uint64_t count) { add(filesDone_, count); }
    void addBytes(uint64_t count) { add(bytesDone_, count); }
    void addSkipped(uint64_t count) { filesSkipped_.fetch_add(count, std::memory_order_relaxed); }
    uint64_t filesSkipped() const { return filesSkipped_.load(std::memory_order_relaxed); }

private:
    static int64_t now() { return std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count(); }

    bool due() const { return now() - lastReport_.load(std::memory_order_relaxed) >= interval_; }

    void add(std::atomic<uint64_t> &counter, uint64_t count) {
        counter.fetch_add(count, std::memory_order_relaxed);
        if (!callback_ || !due()) return;
        const std::unique_lock lock(mutex_, std::try_to_lock);
        if (lock.owns_lock() && due()) report();
    }

    // Requires mutex_.
    void report() {
        if (!callback_) return;
        lastReport_.store(now(), std::memory_order_relaxed);
        callback_({.stage = stage_,
                   .filesDone = filesDone_.load(std::memory_order_relaxed),
                   .filesTotal = filesTotal_,
                   .bytesDone = bytesDone_.load(std::memory_order_relaxed),
                   .bytesTotal = bytesTotal_});
    }

    const DedupProgressFn &callback_;
    const int64_t interval_;
    std::mutex mutex_;
    DedupStage stage_ = DedupStage::Identify;
    uint64_t filesTotal_ = 0;
    uint64_t bytesTotal_ = 0;
    std::atomic<uint64_t> filesDone_{0};
    std::atomic<uint64_t> bytesDone_{0};
    std::atomic<uint64_t> filesSkipped_{0};
    std::atomic<int64_t> lastReport_{0};
};

struct PathInfo {
    FileIdentity identity;
    uint64_t allocatedBytes = 0;
    uint32_t linkCount = 0;
    bool usable = false;
};

// One inode with all its known paths.
struct Copy {
    uint32_t firstPath = 0; // index into Finder::pathOrder_
    uint32_t pathCount = 0;
    FileHash hash;
    bool usable = false;
};

using CopyList = std::vector<uint32_t>; // indices into Finder::copies_

// Copies that may be equal, with the bytes that deleting the redundant ones could free.
struct Group {
    CopyList copies; // tree order
    uint64_t size = 0;
    uint64_t reclaimable = 0;
};

class Finder {
public:
    Finder(DedupCandidates candidates,
           const DedupOptions &options,
           const DedupProgressFn &onProgress,
           CancelTicket cancel,
           const detail::DedupTestHooks &hooks)
        : candidates_(std::move(candidates)),
          verify_(options.verifyBytes),
          workers_(static_cast<uint32_t>(std::max(options.workers, 1))),
          cancel_(cancel),
          hooks_(hooks),
          progress_(onProgress, hooks.progressInterval) {}

    DedupResult run() {
        const bool complete = candidates_.complete && identify() && sample() && hash();
        if (complete) progress_.beginStage(DedupStage::Done, 0);
        return makeResult(complete);
    }

private:
    struct Buffers {
        explicit Buffers(bool two)
            : bytes(std::make_unique_for_overwrite<std::byte[]>(two ? 2 * kReadSize : kReadSize)) {}

        std::span<std::byte> first() const { return {bytes.get(), kReadSize}; }
        std::span<std::byte> second() const { return {bytes.get() + kReadSize, kReadSize}; } // only with `two`

        std::unique_ptr<std::byte[]> bytes;
    };

    std::span<const uint32_t> pathsOf(const Copy &copy) const { return {pathOrder_.data() + copy.firstPath, copy.pathCount}; }
    const PathInfo &infoOf(const Copy &copy) const { return pathInfos_[pathOrder_[copy.firstPath]]; }
    // Its first path in tree order identifies a copy in every ordering shown to the user.
    uint32_t treeOrder(uint32_t copy) const { return pathOrder_[copies_[copy].firstPath]; }

    void skip(Copy &copy) {
        copy.usable = false;
        progress_.addSkipped(copy.pathCount);
    }

    bool open(const Copy &copy, CheckedFile &file) const {
        return std::ranges::any_of(pathsOf(copy), [&](uint32_t path) {
            return file.open(candidates_.paths.data() + candidates_.files[path].pathOffset, pathInfos_[path].identity);
        });
    }

    FileHash mapped(FileHash hash) const { return hooks_.mapHash ? hooks_.mapHash(hash) : hash; }

    uint64_t reclaimableBytes(const CopyList &copies) const {
        uint64_t total = 0;
        uint64_t smallest = UINT64_MAX;
        bool allInside = true;
        for (const uint32_t copy : copies) {
            const PathInfo &info = infoOf(copies_[copy]);
            if (info.linkCount > copies_[copy].pathCount) {
                allInside = false;
                continue;
            }
            total += info.allocatedBytes;
            smallest = std::min(smallest, info.allocatedBytes);
        }
        return allInside && !copies.empty() ? total - smallest : total;
    }

    Group makeGroup(CopyList copies) const {
        std::ranges::sort(copies, {}, [this](uint32_t copy) { return treeOrder(copy); });
        const uint64_t size = infoOf(copies_[copies.front()]).identity.size;
        const uint64_t reclaimable = reclaimableBytes(copies);
        return {std::move(copies), size, reclaimable};
    }

    void sortGroups(std::vector<Group> &groups) const {
        std::ranges::sort(groups, [this](const Group &a, const Group &b) {
            return std::tuple(b.reclaimable, b.size, treeOrder(a.copies.front()))
                   < std::tuple(a.reclaimable, a.size, treeOrder(b.copies.front()));
        });
    }

    // Splits the usable copies by key and passes on each class of two or more. A fully sparse file has
    // no blocks, so a class of only such files has nothing to free.
    template<class Key, class Emit> void regroup(const CopyList &copies, const Key &key, const Emit &emit) const {
        CopyList sorted;
        std::ranges::copy_if(copies, std::back_inserter(sorted), [this](uint32_t copy) { return copies_[copy].usable; });
        std::ranges::sort(sorted, [&](uint32_t a, uint32_t b) {
            return std::tuple(key(copies_[a]), a) < std::tuple(key(copies_[b]), b);
        });
        for (auto begin = sorted.begin(); begin != sorted.end();) {
            const auto end = std::find_if(begin, sorted.end(), [&, first = key(copies_[*begin])](uint32_t copy) {
                return key(copies_[copy]) != first;
            });
            const auto hasBlocks = [this](uint32_t copy) {
                return infoOf(copies_[copy]).allocatedBytes > 0;
            };
            if (end - begin > 1 && std::any_of(begin, end, hasBlocks)) emit(CopyList(begin, end));
            begin = end;
        }
    }

    // Stage 2. Tree order looks up files in one directory together.
    bool identify() {
        const auto &files = candidates_.files;
        progress_.beginStage(DedupStage::Identify, files.size());
        pathInfos_.resize(files.size());
        const bool finished = detail::runTasks(workers_, files.size(), cancel_, [&](size_t index, uint32_t) {
            identifyPath(files[index], pathInfos_[index]);
            progress_.addFiles(1);
            return true;
        });
        if (!finished || cancel_.cancelled()) return false;
        mergeHardLinks();
        return !cancel_.cancelled();
    }

    void identifyPath(const DedupCandidates::File &file, PathInfo &info) {
        const char *path = candidates_.paths.data() + file.pathOffset;
        struct stat st{};
        int status = 0;
        do {
            status = ::fstatat(AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW);
        } while (status != 0 && errno == EINTR);
        if (status != 0 || !S_ISREG(st.st_mode) || static_cast<uint64_t>(st.st_size) != file.size) {
            progress_.addSkipped(1);
            return;
        }
        info.identity = fileIdentity(st);
        info.allocatedBytes = static_cast<uint64_t>(st.st_blocks) * 512;
        info.linkCount = static_cast<uint32_t>(st.st_nlink);
        info.usable = true;
    }

    void mergeHardLinks() {
        for (uint32_t path = 0; path < pathInfos_.size(); ++path)
            if (pathInfos_[path].usable) pathOrder_.push_back(path);
        const auto inode = [this](uint32_t path) {
            const FileIdentity &identity = pathInfos_[path].identity;
            return std::pair(identity.device, identity.inode);
        };
        std::ranges::sort(pathOrder_, {}, [&](uint32_t path) { return std::pair(inode(path), path); });

        for (uint32_t begin = 0; begin < pathOrder_.size();) {
            uint32_t end = begin + 1;
            bool stable = true;
            for (; end < pathOrder_.size() && inode(pathOrder_[end]) == inode(pathOrder_[begin]); ++end)
                stable &= pathInfos_[pathOrder_[end]].identity == pathInfos_[pathOrder_[begin]].identity;
            Copy &copy = copies_.emplace_back(Copy{.firstPath = begin, .pathCount = end - begin, .hash = {}, .usable = true});
            if (!stable) skip(copy); // modified between the lookups of two links
            begin = end;
        }
    }

    // Stage 3. copies_ is already in (device, inode) order, which helps HDDs.
    bool sample() {
        CopyList all(copies_.size());
        std::iota(all.begin(), all.end(), 0);
        CopyList work;
        const auto sizeOf = [this](const Copy &copy) {
            return infoOf(copy).identity.size;
        };
        regroup(all, sizeOf, [&](const CopyList &group) { work.insert(work.end(), group.begin(), group.end()); });
        std::ranges::sort(work);

        progress_.beginStage(DedupStage::Sample, work.size());
        const auto buffers = [](uint32_t) {
            return Buffers(false);
        };
        const bool finished = detail::runTasks(workers_, work.size(), cancel_, buffers, [&](size_t index, const Buffers &buffer) {
            return hashCopy(copies_[work[index]], buffer, detail::hashSample, [this](uint64_t count) {
                progress_.addBytes(count);
            });
        });
        if (!finished || cancel_.cancelled()) return false;

        regroup(work, [&](const Copy &copy) { return std::pair(sizeOf(copy), copy.hash); }, [this](CopyList group) {
            groups_.push_back(makeGroup(std::move(group)));
        });
        sortGroups(groups_);
        return true;
    }

    // Returns false only for cancellation.
    template<class HashFn>
    bool hashCopy(Copy &copy, const Buffers &buffers, const HashFn &hashFile, const detail::ReadCallback &onRead) {
        CheckedFile file;
        FileHash hash;
        const ReadStatus status =
            open(copy, file) ? hashFile(file, buffers.first(), cancel_, onRead, hash) : ReadStatus::Unusable;
        if (status == ReadStatus::Cancelled) return false;
        if (status == ReadStatus::Ok)
            copy.hash = mapped(hash);
        else
            skip(copy);
        progress_.addFiles(1);
        return true;
    }

    // Stages 4 and 5. Groups with the most to free come first, and each one is finished by the worker
    // that hashes its last copy. An early cancel therefore still leaves useful results.
    bool hash() {
        struct Task {
            uint32_t group = 0;
            uint32_t copy = 0; // kGroupOnly: sampled whole, only verify
        };
        constexpr uint32_t kGroupOnly = UINT32_MAX;

        finished_.resize(groups_.size());
        std::vector<std::atomic<uint32_t>> pendingHashes(groups_.size());
        std::vector<Task> tasks;
        uint64_t filesTotal = 0;
        uint64_t bytesTotal = 0;
        for (uint32_t index = 0; index < groups_.size(); ++index) {
            const Group &group = groups_[index];
            const bool sampledWhole = group.size <= detail::kWholeSampleLimit;
            if (sampledWhole && !verify_) {
                finished_[index].push_back(group.copies);
                continue;
            }
            filesTotal += group.copies.size();
            if (verify_) bytesTotal += verifyBudget(group);
            if (sampledWhole) {
                pendingHashes[index].store(1, std::memory_order_relaxed);
                tasks.push_back({index, kGroupOnly});
                continue;
            }
            bytesTotal += group.size * group.copies.size();
            pendingHashes[index].store(static_cast<uint32_t>(group.copies.size()), std::memory_order_relaxed);
            for (const uint32_t copy : group.copies)
                tasks.push_back({index, copy});
        }

        progress_.beginStage(DedupStage::Hash, filesTotal, bytesTotal);
        const auto buffers = [this](uint32_t) {
            return Buffers(verify_);
        };
        return detail::runTasks(workers_, tasks.size(), cancel_, buffers, [&](size_t index, const Buffers &buffer) {
            const Task &task = tasks[index];
            const Group &group = groups_[task.group];
            if (task.copy == kGroupOnly) {
                progress_.addFiles(group.copies.size());
            } else {
                uint64_t unread = group.size;
                const auto onRead = [&](uint64_t count) {
                    unread -= count;
                    progress_.addBytes(count);
                };
                if (!hashCopy(copies_[task.copy], buffer, detail::hashWhole, onRead)) return false;
                if (unread > 0) progress_.addBytes(unread);
            }
            // Acquire the hashes that the group's other workers wrote.
            if (pendingHashes[task.group].fetch_sub(1, std::memory_order_acq_rel) != 1) return true;
            return finishGroup(group, buffer, finished_[task.group]);
        });
    }

    static uint64_t verifyBudget(const Group &group) { return 2 * (group.copies.size() - 1) * group.size; }

    // Returns false when cancelled. `out` then holds only the classes that were already finished.
    bool finishGroup(const Group &group, const Buffers &buffers, std::vector<CopyList> &out) {
        std::vector<CopyList> classes;
        regroup(group.copies, [](const Copy &copy) { return copy.hash; }, [&](CopyList copies) {
            classes.push_back(std::move(copies));
        });
        if (!verify_) {
            out = std::move(classes);
            return true;
        }

        // Replacing a reference can take more reads than planned. Never report more than the total.
        uint64_t unread = verifyBudget(group);
        const auto onRead = [&](uint64_t count) {
            count = std::min(count, unread);
            unread -= count;
            progress_.addBytes(count);
        };
        for (CopyList &copies : classes)
            if (!verifyClass(std::move(copies), buffers, onRead, out)) return false;
        if (unread > 0) progress_.addBytes(unread);
        return true;
    }

    // Splits copies with equal hashes by content.
    bool verifyClass(CopyList pending, const Buffers &buffers, const detail::ReadCallback &onRead, std::vector<CopyList> &out) {
        while (pending.size() > 1) {
            CopyList same{pending.front()}; // same.front() is the reference
            CopyList rest;
            for (size_t next = 1; next < pending.size();) {
                if (same.empty()) {
                    // The reference failed before anything matched it, so compare all others again.
                    rest.insert(rest.end(), pending.begin() + static_cast<ptrdiff_t>(next), pending.end());
                    break;
                }
                const uint32_t copy = pending[next];
                switch (compare(copies_[same.front()], copies_[copy], buffers, onRead)) {
                case CompareStatus::Equal:
                    same.push_back(copy);
                    ++next;
                    break;
                case CompareStatus::Different:
                    rest.push_back(copy);
                    ++next;
                    break;
                case CompareStatus::FirstUnusable:
                    // The next matching copy has the same content and takes over as reference.
                    skip(copies_[same.front()]);
                    same.erase(same.begin());
                    break;
                case CompareStatus::SecondUnusable:
                    skip(copies_[copy]);
                    ++next;
                    break;
                case CompareStatus::Cancelled: return false;
                }
            }
            if (same.size() > 1) out.push_back(std::move(same));
            pending = std::move(rest);
        }
        return true;
    }

    CompareStatus compare(const Copy &a, const Copy &b, const Buffers &buffers, const detail::ReadCallback &onRead) const {
        CheckedFile first;
        CheckedFile second;
        if (!open(a, first)) return CompareStatus::FirstUnusable;
        if (!open(b, second)) return CompareStatus::SecondUnusable;
        return detail::compareFiles(first, second, buffers.first(), buffers.second(), cancel_, onRead);
    }

    DedupResult makeResult(bool complete) const {
        std::vector<Group> groups;
        for (const std::vector<CopyList> &classes : finished_)
            for (const CopyList &copies : classes)
                groups.push_back(makeGroup(copies));
        sortGroups(groups);

        DedupResult result;
        result.complete = complete;
        result.filesSkipped = progress_.filesSkipped();
        result.groups.reserve(groups.size());
        for (const Group &group : groups) {
            const auto firstFile = static_cast<uint32_t>(result.files.size());
            for (uint32_t number = 0; number < group.copies.size(); ++number) {
                for (const uint32_t path : pathsOf(copies_[group.copies[number]])) {
                    const PathInfo &info = pathInfos_[path];
                    result.files.push_back({.ref = candidates_.files[path].ref,
                                            .copy = number,
                                            .linkCount = info.linkCount,
                                            .allocatedBytes = info.allocatedBytes,
                                            .identity = info.identity});
                }
            }
            result.groups.push_back({.size = group.size,
                                     .reclaimableBytes = group.reclaimable,
                                     .firstFile = firstFile,
                                     .fileCount = static_cast<uint32_t>(result.files.size()) - firstFile,
                                     .copyCount = static_cast<uint32_t>(group.copies.size())});
        }
        return result;
    }

    const DedupCandidates candidates_;
    const bool verify_;
    const uint32_t workers_;
    const CancelTicket cancel_;
    const detail::DedupTestHooks &hooks_;
    ProgressReporter progress_;

    std::vector<PathInfo> pathInfos_; // parallel to candidates_.files
    std::vector<uint32_t> pathOrder_; // usable paths by (device, inode), then tree order
    std::vector<Copy> copies_;        // by (device, inode)
    std::vector<Group> groups_;       // equal size and sample
    // Parallel to groups_. Each entry is written only by the worker that finishes its group.
    std::vector<std::vector<CopyList>> finished_;
};

} // namespace

DedupCandidates collectDuplicateCandidates(const DirEntryStore &entries,
                                           const NameStore &names,
                                           EntryRef root,
                                           uint64_t minSize,
                                           CancelTicket cancel) {
    DedupCandidates result;
    CancelPoll poll(cancel);
    std::vector<EntryRef> dirs;
    if (root.valid()) dirs.push_back(root);
    while (!dirs.empty()) {
        const EntryRef dir = dirs.back();
        dirs.pop_back();
        const size_t firstChildDir = dirs.size();
        for (EntryRef child = entries[dir].firstChild; child.valid();) {
            if (poll.charge(1)) return {};
            const DirEntry &entry = entries[child];
            if (entry.isDir()) {
                // A trashed copy must never be the one that is kept.
                if (!isTrash(entries, names, child)) dirs.push_back(child);
            } else if (entry.isFile() && !entry.hasDirectProblem() && entry.apparentSize >= minSize && entry.apparentSize > 0) {
                result.files.push_back({.size = entry.apparentSize, .pathOffset = 0, .ref = child});
            }
            child = entry.nextSibling;
        }
        std::reverse(dirs.begin() + static_cast<ptrdiff_t>(firstChildDir), dirs.end());
    }

    // Keep each size that occurs more than once.
    std::vector<uint64_t> sizes;
    sizes.reserve(result.files.size());
    for (const DedupCandidates::File &file : result.files)
        sizes.push_back(file.size);
    std::ranges::sort(sizes);
    size_t repeated = 0;
    for (size_t i = 1; i < sizes.size(); ++i)
        if (sizes[i] == sizes[i - 1] && (repeated == 0 || sizes[repeated - 1] != sizes[i])) sizes[repeated++] = sizes[i];
    sizes.resize(repeated);

    PathWriter paths(entries, names, result.paths);
    size_t kept = 0;
    for (DedupCandidates::File file : result.files) {
        if (poll.charge(1)) return {};
        if (!std::ranges::binary_search(sizes, file.size)) continue;
        file.pathOffset = paths.append(file.ref);
        result.files[kept++] = file;
    }
    result.files.resize(kept);
    if (poll.cancelled()) return {};
    result.complete = true;
    return result;
}

DedupResult findDuplicates(DedupCandidates candidates,
                           const DedupOptions &options,
                           const DedupProgressFn &onProgress,
                           CancelTicket cancel) {
    return detail::findDuplicates(std::move(candidates), options, onProgress, cancel, {});
}

namespace detail {

DedupResult findDuplicates(DedupCandidates candidates,
                           const DedupOptions &options,
                           const DedupProgressFn &onProgress,
                           CancelTicket cancel,
                           const DedupTestHooks &hooks) {
    return Finder(std::move(candidates), options, onProgress, cancel, hooks).run();
}

} // namespace detail
} // namespace ldirstat
