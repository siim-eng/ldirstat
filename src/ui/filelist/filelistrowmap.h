#pragma once

#include <cstddef>
#include <cstdint>

namespace ldirstat {

// View rows of the File List table. Without a strip they are the main rows, one to one. With a strip of
// s rows (docs/research/file-filter-ranking.md §c.5):
//   0          section row "Best name matches"
//   1 .. s     the strip: copies of main rows
//   s + 1      section row "All N matches · <order>"
//   s + 2 ..   the main rows
class FileListRowMap {
public:
    enum class Kind : uint8_t {
        StripSection,
        Strip,
        MainSection,
        Main,
    };

    struct Row {
        Kind kind;
        size_t index; // into the strip or the main rows; 0 for a section row

        bool isSection() const { return kind == Kind::StripSection || kind == Kind::MainSection; }
    };

    FileListRowMap() = default;
    FileListRowMap(size_t stripSize, size_t mainSize)
        : stripSize_(stripSize),
          mainSize_(mainSize) {}

    bool hasSections() const { return stripSize_ != 0; }
    size_t size() const { return hasSections() ? stripSize_ + 2 + mainSize_ : mainSize_; }
    // Only with hasSections().
    static constexpr size_t stripSectionRow() { return 0; }
    size_t mainSectionRow() const { return stripSize_ + 1; }

    Row at(size_t viewRow) const {
        if (!hasSections()) return {Kind::Main, viewRow};
        if (viewRow == stripSectionRow()) return {Kind::StripSection, 0};
        if (viewRow < mainSectionRow()) return {Kind::Strip, viewRow - 1};
        if (viewRow == mainSectionRow()) return {Kind::MainSection, 0};
        return {Kind::Main, viewRow - mainSectionRow() - 1};
    }

private:
    size_t stripSize_ = 0;
    size_t mainSize_ = 0;
};

} // namespace ldirstat
