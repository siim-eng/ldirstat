#include "filehash.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <unistd.h>

#define XXH_INLINE_ALL
#include "xxhash/xxhash.h"

namespace ldirstat {
namespace {

FileTime toFileTime(const struct timespec &time) {
    return {time.tv_sec, time.tv_nsec};
}

FileHash toFileHash(XXH128_hash_t hash) {
    return {hash.high64, hash.low64};
}

} // namespace

FileIdentity fileIdentity(const struct stat &st) {
    return {static_cast<uint64_t>(st.st_dev),
            static_cast<uint64_t>(st.st_ino),
            static_cast<uint64_t>(st.st_size),
            toFileTime(st.st_mtim),
            toFileTime(st.st_ctim)};
}

namespace detail {

CheckedFile::~CheckedFile() {
    if (fd_ >= 0) ::close(fd_);
}

bool CheckedFile::open(const char *path, const FileIdentity &expected) {
    assert(fd_ < 0);
    do {
        fd_ = ::open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    } while (fd_ < 0 && errno == EINTR);
    if (fd_ < 0) return false;

    // A write through a memory mapping changes the timestamps only if its page is clean. Write back dirty
    // pages first, so that any write after this point shows. Has no effect on tmpfs.
    ::sync_file_range(fd_, 0, 0, SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER);
    expected_ = expected;
    if (unchanged()) return true;
    ::close(fd_);
    fd_ = -1;
    return false;
}

bool CheckedFile::unchanged() const {
    struct stat st{};
    return ::fstat(fd_, &st) == 0 && S_ISREG(st.st_mode) && fileIdentity(st) == expected_;
}

bool CheckedFile::readAt(uint64_t offset, std::span<std::byte> buffer) const {
    while (!buffer.empty()) {
        const ssize_t count = ::pread(fd_, buffer.data(), buffer.size(), static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<uint64_t>(count);
        buffer = buffer.subspan(static_cast<size_t>(count));
    }
    return true;
}

ReadStatus hashSample(const CheckedFile &file,
                      std::span<std::byte> buffer,
                      CancelTicket cancel,
                      const ReadCallback &onRead,
                      FileHash &out) {
    const uint64_t size = file.size();
    size_t used = 0;
    const auto read = [&](uint64_t offset, size_t count) {
        if (cancel.cancelled()) return ReadStatus::Cancelled;
        if (!file.readAt(offset, buffer.subspan(used, count))) return ReadStatus::Unusable;
        used += count;
        onRead(count);
        return ReadStatus::Ok;
    };

    if (size <= kWholeSampleLimit) {
        if (const ReadStatus status = read(0, static_cast<size_t>(size)); status != ReadStatus::Ok) return status;
    } else {
        for (const uint64_t offset : std::array<uint64_t, 3>{0, (size - kSampleBlock) / 2, size - kSampleBlock})
            if (const ReadStatus status = read(offset, kSampleBlock); status != ReadStatus::Ok) return status;
    }
    if (!file.unchanged()) return ReadStatus::Unusable;
    out = toFileHash(XXH3_128bits(buffer.data(), used));
    return ReadStatus::Ok;
}

ReadStatus hashWhole(const CheckedFile &file,
                     std::span<std::byte> buffer,
                     CancelTicket cancel,
                     const ReadCallback &onRead,
                     FileHash &out) {
    XXH3_state_t state;
    XXH3_INITSTATE(&state);
    XXH3_128bits_reset(&state);
    for (uint64_t offset = 0; offset < file.size();) {
        if (cancel.cancelled()) return ReadStatus::Cancelled;
        const auto block = buffer.first(static_cast<size_t>(std::min<uint64_t>(kReadSize, file.size() - offset)));
        if (!file.readAt(offset, block)) return ReadStatus::Unusable;
        XXH3_128bits_update(&state, block.data(), block.size());
        offset += block.size();
        onRead(block.size());
    }
    if (!file.unchanged()) return ReadStatus::Unusable;
    out = toFileHash(XXH3_128bits_digest(&state));
    return ReadStatus::Ok;
}

CompareStatus compareFiles(const CheckedFile &first,
                           const CheckedFile &second,
                           std::span<std::byte> firstBuffer,
                           std::span<std::byte> secondBuffer,
                           CancelTicket cancel,
                           const ReadCallback &onRead) {
    assert(first.size() == second.size());
    bool equal = true;
    for (uint64_t offset = 0; equal && offset < first.size();) {
        const auto count = static_cast<size_t>(std::min<uint64_t>(kReadSize, first.size() - offset));
        if (cancel.cancelled()) return CompareStatus::Cancelled;
        if (!first.readAt(offset, firstBuffer.first(count))) return CompareStatus::FirstUnusable;
        onRead(count);
        // The owner can change the atomic ticket during the first read.
        // cppcheck-suppress knownConditionTrueFalse
        if (cancel.cancelled()) return CompareStatus::Cancelled;
        if (!second.readAt(offset, secondBuffer.first(count))) return CompareStatus::SecondUnusable;
        onRead(count);
        equal = std::memcmp(firstBuffer.data(), secondBuffer.data(), count) == 0;
        offset += count;
    }
    // A difference also proves nothing if either file changed while it was read.
    if (!first.unchanged()) return CompareStatus::FirstUnusable;
    if (!second.unchanged()) return CompareStatus::SecondUnusable;
    return equal ? CompareStatus::Equal : CompareStatus::Different;
}

} // namespace detail
} // namespace ldirstat
