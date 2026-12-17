#include "modifiedtimehistogram.h"

#include <algorithm>
#include <vector>

namespace ldirstat {

namespace {

ModifiedTimeHistogram makeEmptyHistogram(uint32_t startMinutes, uint32_t endMinutes) {
    ModifiedTimeHistogram bins{};
    const uint64_t range = endMinutes > startMinutes ? static_cast<uint64_t>(endMinutes - startMinutes) : 0;
    const uint64_t binCount = bins.size();
    auto binStart = [startMinutes, range, binCount](size_t index) {
        return static_cast<uint64_t>(startMinutes) + (range * static_cast<uint64_t>(index) + binCount - 1) / binCount;
    };

    for (size_t i = 0; i < bins.size(); ++i) {
        ModifiedTimeHistogramBin &bin = bins[i];
        const uint64_t first = binStart(i);
        const uint64_t stop = i + 1 < bins.size() ? binStart(i + 1) : static_cast<uint64_t>(endMinutes) + 1;
        if (first < stop) {
            bin.hasMinutes = true;
            bin.startMinutes = static_cast<uint32_t>(first);
            bin.endMinutes = static_cast<uint32_t>(stop - 1);
        }

        for (size_t categoryIndex = 0; categoryIndex < bin.categories.size(); ++categoryIndex) {
            bin.categories[categoryIndex].category = static_cast<FileCategory>(categoryIndex);
        }
    }

    return bins;
}

size_t binIndexFor(uint32_t modifiedMinutes, uint32_t startMinutes, uint32_t endMinutes) {
    if (endMinutes <= startMinutes) return kModifiedTimeHistogramBinCount - 1;
    if (modifiedMinutes <= startMinutes) return 0;
    if (modifiedMinutes >= endMinutes) return kModifiedTimeHistogramBinCount - 1;

    const uint64_t range = static_cast<uint64_t>(endMinutes - startMinutes);

    const uint64_t offset = static_cast<uint64_t>(modifiedMinutes - startMinutes);
    const uint64_t index = (offset * kModifiedTimeHistogramBinCount) / range;
    return std::min<size_t>(kModifiedTimeHistogramBinCount - 1, static_cast<size_t>(index));
}

} // namespace

ModifiedTimeHistogramBounds ModifiedTimeHistogramBuilder::bounds(EntryRef root) const {
    ModifiedTimeHistogramBounds result;

    forEachFile(root, [&result](const DirEntry &entry) {
        const uint32_t modifiedMinutes = entry.modifiedMinutes();
        if (modifiedMinutes == 0) return;

        if (!result.hasKnownFiles) {
            result.earliestMinutes = modifiedMinutes;
            result.latestMinutes = modifiedMinutes;
            result.hasKnownFiles = true;
            return;
        }

        result.earliestMinutes = std::min(result.earliestMinutes, modifiedMinutes);
        result.latestMinutes = std::max(result.latestMinutes, modifiedMinutes);
    });

    return result;
}

ModifiedTimeHistogram ModifiedTimeHistogramBuilder::build(EntryRef root, uint32_t startMinutes, uint32_t endMinutes) const {
    if (endMinutes < startMinutes) endMinutes = startMinutes;

    auto bins = makeEmptyHistogram(startMinutes, endMinutes);

    forEachFile(root, [&bins, startMinutes, endMinutes](const DirEntry &entry) {
        const uint32_t modifiedMinutes = entry.modifiedMinutes();
        if (modifiedMinutes == 0 || modifiedMinutes < startMinutes || modifiedMinutes > endMinutes) return;

        ModifiedTimeHistogramBin &bin = bins[binIndexFor(modifiedMinutes, startMinutes, endMinutes)];
        const uint64_t fileSize = layoutSizeOf(entry);
        const size_t categoryIndex = FileCategorizer::categoryIndex(FileCategorizer::categoryForType(entry.fileType));

        ++bin.fileCount;
        bin.totalSize += fileSize;
        ++bin.categories[categoryIndex].count;
        bin.categories[categoryIndex].totalSize += fileSize;
    });

    return bins;
}

template<typename Visitor> void ModifiedTimeHistogramBuilder::forEachFile(EntryRef root, Visitor &&visit) const {
    if (!root.valid()) return;

    const DirEntry &rootEntry = entryStore_[root];
    if (rootEntry.isFile()) {
        visit(rootEntry);
        return;
    }

    std::vector<EntryRef> stack;
    stack.reserve(256);
    stack.push_back(root);

    EntryRef child = rootEntry.firstChild;
    bool dirPopped = false;
    while (!stack.empty() && child.valid()) {
        const DirEntry &entry = entryStore_[child];
        if (entry.isDir() && entry.childCount > 0 && !dirPopped) {
            stack.push_back(child);
            child = entry.firstChild;
            continue;
        }

        if (entry.isFile()) visit(entry);

        dirPopped = false;
        child = entry.nextSibling;
        if (!child.valid()) {
            child = stack.back();
            stack.pop_back();
            dirPopped = true;
        }
    }
}

} // namespace ldirstat
