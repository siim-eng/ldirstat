#include "gzip.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>

#include <zlib.h>

namespace ldirstat::detail {
namespace {

constexpr int kLevel = 3;
constexpr int kGzipWindowBits = 15 + 16; // the largest window, with a gzip header and trailer
constexpr int kMemoryLevel = 8;          // zlib's default

constexpr size_t kExtraSize = 12;        // "LD", the length of the two sizes, the two sizes
constexpr size_t kMemberSizeOffset = 16; // the fixed header has 10 bytes, the extra length 2, "LD" and its length 4
constexpr size_t kTextSizeOffset = kMemberSizeOffset + 4;

void putLittleEndian32(unsigned char *out, uint32_t value) {
    for (int i = 0; i < 4; ++i)
        out[i] = static_cast<unsigned char>(value >> (8 * i));
}

} // namespace

void GzipCompressor::Deleter::operator()(z_stream_s *stream) const {
    deflateEnd(stream);
    delete stream;
}

GzipCompressor::GzipCompressor()
    : stream_(new z_stream{}) {
    const int result = deflateInit2(stream_.get(), kLevel, Z_DEFLATED, kGzipWindowBits, kMemoryLevel, Z_DEFAULT_STRATEGY);
    if (result == Z_MEM_ERROR) throw std::bad_alloc();
    if (result != Z_OK) throw std::runtime_error("deflateInit2 failed");
}

void GzipCompressor::appendMember(std::string_view text, std::vector<unsigned char> &out) {
    // The sizes stay 0 until the size of the member is known.
    std::array<unsigned char, kExtraSize> extra{'L', 'D', 8, 0};
    gz_header header{};
    header.extra = extra.data();
    header.extra_len = kExtraSize;
    header.os = 255; // unknown

    if (text.size() > std::numeric_limits<uint32_t>::max() || deflateReset(stream_.get()) != Z_OK
        || deflateSetHeader(stream_.get(), &header) != Z_OK)
        throw std::runtime_error("cannot start a gzip member");

    const size_t start = out.size();
    const uLong bound = deflateBound(stream_.get(), static_cast<uLong>(text.size()));
    if (bound > std::numeric_limits<uint32_t>::max()) throw std::runtime_error("gzip member too large");
    out.resize(start + bound);
    stream_->next_in = reinterpret_cast<Bytef *>(const_cast<char *>(text.data())); // zlib does not write to it
    stream_->avail_in = static_cast<uInt>(text.size());
    stream_->next_out = out.data() + start;
    stream_->avail_out = static_cast<uInt>(bound);
    if (deflate(stream_.get(), Z_FINISH) != Z_STREAM_END) throw std::runtime_error("deflate failed");

    const size_t size = bound - stream_->avail_out;
    out.resize(start + size);
    putLittleEndian32(out.data() + start + kMemberSizeOffset, static_cast<uint32_t>(size));
    putLittleEndian32(out.data() + start + kTextSizeOffset, static_cast<uint32_t>(text.size()));
}

} // namespace ldirstat::detail
