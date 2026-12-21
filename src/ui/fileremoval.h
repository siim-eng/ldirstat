#pragma once

#include "direntrystore.h"
#include "filesystem.h"
#include "namestore.h"

#include <QStringList>

#include <atomic>
#include <functional>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>

namespace ldirstat {

// Frozen, distinct targets in display order. Only refs are retained for the whole
// batch. The stores are read-only from preparation through the worker join.
struct RemovalBatch {
    const DirEntryStore &entries;
    const NameStore &names;
    EntryRef scanRoot;
    EntryRef fileRoot; // Find Files scope. Invalid for main-window selections, which may include directories.
    bool permanent = false;
    bool all = false;
    std::vector<EntryRef> targets;

    size_t skipped = 0;
    QString prompt;
    std::vector<EntryRef> removed;
    size_t failed = 0;
    QStringList failures;
    QString error;
    std::atomic<int> processed{0};

    QString title() const;
    void prepare(const std::stop_token &stop, std::span<const std::pair<EntryRef, MountInfo>> mountInfos = {});
    using Trash = std::function<bool(const QString &)>;
    void run(const std::stop_token &stop, const Trash &trash);
    QString report() const;
};

} // namespace ldirstat
