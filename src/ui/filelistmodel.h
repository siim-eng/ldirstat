#pragma once

#include <QAbstractTableModel>

#include <cstdint>
#include <memory>
#include <vector>

#include "direntrystore.h"
#include "fileindex.h"
#include "namestore.h"

namespace ldirstat {

// Table over a published File List result: one row per file row of the shared FileIndex. Cells are read
// from the stores on demand, so only the visible rows are formatted.
class FileListModel : public QAbstractTableModel {
    Q_OBJECT

public:
    enum Column : uint8_t {
        NameColumn,
        FolderColumn,
        SizeColumn,
        ModifiedColumn,
        LinksColumn,
        ColumnCount
    };

    FileListModel(const DirEntryStore &entries, const NameStore &names, QObject *parent = nullptr);

    // Sets the index and the window root (a directory index in it) and clears the rows.
    void setSource(std::shared_ptr<const FileIndex> index, uint32_t rootDir);
    // Publishes a new result (model reset). The rows are immutable, so a sort job can share them.
    void setRows(std::shared_ptr<const std::vector<uint32_t>> rows);
    // Drops the rows and the index; the model then never touches the stores again.
    void clear();

    // Never null.
    const std::shared_ptr<const std::vector<uint32_t>> &rows() const { return rows_; }

    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

private:
    QString folderPath(EntryRef file) const;

    const DirEntryStore &entries_;
    const NameStore &names_;
    std::shared_ptr<const FileIndex> index_;
    EntryRef rootRef_ = kNoEntry;
    std::shared_ptr<const std::vector<uint32_t>> rows_;
};

} // namespace ldirstat
