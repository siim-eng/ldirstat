#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stop_token>
#include <string_view>
#include <utility>
#include <vector>

#include "direntrystore.h"
#include "namestore.h"

namespace ldirstat {
struct SavedScanInfo;
}

namespace ldirstat::detail {

// Cuts the document into ranges of about 8,192 entries. Returns the first entry of every range, in document
// order. A range ends where the next one starts, which can be inside a directory. After a stop request, the
// result is incomplete.
std::vector<EntryRef> splitTree(const DirEntryStore &entries, EntryRef root, const std::stop_token &stop);

// Writes ranges of the JSON document. The ranges joined in order are the whole document.
class JsonWriter {
public:
    // Receives text that ends just before an item or at the end of the document, and the number of entries in
    // it. Returns false to stop.
    using Output = std::function<bool(std::string_view text, uint64_t entryCount)>;

    enum class Result : uint8_t {
        Ok,
        Stopped,      // by the output or a stop request
        InvalidEntry, // the reader would reject the file
    };

    // The arguments must outlive the writer.
    JsonWriter(const DirEntryStore &entries,
               const NameStore &names,
               EntryRef root,
               std::span<const std::pair<EntryRef, uint64_t>> devices,
               const SavedScanInfo &info,
               std::stop_token stop,
               Output output);

    // Writes the entries from `first` up to, but not including, `end`. kNoEntry as `end` is the end of the tree.
    // The first range also has the start of the document, and the last range its end.
    Result writeRange(EntryRef first, EntryRef end);

private:
    size_t used() const { return static_cast<size_t>(out_ - buffer_.get()); }
    void reserve(size_t size);
    bool flush();

    // The put functions need space from an earlier reserve().
    void put(char c) { *out_++ = c; }
    void put(std::string_view text);
    void putField(std::string_view key, uint64_t value);
    void putEscaped(std::string_view text);
    void putHex(std::string_view bytes);

    void writeHeader();
    void writeName(std::string_view name, bool isRoot);
    void writeProblem(const DirEntry &entry);
    Result writeEntry(EntryRef ref);

    const DirEntryStore &entries_;
    const NameStore &names_;
    EntryRef root_;
    std::span<const std::pair<EntryRef, uint64_t>> devices_;
    const SavedScanInfo &info_;
    std::stop_token stop_;
    Output output_;

    size_t capacity_ = 0;
    std::unique_ptr<char[]> buffer_;
    char *out_ = nullptr;
    uint64_t entryCount_ = 0; // entries in the buffer
};

} // namespace ldirstat::detail
