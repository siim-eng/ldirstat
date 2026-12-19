#include "filelistsnapshot.h"

#include "filelist/filestrip.h"

#include <algorithm>

namespace ldirstat {

std::shared_ptr<const FileListSnapshot> FileListSnapshot::empty() {
    static const std::shared_ptr<const FileListSnapshot> snapshot = [] {
        auto empty = std::make_shared<FileListSnapshot>();
        empty->rows = std::make_shared<const std::vector<uint32_t>>();
        empty->query = std::make_shared<const FileQuery>();
        return empty;
    }();
    return snapshot;
}

void FileListSnapshot::pickStrip(const QueryRequest &request) {
    strip.clear();
    stripPositions.clear();
    if (!ranking) return;
    strip = selectStrip(*ranking, request);
    if (!stripVisible(*ranking, *rows, strip)) strip.clear();
    // At most five contiguous searches on the worker. Mouse gestures never scan the result for a copy.
    for (const uint32_t file : strip) {
        if (request.cancel.cancelled()) return;
        stripPositions.push_back(static_cast<uint32_t>(std::ranges::find(*rows, file) - rows->begin()));
    }
}

} // namespace ldirstat
