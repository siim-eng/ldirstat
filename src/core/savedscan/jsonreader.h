#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "savedscan.h"
#include "treebuilder.h"

namespace ldirstat::detail {

// A piece of the document. The reader writes to the space around it.
struct TextChunk {
    static constexpr size_t kHeadroom = size_t{64} << 10; // for a token cut by the end of a chunk, so also its largest size
    static constexpr size_t kTailroom = 16;               // zeros, so that the comparison with a short key needs no bounds check

    char *data = nullptr; // with kHeadroom bytes before it and kTailroom bytes after the text
    size_t size = 0;
};

// Reads an export of LDirStat, ncdu or gdu (ncdu JSON export format 1.x) into a TreeBuilder. Accepts any valid JSON
// around the known fields. Bytes from 0x80 pass through unchecked, because ncdu writes names as raw bytes.
// Uses no recursion, and its memory does not depend on the size of the document.
class JsonReader {
public:
    // Provides the next piece of the document. Size 0 means the end. The previous piece is no longer used.
    using Source = std::function<SavedScanError(TextChunk &chunk)>;

    // `tree` must outlive the reader.
    JsonReader(Source source, TreeBuilder &tree);

    // Reads the whole document. Errors of the source and of the tree are returned too.
    // Can throw std::bad_alloc.
    SavedScanError read();

    // Valid after read(). hasForeignEstimates is not set.
    const SavedScanInfo &info() const { return info_; }
    // True if the file has the ld_* fields, so LDirStat wrote it.
    bool hasExtensions() const { return hasExtensions_; }

private:
    using Kind = SavedScanError::Kind;
    enum class Field : uint8_t;

    // The functions that return bool return false after an error, which is then in error_.
    bool fail(Kind kind, uint64_t offset);
    bool fail(Kind kind, const char *at) { return fail(kind, offsetOf(at)); }
    bool unexpected();
    uint64_t offsetOf(const char *at) const { return textRead_ - static_cast<uint64_t>(end_ - at); }

    bool refill();
    bool ensure(size_t size);
    char skipSpace();
    bool expect(char c);
    bool nextMember(char close, bool &done);

    bool readString(std::string_view &out, std::string &buffer);
    bool unescape(std::string_view &text, std::string &buffer);
    char *scanNumber();
    bool readSmallInteger(uint64_t &out);
    bool readInteger(uint64_t &out, uint64_t max);
    bool readTime(uint64_t &seconds);
    bool readLiteral(std::string_view word);
    bool readBool(bool &out);
    bool skipString();
    bool skipKey();
    bool skipValue();

    bool readPrologue();
    bool readMetadata();
    bool readTree();
    bool readItem(bool isDirectory);
    bool readKey(Field &field);
    bool readField(Field field);
    bool decodeName(bool isRoot);

    Source source_;
    TreeBuilder &tree_;
    SavedScanInfo info_;
    bool hasExtensions_ = false;

    // The unread part of the current chunk. *end_ is 0, which no token can contain.
    char *p_ = nullptr;
    char *end_ = nullptr;
    uint64_t textRead_ = 0; // offset of end_ in the document
    bool atEnd_ = false;
    std::string carry_;

    ScanItem item_;
    uint32_t seenFields_ = 0;
    bool nameInChunk_ = false; // item_.name points into the current chunk
    std::string nameBuffer_;
    std::string hexName_;
    std::string textBuffer_;
    std::vector<bool> nesting_; // open values in skipValue(), true for an object

    Kind syntaxError_ = Kind::NotAScan; // Damaged after the start of the document
    SavedScanError error_;
};

} // namespace ldirstat::detail
