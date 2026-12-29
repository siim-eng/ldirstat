#pragma once

#include <QAbstractTableModel>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "direntrystore.h"
#include "filelist/fileindex.h"
#include "filelistrowmap.h"
#include "filelistsnapshot.h"
#include "namestore.h"
#include "scaninfo.h"

namespace ldirstat {

// Table over a published File List result (FileListSnapshot): one row per file row of the shared
// FileIndex, plus the strip and its section rows when the snapshot has a strip (FileListRowMap). Cells
// are read from the stores on demand, so only the visible rows are formatted.
class FileListModel : public QAbstractTableModel {
    Q_OBJECT

public:
    // In the order of the sections. A saved scan has no Owner and Group sections, because files do not contain owners
    // that are valid on this computer.
    enum Column : uint8_t {
        NameColumn,
        FolderColumn,
        SizeColumn,
        ModifiedColumn,
        LinksColumn,
        OwnerColumn,
        GroupColumn,
        PermissionsColumn,
        ColumnCount
    };

    FileListModel(const DirEntryStore &entries, const NameStore &names, const ScanInfo &scan, QObject *parent = nullptr);

    bool hasOwners() const { return hasOwners_; }
    // Not for Owner and Group without hasOwners().
    int sectionOf(Column column) const;

    // Header click to core order and back. None maps to Size.
    SortKey sortKeyFor(int section) const;
    int sectionFor(SortKey key) const;

    // Sets the index and the window root (a directory index in it) and clears the rows.
    void setSource(std::shared_ptr<const FileIndex> index, uint32_t rootDir);
    // Publishes a new result (model reset).
    void setSnapshot(std::shared_ptr<const FileListSnapshot> snapshot);
    // Drops the result and the index; the model then never touches the stores again.
    void clear();

    // Never null.
    const std::shared_ptr<const FileListSnapshot> &snapshot() const { return snapshot_; }
    const FileListRowMap &rowMap() const { return rowMap_; }

    // The file row (of the index) at a view row; nullopt for a section row or out of range.
    std::optional<uint32_t> fileRowAt(int viewRow) const;
    const DirEntry &fileEntry(uint32_t fileRow) const { return entries_[index_->fileRef(fileRow)]; }
    // The Folder and Name cells of a file row as UTF-8 bytes, for highlighting.
    std::string folderPathUtf8(uint32_t fileRow) const;
    std::string_view fileName(uint32_t fileRow) const;

    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

private:
    int columnAt(int section) const; // a Column if the section exists
    QVariant fileData(uint32_t fileRow, int column, int role) const;
    QVariant sectionData(FileListRowMap::Kind kind, int column, int role) const;

    const DirEntryStore &entries_;
    const NameStore &names_;
    const ScanInfo &scan_;
    const bool hasOwners_; // of the scan at construction, so the number of columns never changes
    std::shared_ptr<const FileIndex> index_;
    EntryRef rootRef_ = kNoEntry;
    std::shared_ptr<const FileListSnapshot> snapshot_;
    FileListRowMap rowMap_;
};

} // namespace ldirstat
