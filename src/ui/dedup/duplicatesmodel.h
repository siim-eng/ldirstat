#pragma once

#include <QAbstractItemModel>

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "dedup/duplicatefinder.h"
#include "direntrystore.h"
#include "fileremoval.h"
#include "namestore.h"

namespace ldirstat {

// Duplicate groups with their files as children. Files are ticked for removal, and at least one file of
// each group always stays unticked. Names are read from the stores when a row is painted.
class DuplicatesModel : public QAbstractItemModel {
    Q_OBJECT

public:
    enum Column {
        NameColumn,
        FolderColumn,
        SizeColumn,
        CopiesColumn,
        SavingsColumn,
        ModifiedColumn,
        ColumnCount,
    };

    enum class Keep : uint8_t {
        Newest,
        Oldest,
        ShortestPath,
    };

    // Folders are shown relative to `root`.
    DuplicatesModel(const DirEntryStore &entries, const NameStore &names, EntryRef root, QObject *parent = nullptr);

    void setResult(DedupResult result);
    void clear() { setResult({}); }
    const DedupResult &result() const { return result_; }
    uint64_t reclaimableBytes() const { return reclaimable_; }

    // Group rows show no single folder or time, so those columns do not sort.
    static bool isSortable(int column);
    int sortColumn() const { return sortColumn_; }
    Qt::SortOrder sortOrder() const { return sortOrder_; }
    // Orders the groups, also those of later results. Files keep their order within a group.
    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;

    // kNoEntry for a group row.
    EntryRef fileAt(const QModelIndex &index) const;

    // Ticks every copy but one in each group. Hard links to the kept copy stay unticked.
    void tickAllBut(Keep keep);
    // Adds the files below `folder` to the ticked ones. Returns how many groups needed one of them to stay.
    size_t tickFolder(EntryRef folder);
    void clearTicks();
    // While locked, setData() refuses changes. A running removal has already taken its files.
    void setTicksLocked(bool locked) { ticksLocked_ = locked; }
    size_t tickedCount() const { return tickedCount_; }
    // Upper bound. A copy counts once all its links are ticked and none exists outside the results.
    uint64_t tickedBytes() const { return tickedBytes_; }
    std::vector<EntryRef> tickedFiles() const;
    // Every file of the groups with a ticked file.
    std::vector<DuplicateCheck> removalChecks() const;

    // Drops removed files and groups without duplicates left, and takes over refreshed link data.
    void applyRemoval(std::span<const EntryRef> removed, std::span<const DuplicateCheck> checks);

    QModelIndex index(int row, int column, const QModelIndex &parent = {}) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    bool setData(const QModelIndex &index, const QVariant &value, int role = Qt::EditRole) override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;

signals:
    // Many rows can change at once, so views repaint on this signal instead of dataChanged().
    void ticksChanged();
    void lastFileKept();

private:
    std::span<const DuplicateFile> filesOf(const DuplicateGroup &group) const {
        return std::span(result_.files).subspan(group.firstFile, group.fileCount);
    }
    std::string_view nameOf(const DuplicateGroup &group) const;
    void sortGroups();
    uint32_t tickedIn(const DuplicateGroup &group) const;
    uint64_t tickedBytesIn(const DuplicateGroup &group) const;
    uint32_t keptCopy(const DuplicateGroup &group, Keep keep) const;
    void ticksReplaced();
    QString relativeFolder(EntryRef dir) const;
    QVariant groupData(const DuplicateGroup &group, int column, int role) const;
    QVariant fileData(const DuplicateGroup &group, uint32_t file, int column, int role) const;

    const DirEntryStore &entries_;
    const NameStore &names_;
    const EntryRef root_;
    DedupResult result_;
    std::vector<uint8_t> ticked_; // parallel to result_.files
    bool ticksLocked_ = false;
    size_t tickedCount_ = 0;
    uint64_t tickedBytes_ = 0;
    uint64_t reclaimable_ = 0;
    int sortColumn_ = SavingsColumn;
    Qt::SortOrder sortOrder_ = Qt::DescendingOrder;
};

} // namespace ldirstat
