#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>
#include <vector>

#include <sys/types.h>

#include "direntrystore.h"

// Tree rules shared by live scans and loaded scan files.

namespace ldirstat {

struct SortEntry {
    uint64_t size = 0;
    EntryRef ref;
};

// Relink a directory's children by allocatedSize (descending, stable for ties). `scratch` is reused between calls.
void sortDirectoryChildren(DirEntryStore &entryStore, EntryRef dirRef, std::vector<SortEntry> &scratch);

// Sort the children of every directory under `root`, including `root`. Workers each take one pre-assigned
// slice of the directories and are joined before this returns. When `stop` is set, the remaining
// directories keep their order.
void sortTreeBySize(DirEntryStore &entryStore, EntryRef root, int workerCount, const std::atomic<bool> &stop);

// Directories named "cache" or ".cache" start a cache subtree.
bool isCachePathComponent(std::string_view component);
bool pathContainsCacheComponent(std::string_view path);

// File type of a regular file: by name, then by the executable bits of `mode`, then by cache subtree.
// `mode` is 0 when it is unknown.
FileType classifyFile(std::string_view name, mode_t mode, bool inCacheSubtree);

// False if the type bits of the mode contradict the entry's type. A mode can have no type bits, for example after
// a failed stat. Scan files are neither written nor loaded with a contradiction.
bool modeMatchesType(const DirEntry &entry);

} // namespace ldirstat
