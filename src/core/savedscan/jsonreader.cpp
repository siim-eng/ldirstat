#include "jsonreader.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <optional>
#include <system_error>
#include <type_traits>
#include <utility>

namespace ldirstat::detail {

enum class JsonReader::Field : uint8_t {
    Name,
    ApparentSize,
    AllocatedSize,
    Device,
    Inode,
    Mode,
    ModifiedTime,
    HardLink,
    HardLinkCount,
    User,
    Group,
    NotRegular,
    ReadError,
    Excluded,
    // Only known in files with ld_version 1.
    ContinuedMount,
    Problem,
    ErrorNumber,
    TypeHint,
    HexName,
    Unknown,
};

namespace {

constexpr uint64_t kMaxSize = std::numeric_limits<int64_t>::max();
constexpr uint64_t kMaxU16 = std::numeric_limits<uint16_t>::max();
constexpr uint64_t kMaxU32 = std::numeric_limits<uint32_t>::max();
constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
constexpr uint64_t kMaxMinorVersion = 10000;
constexpr size_t kMaxNesting = 4096;

bool isDigit(char c) {
    return c >= '0' && c <= '9';
}

int hexDigit(char c) {
    if (isDigit(c)) return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Value of four hex digits, or -1.
int parseHex4(std::string_view text) {
    if (text.size() < 4) return -1;
    int value = 0;
    for (const char c : text.substr(0, 4)) {
        const int digit = hexDigit(c);
        if (digit < 0) return -1;
        value = value * 16 + digit;
    }
    return value;
}

// The character for the letter after a backslash, or 0. The letter 'u' is not a simple escape.
char simpleEscape(char c) {
    switch (c) {
    case '"':
    case '\\':
    case '/': return c;
    case 'b': return '\b';
    case 'f': return '\f';
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    default: return 0;
    }
}

void appendUtf8(std::string &out, uint32_t code) {
    const auto put = [&out](uint32_t byte) {
        out += static_cast<char>(byte);
    };
    if (code < 0x80) return put(code);
    if (code < 0x800) {
        put(0xc0 | code >> 6);
    } else {
        if (code < 0x10000) {
            put(0xe0 | code >> 12);
        } else {
            put(0xf0 | code >> 18);
            put(0x80 | (code >> 12 & 0x3f));
        }
        put(0x80 | (code >> 6 & 0x3f));
    }
    put(0x80 | (code & 0x3f));
}

// The first quote, backslash or control character. The 0 at the end of the text is one.
char *findStringEnd(char *s) {
    while (*s != '"' && *s != '\\' && static_cast<unsigned char>(*s) >= 0x20)
        ++s;
    return s;
}

ScanProblem problemFrom(std::string_view name) {
    if (name == "stat") return ScanProblem::StatFailed;
    if (name == "open") return ScanProblem::OpenFailed;
    if (name == "read") return ScanProblem::ReadFailed;
    if (name == "truncated") return ScanProblem::Truncated;
    if (name == "unscanned") return ScanProblem::NotScanned;
    return ScanProblem::ImportedError;
}

std::optional<EntryType> typeHintFrom(std::string_view name) {
    if (name == "file") return EntryType::File;
    if (name == "symlink") return EntryType::Symlink;
    if (name == "other") return EntryType::Other;
    return std::nullopt;
}

ScanItem::Excluded excludedFrom(std::string_view reason) {
    // Both spellings are in use.
    return reason == "otherfs" || reason == "othfs" ? ScanItem::Excluded::OtherFilesystem : ScanItem::Excluded::Other;
}

} // namespace

JsonReader::JsonReader(Source source, TreeBuilder &tree)
    : source_(std::move(source)),
      tree_(tree) {
    carry_.assign(TextChunk::kTailroom, '\0');
    p_ = end_ = carry_.data();
}

SavedScanError JsonReader::read() {
    if (readPrologue() && readMetadata() && expect(',') && readTree()) {
        // ncdu and gdu ignore further elements. Only the end of the file can follow the closing bracket.
        bool ok = true;
        while (ok && skipSpace() == ',') {
            ++p_;
            ok = skipValue();
        }
        if (ok && expect(']')) {
            skipSpace();
            if (!atEnd_ || p_ != end_) unexpected();
        }
    }
    return error_;
}

// Keeps the first error.
bool JsonReader::fail(Kind kind, uint64_t offset) {
    if (error_.kind == Kind::None) error_ = {kind, 0, offset};
    return false;
}

// The text at p_ is not what the format needs there.
bool JsonReader::unexpected() {
    return fail(atEnd_ && p_ == end_ ? Kind::Truncated : syntaxError_, p_);
}

// Gets the next chunk and puts the unread text in front of it. Invalidates pointers into the old one.
// Returns false at the end of the document or after an error, with the unread text still at p_.
bool JsonReader::refill() {
    if (atEnd_ || error_.kind != Kind::None) return false;
    const auto unread = static_cast<size_t>(end_ - p_);
    if (unread > TextChunk::kHeadroom) return fail(syntaxError_, p_);
    if (nameInChunk_) {
        nameBuffer_.assign(item_.name);
        item_.name = nameBuffer_;
        nameInChunk_ = false;
    }
    carry_ = std::string(p_, unread); // p_ can point into carry_
    carry_.resize(unread + TextChunk::kTailroom);

    TextChunk chunk;
    const SavedScanError sourceError = source_(chunk);
    if (sourceError.kind != Kind::None) error_ = sourceError;
    if (error_.kind != Kind::None || chunk.size == 0) {
        atEnd_ = true;
        p_ = carry_.data();
        end_ = p_ + unread;
    } else {
        textRead_ += chunk.size;
        p_ = chunk.data - unread;
        end_ = chunk.data + chunk.size;
        std::memcpy(p_, carry_.data(), unread);
    }
    std::memset(end_, 0, TextChunk::kTailroom);
    return !atEnd_;
}

// Makes the next `size` bytes readable, if the document has them.
bool JsonReader::ensure(size_t size) {
    while (static_cast<size_t>(end_ - p_) < size)
        if (!refill()) return false;
    return true;
}

// Returns the next byte after white space, or 0 at the end of the document. A real 0 byte is invalid there too.
char JsonReader::skipSpace() {
    for (;;) {
        const char c = *p_;
        if (static_cast<unsigned char>(c) > ' ') return c;
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
            ++p_;
        } else if (p_ != end_ || !refill()) {
            return 0;
        }
    }
}

bool JsonReader::expect(char c) {
    if (skipSpace() != c) return unexpected();
    ++p_;
    return true;
}

// Goes past the comma or the closing bracket after a member of an object or an array.
bool JsonReader::nextMember(char close, bool &done) {
    const char c = skipSpace();
    if (c != ',' && c != close) return unexpected();
    ++p_;
    done = c == close;
    return true;
}

// The result points into the chunk, or into `buffer` if the string has escapes.
bool JsonReader::readString(std::string_view &out, std::string &buffer) {
    if (*p_ != '"') return unexpected();
    bool escaped = false;
    size_t length = 1;
    for (;;) {
        const char *s = findStringEnd(p_ + length);
        length = static_cast<size_t>(s - p_);
        if (*s == '"') break;
        if (*s == '\\' && end_ - s >= 2) {
            escaped = true;
            length += 2;
        } else if (*s != '\\' && s != end_) {
            return fail(syntaxError_, s); // a control character
        } else if (!refill()) {
            return fail(Kind::Truncated, end_);
        }
    }
    // The same limit for every position in a chunk.
    if (length >= TextChunk::kHeadroom) return fail(syntaxError_, p_);
    out = {p_ + 1, length - 1};
    if (escaped && !unescape(out, buffer)) return false;
    p_ += length + 1;
    return true;
}

// Replaces `text`, which points into the chunk, by its decoded form in `buffer`.
bool JsonReader::unescape(std::string_view &text, std::string &buffer) {
    buffer.clear();
    while (!text.empty()) {
        const size_t slash = text.find('\\');
        buffer += text.substr(0, slash);
        if (slash == std::string_view::npos) break;
        const char *const escape = text.data() + slash;
        const char letter = escape[1];
        text.remove_prefix(slash + 2);
        if (const char c = simpleEscape(letter); c != 0) {
            buffer += c;
            continue;
        }
        const int first = letter == 'u' ? parseHex4(text) : -1;
        if (first < 0) return fail(syntaxError_, escape);
        text.remove_prefix(4);
        auto code = static_cast<uint32_t>(first);
        if (code >= 0xd800 && code < 0xe000) {
            const int second = code < 0xdc00 && text.starts_with("\\u") ? parseHex4(text.substr(2)) : -1;
            if (second >= 0xdc00 && second < 0xe000) {
                code = 0x10000 + ((code - 0xd800) << 10) + static_cast<uint32_t>(second - 0xdc00);
                text.remove_prefix(6);
            } else {
                code = 0xfffd; // half of a pair, which gdu also reads like this
            }
        }
        appendUtf8(buffer, code);
    }
    text = buffer;
    return true;
}

// Makes the number at p_ readable as a whole and checks its syntax. Returns its end, or nullptr after an error.
char *JsonReader::scanNumber() {
    char *s = nullptr;
    do {
        s = p_;
        while (isDigit(*s) || *s == '-' || *s == '+' || *s == '.' || *s == 'e' || *s == 'E')
            ++s;
    } while (s == end_ && refill());

    s = p_;
    const auto skipDigits = [&s] {
        const char *const first = s;
        while (isDigit(*s))
            ++s;
        return s != first;
    };
    if (*s == '-') ++s;
    const bool leadingZero = *s == '0' && isDigit(s[1]);
    bool valid = skipDigits() && !leadingZero;
    if (valid && *s == '.') {
        ++s;
        valid = skipDigits();
    }
    if (valid && (*s == 'e' || *s == 'E')) {
        ++s;
        if (*s == '+' || *s == '-') ++s;
        valid = skipDigits();
    }
    if (!valid && !leadingZero && atEnd_ && s == end_) fail(Kind::Truncated, s);
    if (!valid || static_cast<size_t>(s - p_) > TextChunk::kHeadroom) fail(syntaxError_, p_);
    return error_.kind == Kind::None ? s : nullptr;
}

// The common case: an integer of up to 19 digits with the next token behind it. If it returns false, nothing has
// been read, and there is no error yet.
inline bool JsonReader::readSmallInteger(uint64_t &out) {
    const char *s = p_;
    uint64_t value = 0;
    while (isDigit(*s))
        value = value * 10 + static_cast<uint64_t>(*s++ - '0');
    const auto length = s - p_;
    if ((*s != ',' && *s != '}') || length == 0 || length > 19 || (*p_ == '0' && length > 1)) return false;
    out = value;
    p_ += length;
    return true;
}

bool JsonReader::readInteger(uint64_t &out, uint64_t max) {
    const uint64_t start = offsetOf(p_);
    if (!readSmallInteger(out)) {
        char *const end = scanNumber();
        if (end == nullptr) return false;
        const auto [last, error] = std::from_chars(p_, end, out);
        if (error != std::errc{} || last != end) return fail(syntaxError_, p_);
        p_ = end;
    }
    return out <= max || fail(syntaxError_, start);
}

// Seconds since 1970 without their fraction. Times that this range doesn't have become 0: gdu writes times before
// 1970 as negative numbers, and ncdu 1.x adds 2^64 to them.
bool JsonReader::readTime(uint64_t &seconds) {
    if (!readSmallInteger(seconds)) {
        char *const end = scanNumber();
        if (end == nullptr) return false;
        const std::string_view text(p_, static_cast<size_t>(end - p_));
        if (text.find_first_of("eE") != std::string_view::npos) return fail(syntaxError_, p_);
        if (std::from_chars(p_, end, seconds).ec != std::errc{}) seconds = 0; // from_chars() rejects the minus sign
        p_ = end;
    }
    if (seconds > kMaxSize) seconds = 0;
    return true;
}

bool JsonReader::readLiteral(std::string_view word) {
    const bool complete = ensure(word.size());
    const std::string_view text(p_, std::min(word.size(), static_cast<size_t>(end_ - p_)));
    if (!word.starts_with(text)) return fail(syntaxError_, p_);
    if (!complete) return fail(Kind::Truncated, end_);
    p_ += word.size();
    return true;
}

bool JsonReader::readBool(bool &out) {
    out = *p_ == 't';
    if (*p_ != 't' && *p_ != 'f') return unexpected();
    return readLiteral(out ? "true" : "false");
}

// Checks a string of any size without keeping it.
bool JsonReader::skipString() {
    if (*p_ != '"') return unexpected();
    ++p_;
    for (;;) {
        p_ = findStringEnd(p_);
        if (*p_ == '"') {
            ++p_;
            return true;
        }
        if (*p_ == '\\') {
            if (!ensure(2)) return fail(Kind::Truncated, end_);
            const char letter = p_[1];
            if (letter != 'u' && simpleEscape(letter) == 0) return fail(syntaxError_, p_);
            p_ += 2;
            for (int i = 0; letter == 'u' && i < 4; ++i) {
                if (!ensure(1)) return fail(Kind::Truncated, end_);
                if (hexDigit(*p_) < 0) return fail(syntaxError_, p_);
                ++p_;
            }
        } else if (p_ != end_ || !refill()) {
            return unexpected();
        }
    }
}

bool JsonReader::skipKey() {
    skipSpace();
    return skipString() && expect(':');
}

// Checks any JSON value. One bit per level replaces recursion.
bool JsonReader::skipValue() {
    nesting_.clear();
    for (;;) {
        const char c = skipSpace();
        if (c == '{' || c == '[') {
            ++p_;
            if (nesting_.size() >= kMaxNesting) return fail(syntaxError_, p_);
            nesting_.push_back(c == '{');
            if (skipSpace() != (c == '{' ? '}' : ']')) {
                if (c == '{' && !skipKey()) return false;
                continue;
            }
            ++p_;
            nesting_.pop_back();
        } else if (c == '"') {
            if (!skipString()) return false;
        } else if (c == 't' || c == 'f' || c == 'n') {
            if (!readLiteral(c == 't' ? "true" : c == 'f' ? "false" : "null")) return false;
        } else if (isDigit(c) || c == '-') {
            char *const end = scanNumber();
            if (end == nullptr) return false;
            p_ = end;
        } else {
            return unexpected();
        }

        for (bool done = true; done;) {
            if (nesting_.empty()) return true;
            const bool inObject = nesting_.back();
            if (!nextMember(inObject ? '}' : ']', done)) return false;
            if (done)
                nesting_.pop_back();
            else if (inObject && !skipKey())
                return false;
        }
    }
}

// Reads up to the metadata object. A file that fails here is not a damaged scan but something else.
bool JsonReader::readPrologue() {
    uint64_t version = 0;
    if (!expect('[')) return false;
    skipSpace();
    if (!readInteger(version, kMaxU64)) return false;
    if (version != 1) return fail(Kind::OtherVersion, p_);
    if (!expect(',')) return false;
    skipSpace();
    if (!readInteger(version, kMaxMinorVersion) || !expect(',')) return false;
    if (skipSpace() != '{') return unexpected();
    syntaxError_ = Kind::Damaged;
    return true;
}

bool JsonReader::readMetadata() {
    enum Key : uint8_t {
        Program,
        Version,
        ExportTime,
        FormatVersion,
        ScanTime,
        Changed,
        Other
    };
    static constexpr std::array<std::string_view, Other> kKeys{"progname",
                                                               "progver",
                                                               "timestamp",
                                                               "ld_version",
                                                               "ld_scan",
                                                               "ld_changed"};

    // The fields with ld_ can come before the one that says if they count. Until then, they are only valid JSON.
    bool validExtensions = true;
    uint64_t extensionOffset = 0;
    uint64_t scannedAt = 0;
    bool changed = false;

    uint32_t seen = 0;
    ++p_;
    bool done = skipSpace() == '}';
    if (done) ++p_;
    while (!done) {
        skipSpace();
        const uint64_t start = offsetOf(p_);
        std::string_view text;
        if (!readString(text, textBuffer_)) return false;
        const auto key = static_cast<Key>(std::ranges::find(kKeys, text) - kKeys.begin());
        const bool duplicate = key != Other && (seen & 1u << key) != 0;
        seen |= 1u << key;
        const bool isExtension = key == ScanTime || key == Changed;
        if (duplicate && !isExtension) return fail(syntaxError_, start);
        if (!expect(':')) return false;

        const char c = skipSpace();
        bool ok = true;
        if (key == Program || key == Version) {
            ok = readString(text, textBuffer_);
            if (ok) (key == Program ? info_.program : info_.version) = text;
        } else if (key == ExportTime) {
            uint64_t seconds = 0;
            ok = readTime(seconds);
            info_.exportedAt = static_cast<int64_t>(seconds);
        } else if (key == FormatVersion && isDigit(c)) {
            char *const end = scanNumber();
            ok = end != nullptr;
            if (ok) {
                hasExtensions_ = std::string_view(p_, static_cast<size_t>(end - p_)) == "1";
                p_ = end;
            }
        } else if (key == ScanTime && isDigit(c)) {
            char *const end = scanNumber();
            ok = end != nullptr;
            if (ok) {
                const auto [last, error] = std::from_chars(p_, end, scannedAt);
                if (duplicate || error != std::errc{} || last != end || scannedAt > kMaxSize) validExtensions = false;
                p_ = end;
            }
        } else if (key == Changed && (c == 't' || c == 'f')) {
            ok = readBool(changed);
            if (duplicate) validExtensions = false;
        } else {
            ok = skipValue();
            if (isExtension) validExtensions = false;
        }
        if (!validExtensions && extensionOffset == 0) extensionOffset = start;
        if (!ok || !nextMember('}', done)) return false;
    }

    if (!hasExtensions_) return true;
    if (!validExtensions) return fail(syntaxError_, extensionOffset);
    info_.scannedAt = static_cast<int64_t>(scannedAt);
    info_.modifiedAfterScan = changed;
    return true;
}

// Reads entries until the root directory is closed.
bool JsonReader::readTree() {
    if (skipSpace() != '[') return unexpected();
    for (;;) {
        const char c = skipSpace();
        if (c == '[') {
            ++p_;
            skipSpace();
        }
        if (!readItem(c == '[')) return false;
        // Each directory that ends here is followed by the rest of its parent.
        for (bool closed = true; closed;) {
            if (!nextMember(']', closed)) return false;
            if (!closed) break;
            tree_.closeDirectory();
            if (tree_.depth() == 0) return true;
        }
    }
}

bool JsonReader::readItem(bool isDirectory) {
    if (*p_ != '{') return unexpected();
    const uint64_t start = offsetOf(p_);
    const bool isRoot = tree_.depth() == 0;
    item_ = {};
    seenFields_ = 0;
    nameInChunk_ = false;
    ++p_;
    bool done = skipSpace() == '}';
    if (done) ++p_;
    while (!done) {
        Field field = Field::Unknown;
        skipSpace();
        if (!readKey(field)) return false;
        skipSpace();
        if (!(field == Field::Unknown ? skipValue() : readField(field)) || !nextMember('}', done)) return false;
    }

    const bool hasHexName = (seenFields_ & 1u << static_cast<uint32_t>(Field::HexName)) != 0;
    const Kind kind = hasHexName && !decodeName(isRoot) ? Kind::Damaged : tree_.add(item_, isDirectory);
    nameInChunk_ = false;
    return kind == Kind::None || fail(kind, start);
}

// Reads a field name and the colon. Fails if the entry already has the field.
bool JsonReader::readKey(Field &field) {
    struct Known {
        std::string_view name;
        Field field = Field::Unknown;
    };
    static constexpr std::array<Known, static_cast<size_t>(Field::Unknown)> kKnown{{
        {"name", Field::Name},
        {"asize", Field::ApparentSize},
        {"dsize", Field::AllocatedSize},
        {"dev", Field::Device},
        {"ino", Field::Inode},
        {"mode", Field::Mode},
        {"mtime", Field::ModifiedTime},
        {"hlnkc", Field::HardLink},
        {"nlink", Field::HardLinkCount},
        {"uid", Field::User},
        {"gid", Field::Group},
        {"notreg", Field::NotRegular},
        {"read_error", Field::ReadError},
        {"excluded", Field::Excluded},
        {"ld_mount", Field::ContinuedMount},
        {"ld_problem", Field::Problem},
        {"ld_errno", Field::ErrorNumber},
        {"ld_hint", Field::TypeHint},
        {"ld_name_hex", Field::HexName},
    }};

    if (*p_ != '"') return unexpected();
    const uint64_t start = offsetOf(p_);
    // Most names are one of these, in their usual form. A name cut by the end of the chunk does not match, because
    // zeros follow it.
    const auto take = [&](std::string_view text, Field known) {
        if (std::memcmp(p_ + 1, text.data(), text.size()) != 0) return false;
        field = known;
        p_ += 1 + text.size();
        return true;
    };
    bool found = false;
    switch (p_[1]) {
    case 'n': found = take("name\":", Field::Name); break;
    case 'a': found = take("asize\":", Field::ApparentSize); break;
    case 'd': found = take("dsize\":", Field::AllocatedSize); break;
    case 'm': found = take("mode\":", Field::Mode) || take("mtime\":", Field::ModifiedTime); break;
    case 'u': found = take("uid\":", Field::User); break;
    case 'g': found = take("gid\":", Field::Group); break;
    default: break;
    }
    if (!found) {
        std::string_view text;
        if (!readString(text, textBuffer_)) return false;
        const auto *const known = std::ranges::find(kKnown, text, &Known::name);
        field = known != kKnown.end() ? known->field : Field::Unknown;
        if (field >= Field::ContinuedMount && !hasExtensions_) field = Field::Unknown;
    }
    if (field != Field::Unknown) {
        const uint32_t bit = 1u << static_cast<uint32_t>(field);
        if ((seenFields_ & bit) != 0) return fail(syntaxError_, start);
        seenFields_ |= bit;
    }
    return found || expect(':');
}

bool JsonReader::readField(Field field) {
    uint64_t number = 0;
    std::string_view text;
    const auto readInto = [&](auto &out, uint64_t max) {
        if (!readInteger(number, max)) return false;
        out = static_cast<std::remove_reference_t<decltype(out)>>(number);
        return true;
    };
    switch (field) {
    case Field::Name:
        if (!readString(item_.name, nameBuffer_)) return false;
        nameInChunk_ = item_.name.data() != nameBuffer_.data();
        return true;
    case Field::ApparentSize: return readInto(item_.apparentSize, kMaxSize);
    case Field::AllocatedSize: return readInto(item_.allocatedSize, kMaxSize);
    case Field::Device:
        if (!readInteger(number, kMaxU64)) return false;
        item_.device = number;
        return true;
    case Field::Inode: return readInto(item_.inode, kMaxU64);
    case Field::Mode: return readInto(item_.mode, kMaxU16);
    case Field::ModifiedTime:
        if (!readTime(number)) return false;
        item_.modifiedMinutes = static_cast<uint32_t>(std::min(number / 60, kMaxU32));
        return true;
    case Field::HardLink: return readBool(item_.isHardLink);
    case Field::HardLinkCount: return readInto(item_.hardLinks, kMaxU32);
    case Field::User:
    case Field::Group: return readInteger(number, kMaxU32); // not kept
    case Field::NotRegular: return readBool(item_.notRegular);
    case Field::ReadError: return readBool(item_.readError);
    case Field::Excluded:
        if (!readString(text, textBuffer_)) return false;
        item_.excluded = excludedFrom(text);
        return true;
    case Field::ContinuedMount: return readBool(item_.continuedMount);
    case Field::Problem:
        if (!readString(text, textBuffer_)) return false;
        item_.problem = problemFrom(text);
        return true;
    case Field::ErrorNumber:
        if (*p_ == '0') return fail(syntaxError_, p_);
        return readInto(item_.scanErrno, kMaxU16);
    case Field::TypeHint:
        if (!readString(text, textBuffer_)) return false;
        item_.typeHint = typeHintFrom(text);
        return true;
    case Field::HexName:
        if (!readString(text, textBuffer_)) return false;
        hexName_ = text;
        return true;
    case Field::Unknown: break;
    }
    return skipValue();
}

// Replaces a name like [bytes-ff] by the bytes in ld_name_hex. Returns false if the two fields do not match.
bool JsonReader::decodeName(bool isRoot) {
    std::string_view shown = item_.name;
    const std::string_view prefix = isRoot ? "/[bytes-" : "[bytes-";
    if (!shown.starts_with(prefix) || !shown.ends_with(']')) return false;
    shown.remove_prefix(prefix.size());
    shown.remove_suffix(1);
    if (shown != hexName_ || shown.size() % 2 != 0) return false;
    if (shown.find_first_not_of("0123456789abcdef") != std::string_view::npos) return false;

    std::string bytes;
    bytes.reserve(hexName_.size() / 2);
    for (size_t i = 0; i < hexName_.size(); i += 2)
        bytes += static_cast<char>(hexDigit(hexName_[i]) * 16 + hexDigit(hexName_[i + 1]));
    nameBuffer_ = std::move(bytes);
    item_.name = nameBuffer_;
    return true;
}

} // namespace ldirstat::detail
