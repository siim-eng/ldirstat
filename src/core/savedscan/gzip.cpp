#include "gzip.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>

#include <unistd.h>
#include <zlib.h>

namespace ldirstat::detail {
namespace {

constexpr int kLevel = 3;
constexpr int kGzipWindowBits = 15 + 16; // the largest window, with a gzip header and trailer
constexpr int kMemoryLevel = 8;          // zlib's default

constexpr size_t kExtraSize = 12;        // "LD", the length of the two sizes, the two sizes
constexpr size_t kMemberSizeOffset = 16; // the fixed header has 10 bytes, the extra length 2, "LD" and its length 4
constexpr size_t kTextSizeOffset = kMemberSizeOffset + 4;

constexpr size_t kInputSize = size_t{128} << 10;
constexpr std::string_view kMagic = "\x1f\x8b";
// The file name and the comment in a header have no limit of their own. This is enough for the largest extra field.
constexpr size_t kMaxHeaderSize = (size_t{64} << 10) + 12;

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

void GzipReader::Deleter::operator()(z_stream *stream) const {
    inflateEnd(stream);
    delete stream;
}

GzipReader::GzipReader(int fd, std::atomic<uint64_t> &bytesRead)
    : fd_(fd),
      bytesRead_(bytesRead),
      stream_(new z_stream{}),
      buffer_(std::make_unique_for_overwrite<unsigned char[]>(kInputSize)) {
    const int result = inflateInit2(stream_.get(), kGzipWindowBits);
    if (result == Z_MEM_ERROR) throw std::bad_alloc();
    if (result != Z_OK) throw std::runtime_error("inflateInit2 failed");
}

// Reads more of the file behind the unused input. False at the end of the file or with an error.
bool GzipReader::fill() {
    if (atEnd_) return false;
    if (!input_.empty()) std::memmove(buffer_.get(), input_.data(), input_.size());
    ssize_t count = 0;
    do {
        count = ::read(fd_, buffer_.get() + input_.size(), kInputSize - input_.size());
    } while (count < 0 && errno == EINTR);
    if (count < 0) error_ = {SavedScanError::Kind::Io, errno};
    if (count <= 0) {
        atEnd_ = true;
        count = 0;
    }
    input_ = {reinterpret_cast<const char *>(buffer_.get()), input_.size() + static_cast<size_t>(count)};
    fileOffset_ += static_cast<uint64_t>(count);
    bytesRead_.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
    return count != 0;
}

SavedScanError GzipReader::read(char *out, size_t size, size_t &count) {
    count = 0;
    if (position_ == Position::Start) {
        while (input_.size() < kMagic.size() && fill()) {}
        position_ = input_.starts_with(kMagic) ? Position::Header : Position::PlainText;
    }
    while (count < size && error_.kind == SavedScanError::Kind::None) {
        if (input_.empty() && !fill()) {
            const bool complete = position_ == Position::PlainText || position_ == Position::AfterMember;
            if (error_.kind == SavedScanError::Kind::None && !complete) error_ = {SavedScanError::Kind::Truncated, 0, textSize_};
            break;
        }
        if (position_ == Position::PlainText) {
            const size_t copied = input_.copy(out + count, size - count);
            input_.remove_prefix(copied);
            count += copied;
        } else {
            count += inflateNext(out + count, size - count);
        }
    }
    return count != 0 ? SavedScanError{} : error_;
}

// Decompresses some of the input, at most to the end of a header or a member. Returns the size of the text.
size_t GzipReader::inflateNext(char *out, size_t size) {
    using Kind = SavedScanError::Kind;
    const auto failInFile = [this](Kind kind) {
        error_ = {kind, 0, fileOffset_ - input_.size()};
        return size_t{0};
    };
    if (position_ == Position::AfterMember) {
        // Another member or nothing must follow. inflate() would wait for a second byte before it rejects the first.
        if (input_.front() != kMagic.front() || inflateReset(stream_.get()) != Z_OK) return failInFile(Kind::Damaged);
        position_ = Position::Header;
        headerSize_ = 0;
    }
    const bool inHeader = position_ == Position::Header;
    const size_t available = inHeader ? std::min(input_.size(), kMaxHeaderSize - headerSize_) : input_.size();
    if (available == 0) return failInFile(Kind::Damaged);

    const auto space = static_cast<uInt>(std::min(size, kInputSize));
    stream_->next_in = reinterpret_cast<Bytef *>(const_cast<char *>(input_.data())); // zlib does not write to it
    stream_->avail_in = static_cast<uInt>(available);
    stream_->next_out = reinterpret_cast<Bytef *>(out);
    stream_->avail_out = space;
    // Z_BLOCK stops after the header. zlib rejects reserved flags and wrong header checksums.
    const int result = inflate(stream_.get(), inHeader ? Z_BLOCK : Z_NO_FLUSH);
    const size_t used = available - stream_->avail_in;
    const size_t written = space - stream_->avail_out;
    input_.remove_prefix(used);
    textSize_ += written;

    if (result == Z_STREAM_END) {
        position_ = Position::AfterMember;
    } else if (result == Z_OK) {
        headerSize_ += used;
        if (inHeader && (stream_->data_type & 128) != 0) position_ = Position::Data;
    } else if (result == Z_MEM_ERROR) {
        failInFile(Kind::TooLarge);
    } else {
        // The trailer has these two checks. Any other error after the header is in the text.
        const std::string_view message = stream_->msg != nullptr ? stream_->msg : "";
        const bool inTrailer = message == "incorrect data check" || message == "incorrect length check";
        if (inHeader || inTrailer)
            failInFile(Kind::Damaged);
        else
            error_ = {Kind::Damaged, 0, textSize_};
    }
    return written;
}

} // namespace ldirstat::detail
