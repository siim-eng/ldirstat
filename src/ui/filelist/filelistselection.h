#pragma once

#include <QBitArray>
#include <QItemSelectionModel>

#include <optional>

#include "filelistsnapshot.h"

class QTableView;

namespace ldirstat {

class FileListModel;

// A sort or a change to Best matches resets the model. Only file rows survive that reset.
struct FileListViewState {
    struct Position {
        std::optional<uint32_t> file;
        bool inStrip = false;
    };
    Position current;
    int column = 0;
    Position top;
    int verticalScroll = 0;
    int horizontalScroll = 0;
    bool all = false;
    uint32_t firstFile = 0;
    QBitArray selected;
};

class FileListSelection final : public QItemSelectionModel {
public:
    FileListSelection(FileListModel &model, QTableView *table);

    using QItemSelectionModel::select;
    void select(const QItemSelection &ranges, SelectionFlags command) override;
    void selectAll();
    // Selects the gaps between the selected blocks. Qt's Toggle is quadratic in the block count.
    void invert();

    int count() const { return count_; }
    FileListSize size() const { return size_; }
    // Main list only, in displayed order.
    QItemSelection mainSelection() const;

    FileListViewState save(FileIndex::RowRange files) const;
    void restore(const FileListViewState &state);

private:
    void updateTotals(const QItemSelection &added, const QItemSelection &removed);

    FileListModel &files_;
    QTableView *table_;
    int count_ = 0;
    FileListSize size_;
};

} // namespace ldirstat
