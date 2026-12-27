#include "jsonwriter.h"

#include "savedscan.h"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cstring>
#include <limits>

#include <sys/stat.h>

namespace ldirstat::detail {
namespace {

constexpr uint64_t kRangeEntries = 8192;
// Entries to visit between two checks for a stop request. A wide directory can have millions of children.
constexpr uint32_t kStopCheckInterval = 4096;
constexpr size_t kFlushSize = size_t{1} << 20;
constexpr size_t kInitialCapacity = kFlushSize + kFlushSize / 16;
constexpr size_t kMaxFieldsSize = 1024; // an entry without its name, or the metadata without the version
constexpr size_t kMaxEscapedByte = 6;   // \u00xx, also more than two hex digits in both name fields
constexpr uint64_t kMaxSize = std::numeric_limits<int64_t>::max();
constexpr std::string_view kHexDigits = "0123456789abcdef";

bool needsEscape(unsigned char c) {
    return c < 0x20 || c == '"' || c == '\\' || c == 0x7f; // ncdu rejects a raw 0x7f
}

bool isValidUtf8(std::string_view text) {
    const auto byteAt = [text](size_t i) {
        return static_cast<unsigned char>(text[i]);
    };
    for (size_t i = 0; i < text.size();) {
        const unsigned char lead = byteAt(i++);
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;

        const size_t following = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (text.size() - i < following) return false;
        // The second byte has a smaller range after some lead bytes: no overlong forms, no surrogates and
        // nothing above U+10FFFF.
        const unsigned char low = lead == 0xe0 ? 0xa0 : lead == 0xf0 ? 0x90 : 0x80;
        const unsigned char high = lead == 0xed ? 0x9f : lead == 0xf4 ? 0x8f : 0xbf;
        if (byteAt(i) < low || byteAt(i) > high) return false;
        for (size_t k = 1; k < following; ++k)
            if ((byteAt(i + k) & 0xc0) != 0x80) return false;
        i += following;
    }
    return true;
}

// The mode can have no type bits, for example after a failed stat.
bool modeMatchesType(const DirEntry &entry) {
    switch (entry.mode & S_IFMT) {
    case S_IFDIR: return entry.isDir();
    case S_IFREG: return entry.isFile();
    case S_IFLNK: return entry.type == EntryType::Symlink;
    case S_IFIFO:
    case S_IFCHR:
    case S_IFBLK:
    case S_IFSOCK: return entry.type == EntryType::Other;
    default: return true;
    }
}

struct Sizes {
    uint64_t allocated = 0;
    uint64_t apparent = 0;
};

// The size of the entry alone. InvalidEntry means that the tree's numbers contradict each other.
JsonWriter::Result ownSizes(const DirEntryStore &entries, const DirEntry &entry, const std::stop_token &stop, Sizes &out) {
    using Result = JsonWriter::Result;
    out = {entry.allocatedSize, entry.apparentSize};
    if (entry.isDir()) {
        uint32_t visited = 0;
        for (EntryRef ref = entry.firstChild; ref.valid(); ref = entries[ref].nextSibling) {
            if (++visited % kStopCheckInterval == 0 && stop.stop_requested()) return Result::Stopped;
            const DirEntry &child = entries[ref];
            const uint64_t apparent = apparentContribution(child);
            if (child.allocatedSize > out.allocated || apparent > out.apparent) return Result::InvalidEntry;
            out.allocated -= child.allocatedSize;
            out.apparent -= apparent;
        }
    } else if (entry.isFile() && entry.hardLinks > 1) {
        // The stored share is rounded down and the full size is a multiple of 512, so this is exact for up to
        // 512 links. With more links, the result can be too small, but it gives the same share again.
        if (__builtin_mul_overflow(entry.allocatedSize, uint64_t{entry.hardLinks}, &out.allocated)) return Result::InvalidEntry;
        if (out.allocated > kMaxSize) return Result::InvalidEntry;
        out.allocated = (out.allocated + 511) / 512 * 512;
    }
    return out.allocated <= kMaxSize && out.apparent <= kMaxSize ? Result::Ok : Result::InvalidEntry;
}

std::string_view problemName(ScanProblem problem) {
    switch (problem) {
    case ScanProblem::StatFailed: return "stat";
    case ScanProblem::OpenFailed: return "open";
    case ScanProblem::ReadFailed: return "read";
    case ScanProblem::Truncated: return "truncated";
    case ScanProblem::NotScanned: return "unscanned";
    case ScanProblem::None:
    case ScanProblem::ImportedError:
    case ScanProblem::Excluded: break;
    }
    return {};
}

std::string_view typeHint(EntryType type) {
    switch (type) {
    case EntryType::File: return "file";
    case EntryType::Symlink: return "symlink";
    default: return "other";
    }
}

} // namespace

std::vector<EntryRef> splitTree(const DirEntryStore &entries, EntryRef root, const std::stop_token &stop) {
    std::vector<EntryRef> cuts{root};
    uint64_t taken = 0;
    uint32_t visited = 0;
    for (EntryRef ref = root;;) {
        if (++visited % kStopCheckInterval == 0 && stop.stop_requested()) return cuts;
        if (taken >= kRangeEntries) {
            cuts.push_back(ref);
            taken = 0;
        }
        const DirEntry &entry = entries[ref];
        if (entry.hasChildren()) {
            // The counts leave out symlinks and special files below the direct children, so a range can have
            // more entries than planned.
            const uint64_t weight = 1 + std::max(uint64_t{entry.fileCount} + entry.dirCount, uint64_t{entry.childCount});
            if (taken + weight > kRangeEntries + kRangeEntries / 4) {
                ++taken;
                ref = entry.firstChild;
                continue;
            }
            taken += weight;
        } else {
            ++taken;
        }
        while (ref != root && !entries[ref].nextSibling.valid())
            ref = entries[ref].parent;
        if (ref == root) return cuts;
        ref = entries[ref].nextSibling;
    }
}

JsonWriter::JsonWriter(const DirEntryStore &entries,
                       const NameStore &names,
                       EntryRef root,
                       std::span<const std::pair<EntryRef, uint64_t>> devices,
                       const SavedScanInfo &info,
                       std::stop_token stop,
                       Output output)
    : entries_(entries),
      names_(names),
      root_(root),
      devices_(devices),
      info_(info),
      stop_(std::move(stop)),
      output_(std::move(output)) {
    reserve(kInitialCapacity);
}

void JsonWriter::reserve(size_t size) {
    const size_t filled = used();
    if (capacity_ - filled >= size) return;
    const size_t capacity = std::max(capacity_ * 2, filled + size);
    auto larger = std::make_unique_for_overwrite<char[]>(capacity);
    if (filled != 0) std::memcpy(larger.get(), buffer_.get(), filled);
    buffer_ = std::move(larger);
    capacity_ = capacity;
    out_ = buffer_.get() + filled;
}

bool JsonWriter::flush() {
    const std::string_view text(buffer_.get(), used());
    out_ = buffer_.get();
    return output_(text, std::exchange(entryCount_, 0));
}

void JsonWriter::put(std::string_view text) {
    std::memcpy(out_, text.data(), text.size());
    out_ += text.size();
}

void JsonWriter::putField(std::string_view key, uint64_t value) {
    put(",\"");
    put(key);
    put("\":");
    out_ = std::to_chars(out_, out_ + std::numeric_limits<uint64_t>::digits10 + 1, value).ptr;
}

void JsonWriter::putEscaped(std::string_view text) {
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (!needsEscape(byte)) {
            put(c);
            continue;
        }
        put('\\');
        switch (c) {
        case '"':
        case '\\': put(c); break;
        case '\b': put('b'); break;
        case '\f': put('f'); break;
        case '\n': put('n'); break;
        case '\r': put('r'); break;
        case '\t': put('t'); break;
        default:
            put("u00");
            put(kHexDigits[byte >> 4]);
            put(kHexDigits[byte & 15]);
        }
    }
}

