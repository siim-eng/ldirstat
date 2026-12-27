#pragma once

#include <memory>
#include <string_view>
#include <vector>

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

} // namespace ldirstat::detail
