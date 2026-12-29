#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "savedscan.h"

struct z_stream_s; // zlib.h is only included by gzip.cpp

namespace ldirstat::detail {

// Compresses blocks of text into independent gzip members. A file of such members, one after another, is a
// normal gzip file (RFC 1952). Use one object per thread.
class GzipCompressor {
public:
    GzipCompressor();

    // Appends one member to `out`. Its header has the extra field "LD", with the size of the whole member and
    // the size of the text as 32-bit little-endian numbers. A reader can use them to find the next member
    // without decompressing this one. Throws std::bad_alloc or std::runtime_error.
    void appendMember(std::string_view text, std::vector<unsigned char> &out);

private:
    struct Deleter {
        void operator()(z_stream_s *stream) const;
    };
    std::unique_ptr<z_stream_s, Deleter> stream_;
};

// Reads a file as text. Decompresses it if it starts like a gzip file, whatever its name is. The CRC and the size
// of a member are only checked at its end, so the text is unverified until read() reports the end of the file.
class GzipReader {
public:
    // The caller owns `fd`. `bytesRead` is increased by the bytes taken from the file.
    // Throws std::bad_alloc or std::runtime_error.
    GzipReader(int fd, std::atomic<uint64_t> &bytesRead);

    // Fills `out` with the next `size` bytes of text, or fewer before the end of the file or an error. `count` is 0
    // only at the end or with an error, and every later call gives the same result.
    SavedScanError read(char *out, size_t size, size_t &count);

private:
    enum class Position : uint8_t {
        Start,
        PlainText,
        Header,
        Data,
        AfterMember
    };

    bool fill();
    size_t inflateNext(char *out, size_t size);

    struct Deleter {
        void operator()(z_stream_s *stream) const;
    };
    int fd_;
    std::atomic<uint64_t> &bytesRead_;
    std::unique_ptr<z_stream_s, Deleter> stream_;
    std::unique_ptr<unsigned char[]> buffer_;
    std::string_view input_; // the unused part of the buffer
    Position position_ = Position::Start;
    bool atEnd_ = false;
    size_t headerSize_ = 0;   // bytes of the current member's header so far
    uint64_t fileOffset_ = 0; // of the end of input_
    uint64_t textSize_ = 0;   // decompressed so far
    SavedScanError error_;
};

} // namespace ldirstat::detail