void JsonWriter::putHex(std::string_view bytes) {
    for (const char c : bytes) {
        const auto byte = static_cast<unsigned char>(c);
        put(kHexDigits[byte >> 4]);
        put(kHexDigits[byte & 15]);
    }
}

void JsonWriter::writeHeader() {
    reserve(info_.version.size() * kMaxEscapedByte + kMaxFieldsSize);
    put(R"([1,2,{"progname":"ldirstat","progver":")");
    putEscaped(info_.version);
    put('"');
    if (info_.exportedAt > 0) putField("timestamp", static_cast<uint64_t>(info_.exportedAt));
    putField("ld_version", 1);
    if (info_.scannedAt > 0) putField("ld_scan", static_cast<uint64_t>(info_.scannedAt));
    if (info_.modifiedAfterScan) put(R"(,"ld_changed":true)");
    put("},\n");
}

void JsonWriter::writeName(std::string_view name, bool isRoot) {
    put(R"("name":")");
    // Copy the name while checking it. Most names need no change.
    char *const out = out_;
    unsigned char bits = 0;
    bool escape = false;
    for (size_t i = 0; i < name.size(); ++i) {
        const auto byte = static_cast<unsigned char>(name[i]);
        out[i] = name[i];
        bits |= byte;
        escape |= needsEscape(byte);
    }

    if ((bits & 0x80) != 0 && !isValidUtf8(name)) {
        // JSON can't hold these bytes, and other tools need some name to show.
        put(isRoot ? "/[bytes-" : "[bytes-");
        putHex(name);
        put(R"(]","ld_name_hex":")");
        putHex(name);
    } else if (escape) {
        putEscaped(name);
    } else {
        out_ += name.size();
    }
    put('"');
}

