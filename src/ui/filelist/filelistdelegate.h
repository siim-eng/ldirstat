#pragma once

#include <QStyledItemDelegate>

#include <vector>

namespace ldirstat {

class FileListModel;

// Paints the Name and Folder cells of the File List with a tint behind the text that the published
// query matched (docs/research/file-filter-ranking.md §c.5). The spans come from classifyFileRow on the
// cell being painted, so only visible rows are classified, against the query of the shown snapshot.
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
