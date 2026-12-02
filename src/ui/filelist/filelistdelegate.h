#pragma once

#include <QStyledItemDelegate>

#include <vector>

namespace ldirstat {

class FileListModel;

// Highlights Name and Folder matches as cells are painted, using the displayed snapshot's query.
class FileListDelegate : public QStyledItemDelegate {
    Q_OBJECT

public:
    FileListDelegate(const FileListModel *model, QObject *parent);

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;

private:
    struct Range {
        int begin; // UTF-16 positions in the cell text
        int end;
    };

    // Sorted, non-overlapping ranges of the cell's text to tint; empty when nothing matched in it.
    std::vector<Range> highlights(const QModelIndex &index) const;
    void paintHighlighted(QPainter *painter, QStyleOptionViewItem option, const std::vector<Range> &ranges) const;

    const FileListModel *model_;
};

} // namespace ldirstat
