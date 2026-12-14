#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "filequeryrunner.h"

namespace ldirstat::detail {

// Both sorts write to a separate empty vector. False means its contents must be discarded.
bool sortRows(const QueryRequest &request, const std::vector<uint32_t> &rows, std::vector<uint32_t> &sorted);

bool sortDirsByName(const DirEntryStore &entries,
                    const NameStore &names,
                    std::span<const FileIndex::DirRow> dirs,
                    std::vector<uint32_t> &sorted,
                    CancelTicket cancel);

} // namespace ldirstat::detail
