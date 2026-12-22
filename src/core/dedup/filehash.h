#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>

#include <sys/stat.h>

#include "cancelticket.h"

namespace ldirstat {

// A full timestamp. One 64-bit nanosecond count covers only the years 1677 to 2262, and broken file
// dates are often outside that range.
struct FileTime {
    int64_t seconds = 0;
    int64_t nanoseconds = 0; // within the second

    auto operator<=>(const FileTime &) const = default;
};

// Tells whether a path still leads to the same, unmodified file. Adding, renaming or removing a hard
// link also changes ctime, so it counts as a modification.
struct FileIdentity {
    uint64_t device = 0;
    uint64_t inode = 0;
    uint64_t size = 0;
    FileTime mtime;
    FileTime ctime;

    bool operator==(const FileIdentity &) const = default;
};

FileIdentity fileIdentity(const struct stat &st);

// XXH3-128. Not cryptographic: a crafted file can collide on purpose.
struct FileHash {
    uint64_t high = 0;
    uint64_t low = 0;

    auto operator<=>(const FileHash &) const = default;
};

namespace detail {

inline constexpr size_t kReadSize = size_t{1} << 20;
inline constexpr size_t kSampleBlock = size_t{16} << 10;
// hashSample() reads files up to this size whole.
inline constexpr uint64_t kWholeSampleLimit = uint64_t{128} << 10;

// A regular file opened for reading, checked against the identity recorded earlier. Opening never
// follows a final symlink or waits for a FIFO writer.
class CheckedFile {
public:
    CheckedFile() = default;
    ~CheckedFile();
    CheckedFile(const CheckedFile &) = delete;
    CheckedFile &operator=(const CheckedFile &) = delete;

    // Call at most once successfully. Returns false when the path is unreadable or leads to another
    // or a modified file. The caller can then try another path.
    bool open(const char *path, const FileIdentity &expected);
    bool unchanged() const;
    // Fills the whole buffer. Returns false on an error or an early end of file.
    bool readAt(uint64_t offset, std::span<std::byte> buffer) const;
    uint64_t size() const { return expected_.size; }

private:
    int fd_ = -1;
    FileIdentity expected_;
};

enum class ReadStatus : uint8_t {
    Ok,
    Unusable, // unreadable or changed
    Cancelled,
};

enum class CompareStatus : uint8_t {
    Equal,
    Different,
    FirstUnusable,
    SecondUnusable,
    Cancelled,
};

// Called with the byte count after each read.
using ReadCallback = std::function<void(uint64_t)>;

// Each buffer holds at least kReadSize bytes. Every read is preceded by a cancel check, and the
// identity is checked again after the last read. `out` is set only for ReadStatus::Ok.

// Hash 16 KiB at the start, middle and end, or the whole file up to kWholeSampleLimit.
ReadStatus hashSample(const CheckedFile &file,
                      std::span<std::byte> buffer,
                      CancelTicket cancel,
                      const ReadCallback &onRead,
                      FileHash &out);
ReadStatus hashWhole(const CheckedFile &file,
                     std::span<std::byte> buffer,
                     CancelTicket cancel,
                     const ReadCallback &onRead,
                     FileHash &out);
// The files must have the same size. Stops at the first difference.
CompareStatus compareFiles(const CheckedFile &first,
                           const CheckedFile &second,
                           std::span<std::byte> firstBuffer,
                           std::span<std::byte> secondBuffer,
                           CancelTicket cancel,
                           const ReadCallback &onRead);

} // namespace detail
} // namespace ldirstat