void JsonWriter::writeProblem(const DirEntry &entry) {
    put(R"(,"read_error":true)");
    const std::string_view problem = problemName(entry.scanProblem());
    if (problem.empty()) return;
    put(R"(,"ld_problem":")");
    put(problem);
    put('"');
    if (entry.scanErrno != 0) putField("ld_errno", entry.scanErrno);
    // Without a mode, the reader can't tell the type of a file. A directory is an array.
    if (entry.scanProblem() == ScanProblem::StatFailed && entry.mode == 0 && !entry.isDir()) {
        put(R"(,"ld_hint":")");
        put(typeHint(entry.type));
        put('"');
    }
}

// Writes the object of one entry.
JsonWriter::Result JsonWriter::writeEntry(EntryRef ref) {
    const DirEntry &entry = entries_[ref];
    Sizes own;
    if (!modeMatchesType(entry) || (entry.isMountPoint() && entry.hasChildren())) return Result::InvalidEntry;
    if (const Result result = ownSizes(entries_, entry, stop_, own); result != Result::Ok) return result;

    put('{');
    writeName(names_.getUnlocked(entry.name), ref == root_);
    if (own.apparent != 0) putField("asize", own.apparent);
    if (own.allocated != 0) putField("dsize", own.allocated);
    const bool continuedMount = entry.isDir() && (entry.flags & DirEntry::kContinuedMountFlag) != 0;
    if (ref == root_ || continuedMount) {
        const auto device = std::ranges::find(devices_, ref, &std::pair<EntryRef, uint64_t>::first);
        if (device != devices_.end()) putField("dev", device->second);
    }
    if (continuedMount) put(R"(,"ld_mount":true)");
    if (entry.mode != 0) putField("mode", entry.mode);
    if (entry.isFile()) {
        if (entry.modifiedMinutes() != 0) putField("mtime", uint64_t{entry.modifiedMinutes()} * 60);
        if (entry.hardLinks > 1) {
            putField("ino", entry.inode());
            put(R"(,"hlnkc":true)");
            putField("nlink", entry.hardLinks);
        }
    } else if (!entry.isDir()) {
        put(R"(,"notreg":true)"); // before read_error, because ncdu 2.x keeps only the last of the two
    }
    if (entry.hasDirectProblem()) writeProblem(entry);
    if (entry.isMountPoint()) put(R"(,"excluded":"otherfs")");
    put('}');
    return Result::Ok;
}

JsonWriter::Result JsonWriter::writeRange(EntryRef first, EntryRef end) {
    assert(first.valid() && first != end);
    out_ = buffer_.get();
    entryCount_ = 0;
    if (first == root_) writeHeader();

    // Parent links are enough to walk the tree, so no depth needs a stack.
    for (EntryRef ref = first; ref != end;) {
        if (used() >= kFlushSize && !flush()) return Result::Stopped;
        const DirEntry &entry = entries_[ref];
        reserve(entry.name.length * kMaxEscapedByte + kMaxFieldsSize);
        if (entry.isDir()) put('['); // an unscanned mount point is an array without children
        if (const Result result = writeEntry(ref); result != Result::Ok) return result;
        ++entryCount_;

        if (entry.hasChildren()) {
            ref = entry.firstChild;
        } else {
            if (entry.isDir()) put(']');
            while (ref != root_ && !entries_[ref].nextSibling.valid()) {
                ref = entries_[ref].parent;
                reserve(1);
                put(']');
            }
            if (ref == root_) {
                reserve(1);
                put(']');
                break;
            }
            ref = entries_[ref].nextSibling;
        }
        reserve(2);
        put(",\n");
    }
    return flush() ? Result::Ok : Result::Stopped;
}

} // namespace ldirstat::detail
