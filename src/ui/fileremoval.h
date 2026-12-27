#pragma once

#include "dedup/filehash.h"
#include "direntrystore.h"
#include "filesystem.h"
#include "namestore.h"
#include "scaninfo.h"

#include <QStringList>

#include <atomic>
#include <functional>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>

namespace ldirstat {

// One file of a duplicate group. Files of a group are adjacent and sorted by copy, and a group is listed
// completely.
struct DuplicateCheck {
    EntryRef ref;
    uint32_t group = 0;
    uint32_t copy = 0; // hard links in a group share a copy number
    uint32_t linkCount = 0;
    bool keep = false;           // not selected for removal
    uint64_t allocatedBytes = 0; // whole inode, not a hard-link share
    FileIdentity identity;
};

// Frozen, distinct targets in display order. Only refs are retained for the whole
// batch. The stores and the scan info are read-only from preparation through the worker join.
struct RemovalBatch {
    const DirEntryStore &entries;
    const NameStore &names;
    const ScanInfo &scan; // the current scan of the owner, not a copy
    EntryRef scanRoot;
    EntryRef fileRoot; // Find Files scope. Invalid for main-window selections, which may include directories.
    bool permanent = false;
    bool all = false;
    std::vector<EntryRef> targets;
    // When set, every target must be listed here. It is removed only while it is unchanged and a kept
    // file of its group is too. run() updates the identity and link count of links it leaves behind.
    std::vector<DuplicateCheck> duplicates{};

    size_t skipped = 0;
    QString prompt;
    std::vector<EntryRef> removed;
    size_t failed = 0;
    QStringList failures;
    QString error;
    std::atomic<int> processed{0};
    uint64_t preparedGeneration = 0; // of the scan, set only when prepare() has checked every target

    QString title() const;
    void prepare(const std::stop_token &stop, std::span<const std::pair<EntryRef, MountInfo>> mountInfos = {});
    using Trash = std::function<bool(const QString &)>;
    // Refuses a batch that was not completely prepared for the current scan, and any saved scan.
    void run(const std::stop_token &stop, const Trash &trash);
    QString report() const;
};

} // namespace ldirstat
