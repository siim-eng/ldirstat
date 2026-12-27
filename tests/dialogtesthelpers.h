#pragma once

#include "doctest/doctest.h"

#include "direntrystore.h"
#include "filecategorizer.h"
#include "filelist/filelistwindow.h"
#include "namestore.h"
#include "scanerrors.h"
#include "scaninfo.h"

#include <QApplication>
#include <QCoreApplication>
#include <QLabel>
#include <QString>
#include <QTableView>

#include <chrono>
#include <cstdint>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace ldirstat::test {

struct DialogTestTree {
    DirEntryStore entries;
    NameStore names;
    ScanInfo scan;
    DirEntryStore::AppendCursor entryCursor;
    NameStore::AppendCursor nameCursor;
    std::unordered_map<uint32_t, EntryRef> lastChild;
    EntryRef root;

    explicit DialogTestTree(std::string_view rootName) {
        entryCursor = entries.allocateAppendCursor();
        nameCursor = names.allocateAppendCursor();
        root = add(kNoEntry, rootName, EntryType::Directory);
        scan.replace(ScanInfo::Origin::Live);
    }

    EntryRef add(EntryRef parent, std::string_view name, EntryType type) {
        const EntryRef ref = entries.add(entryCursor);
        REQUIRE(ref.valid());
        DirEntry &entry = entries[ref];
        entry.type = type;
        entry.name = names.add(nameCursor, name);
        entry.parent = parent;
        if (!parent.valid()) return ref;
        DirEntry &parentEntry = entries[parent];
        const auto it = lastChild.find(parent.value);
        if (it == lastChild.end())
            parentEntry.firstChild = ref;
        else
            entries[it->second].nextSibling = ref;
        lastChild[parent.value] = ref;
        ++parentEntry.childCount;
        return ref;
    }

    EntryRef dir(EntryRef parent, std::string_view name) { return add(parent, name, EntryType::Directory); }

    EntryRef file(EntryRef parent,
                  std::string_view name,
                  uint64_t size,
                  uint32_t modifiedMinutes,
                  EntryType type = EntryType::File) {
        const EntryRef ref = add(parent, name, type);
        DirEntry &entry = entries[ref];
        entry.allocatedSize = size;
        entry.apparentSize = size;
        entry.hardLinks = type == EntryType::File ? 1 : 0;
        entry.setModifiedMinutes(modifiedMinutes);
        if (type == EntryType::File) entry.fileType = FileCategorizer::categorize(name);
        return ref;
    }

    EntryRef file(EntryRef parent, std::string_view name, uint64_t size, EntryType type = EntryType::File) {
        return file(parent, name, size, 0, type);
    }
};

inline bool hasCoverageWarning(const QWidget &window) {
    for (const auto *label : window.findChildren<QLabel *>()) {
        if (label->text() == coverageWarning()) return true;
    }
    return false;
}

inline FileListWindow *findOpenFileListWindow() {
    for (QWidget *widget : QApplication::topLevelWidgets()) {
        if (auto *window = qobject_cast<FileListWindow *>(widget); window && window->isVisible()) return window;
    }
    return nullptr;
}

inline QString waitForPublishedResult(FileListWindow *window) {
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table != nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        for (const QLabel *label : window->findChildren<const QLabel *>()) {
            if (label->text().contains(QStringLiteral("shown"))) return label->text();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    FAIL("Timed out waiting for FileListWindow to publish results");
    return {};
}

} // namespace ldirstat::test
