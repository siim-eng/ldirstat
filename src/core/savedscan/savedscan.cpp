#include "savedscan.h"

#include "fileparallel.h"
#include "gzip.h"
#include "jsonreader.h"
#include "jsonwriter.h"
#include "treebuilder.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace ldirstat {
namespace {

using Kind = SavedScanError::Kind;

// More workers save faster, but each one needs about 4 MiB.
constexpr int kMaxWorkers = 8;

// A worker that has this much compressed data waits for its turn, even in the middle of a range.
constexpr size_t kMaxPendingBytes = size_t{1} << 20;

// Call it in a catch block.
SavedScanError currentExceptionError() {
    try {
        throw;
    } catch (const std::bad_alloc &) {
        return {Kind::Io, ENOMEM};
    } catch (const std::system_error &error) { // a thread could not be started
        return {Kind::Io, error.code().value()};
    } catch (const std::exception &) {
        return {Kind::Io, EIO};
    }
}

// Writes the ranges to the file in order and keeps the first error. Shared by the workers.
class OrderedOutput {
public:
    OrderedOutput(int fd, const std::stop_token &stop, std::atomic<uint64_t> &entriesWritten, std::atomic<uint64_t> &bytesWritten)
        : fd_(fd),
          stop_(stop),
          entriesWritten_(entriesWritten),
          bytesWritten_(bytesWritten) {}

    // Waits until all earlier ranges are finished, then writes. Can be called several times for a range.
    bool write(size_t range, std::span<const unsigned char> data, uint64_t entryCount) {
        {
            std::unique_lock lock(mutex_);
            turn_.wait(lock, stop_, [&] { return failed_.load() || currentRange_ == range; });
        }
        // Only the worker with the current range gets past this check.
        if (!running()) return false;
        while (!data.empty()) {
            const ssize_t count = ::write(fd_, data.data(), data.size());
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                fail({Kind::Io, count < 0 ? errno : EIO});
                return false;
            }
            bytesWritten_.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
            data = data.subspan(static_cast<size_t>(count));
        }
        entriesWritten_.fetch_add(entryCount, std::memory_order_relaxed);
        return true;
    }

    // Call it after a successful write() of the last data in the current range.
    void finishRange() {
        std::lock_guard lock(mutex_);
        ++currentRange_;
        turn_.notify_all();
    }

    void fail(SavedScanError error) {
        std::lock_guard lock(mutex_);
        if (failed_.load()) return;
        error_ = error;
        failed_.store(true);
        turn_.notify_all();
    }

    // False after an error or a stop request.
    bool running() {
        if (stop_.stop_requested()) fail({Kind::Cancelled});
        return !failed_.load();
    }

    // Call it after the workers have joined.
    SavedScanError error() const { return error_; }

private:
    int fd_;
    std::stop_token stop_;
    std::atomic<uint64_t> &entriesWritten_;
    std::atomic<uint64_t> &bytesWritten_;

    std::mutex mutex_;
    std::condition_variable_any turn_;
    size_t currentRange_ = 0;
    SavedScanError error_;
    std::atomic<bool> failed_{false}; // written under mutex_
};

SavedScanError syncToDisk(int fd) {
    int result = 0;
    do {
        result = ::fsync(fd);
    } while (result < 0 && errno == EINTR);
    if (result == 0) return {};
    const int error = errno;
    // A pipe or a special file can't be synced. For a regular file, every error means that data can be lost.
    struct stat st{};
    const bool unsupported = error == EINVAL || error == EROFS || error == ENOTSUP;
    if (unsupported && ::fstat(fd, &st) == 0 && !S_ISREG(st.st_mode)) return {};
    return {Kind::Io, error};
}

// Passes text from the thread that reads the file to the one that parses it.
class TextQueue {
public:
    static constexpr size_t kChunkSize = size_t{256} << 10;

    struct Slot {
        std::unique_ptr<char[]> buffer =
            std::make_unique_for_overwrite<char[]>(detail::TextChunk::kHeadroom + kChunkSize + detail::TextChunk::kTailroom);
        size_t size = 0;
        SavedScanError error;

        char *text() const { return buffer.get() + detail::TextChunk::kHeadroom; }
    };

    // The slot to fill next. nullptr after a stop request.
    Slot *waitForSpace(const std::stop_token &stop) {
        return wait(stop, written_, [&] { return written_ - released_ < slots_.size(); });
    }
    void write() { advance(written_); }

    // The slot to read next. nullptr after a stop request.
    Slot *waitForText(const std::stop_token &stop) {
        return wait(stop, released_, [&] { return released_ < written_; });
    }
    void release() { advance(released_); }

private:
    template<class Ready> Slot *wait(const std::stop_token &stop, const size_t &position, const Ready &ready) {
        std::unique_lock lock(mutex_);
        if (!changed_.wait(lock, stop, ready) || stop.stop_requested()) return nullptr;
        return &slots_[position % slots_.size()];
    }
    void advance(size_t &position) {
        std::lock_guard lock(mutex_);
        ++position;
        changed_.notify_all();
    }

