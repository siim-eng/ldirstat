#include "filelistsnapshot.h"

#include "filelist/filestrip.h"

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
    if (!ranking) return;
    strip = selectStrip(*ranking, request);
    if (!stripVisible(*ranking, *rows, strip)) strip.clear();
}

} // namespace ldirstat