    std::array<Slot, 4> slots_;
    std::mutex mutex_;
    std::condition_variable_any changed_;
    size_t written_ = 0; // slots filled since the start
    size_t released_ = 0;
};

// Three quarters of the memory that is free now, so that a hostile file can't make the system swap or kill the program.
uint64_t loadMemoryLimit() {
    uint64_t available = static_cast<uint64_t>(::sysconf(_SC_PHYS_PAGES)) * static_cast<uint64_t>(::sysconf(_SC_PAGESIZE));
    std::ifstream file("/proc/meminfo");
    for (std::string key; file >> key;) {
        uint64_t kib = 0;
        if (key == "MemAvailable:" && file >> kib) {
            available = kib * 1024;
            break;
        }
    }
    return available / 4 * 3;
}

} // namespace

SavedScanError saveScan(int fd,
                        const DirEntryStore &entries,
                        const NameStore &names,
                        EntryRef root,
                        std::span<const std::pair<EntryRef, uint64_t>> devices,
                        const SavedScanInfo &info,
                        int workers,
                        const std::stop_token &stop,
                        std::atomic<uint64_t> &entriesWritten,
                        std::atomic<uint64_t> &bytesWritten) {
    assert(root.valid());
    if (stop.stop_requested()) return {Kind::Cancelled};
    try {
        OrderedOutput output(fd, stop, entriesWritten, bytesWritten);
        const std::vector<EntryRef> ranges = detail::splitTree(entries, root, stop);
        std::atomic<size_t> nextRange{0};

        const auto work = [&](uint32_t) {
            // Another worker can be waiting for this one's range, so every way out reports an error.
            try {
                detail::GzipCompressor gzip;
                std::vector<unsigned char> pending;
                uint64_t pendingEntries = 0;
                size_t range = 0;
                const auto writePending = [&] {
                    if (!output.write(range, pending, pendingEntries)) return false;
                    pending.clear();
                    pendingEntries = 0;
                    return true;
                };
                detail::JsonWriter
                    json(entries, names, root, devices, info, stop, [&](std::string_view text, uint64_t entryCount) {
                    if (!output.running()) return false;
                    gzip.appendMember(text, pending);
                    pendingEntries += entryCount;
                    return pending.size() < kMaxPendingBytes || writePending();
                });

                while (output.running()) {
                    range = nextRange.fetch_add(1, std::memory_order_relaxed);
                    if (range >= ranges.size()) return;
                    const auto result = json.writeRange(ranges[range], range + 1 < ranges.size() ? ranges[range + 1] : kNoEntry);
                    if (result == detail::JsonWriter::Result::InvalidEntry) output.fail({Kind::Damaged});
                    if (result != detail::JsonWriter::Result::Ok || !writePending()) return;
                    output.finishRange();
                }
            } catch (...) {
                output.fail(currentExceptionError());
            }
        };
        detail::runWorkers(
            static_cast<uint32_t>(std::min(static_cast<size_t>(std::clamp(workers, 1, kMaxWorkers)), ranges.size())),
            work);

        if (output.error().kind != Kind::None) return output.error();
    } catch (...) {
        return currentExceptionError();
    }
    // A stop request can also arrive after the last write, or during the sync, which can take seconds.
    if (stop.stop_requested()) return {Kind::Cancelled};
    const SavedScanError error = syncToDisk(fd);
    if (error.kind == Kind::None && stop.stop_requested()) return {Kind::Cancelled};
    return error;
}

SavedScanError loadScan(int fd, LoadedScan &out, int workers, const std::stop_token &stop, LoadProgress &progress) {
    if (stop.stop_requested()) return {Kind::Cancelled};
    try {
        detail::TreeBuilder tree(out, loadMemoryLimit(), progress);
        detail::GzipReader file(fd, progress.bytesRead);
        TextQueue queue;
        // Every way out of this function stops and joins the thread.
        const std::jthread fileReader([&](const std::stop_token &done) {
            while (TextQueue::Slot *slot = queue.waitForSpace(done)) {
                slot->error = file.read(slot->text(), TextQueue::kChunkSize, slot->size);
                const bool last = slot->size == 0;
                queue.write();
                if (last) return;
            }
        });

        bool hasChunk = false;
        detail::JsonReader json([&](detail::TextChunk &chunk) -> SavedScanError {
            if (std::exchange(hasChunk, true)) queue.release();
            const TextQueue::Slot *slot = queue.waitForText(stop);
            if (slot == nullptr) return {Kind::Cancelled};
            chunk = {slot->text(), slot->size};
            return slot->error;
        }, tree);
        SavedScanError error = json.read();
        if (error.kind == Kind::None) error.kind = tree.finish(workers, stop);
        if (error.kind != Kind::None) return error;

        out.info = json.info();
        out.info.hasForeignEstimates = tree.hasEstimatedLinks() || (!json.hasExtensions() && !tree.hasDirectorySizes());
        return {};
    } catch (...) {
        const SavedScanError error = currentExceptionError();
        return error.systemError == ENOMEM ? SavedScanError{Kind::TooLarge} : error;
    }
}

} // namespace ldirstat
