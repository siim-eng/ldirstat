#include "filelistdelegate.h"

#include "filelist/filematch.h"
#include "filelistmodel.h"

#include <QApplication>
#include <QFontMetrics>
#include <QPainter>
#include <QTextOption>

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

namespace ldirstat {

namespace {

const QColor kTint(255, 190, 0, 110); // amber, readable on light and dark rows

// UTF-16 code units in text[0, bytes) of UTF-8 text: one per sequence, two for a 4-byte sequence.
int utf16Units(std::string_view text, size_t bytes) {
    int units = 0;
    for (size_t i = 0; i < std::min(bytes, text.size()); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if ((c & 0xC0u) != 0x80u) units += c >= 0xF0u ? 2 : 1;
    }
    return units;
}

} // namespace

FileListDelegate::FileListDelegate(const FileListModel *model, QObject *parent)
    : QStyledItemDelegate(parent),
      model_(model) {}

void FileListDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const {
    const std::vector<Range> ranges = highlights(index);
    if (ranges.empty()) {
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);
    paintHighlighted(painter, opt, ranges);
}

std::vector<FileListDelegate::Range> FileListDelegate::highlights(const QModelIndex &index) const {
    const FileQuery &query = *model_->snapshot()->query;
    const bool nameCell = index.column() == FileListModel::NameColumn;
    if (query.empty() || (!nameCell && index.column() != FileListModel::FolderColumn)) return {};
    const bool filenameOnly = query.scope == TextScope::FileName;
    if (filenameOnly && !nameCell) return {};
    const std::optional<uint32_t> row = model_->fileRowAt(index.row());
    if (!row) return {};

    const std::string folder = filenameOnly ? std::string{} : model_->folderPathUtf8(*row);
    const std::string_view name = model_->fileName(*row);
    std::array<TermHit, kMaxTextTerms> hits{};
    classifyFileRow(query, folder, name, hits);

    // Spans are byte offsets in folder + "/" + name; the cell is one part of it.
    const std::string_view cell = nameCell ? name : std::string_view(folder);
    const size_t cellBegin = nameCell && !folder.empty() ? folder.size() + 1 : 0;
    std::vector<Range> ranges;
    auto add = [&](ByteSpan span) {
        const size_t begin = std::max<size_t>(span.begin, cellBegin);
        const size_t end = std::min<size_t>(span.end, cellBegin + cell.size());
        if (begin < end) ranges.push_back({utf16Units(cell, begin - cellBegin), utf16Units(cell, end - cellBegin)});
    };
    for (const TermHit &hit : hits) {
        add(hit.name);
        add(hit.folder);
    }

    std::sort(ranges.begin(), ranges.end(), [](const Range &a, const Range &b) { return a.begin < b.begin; });
    std::vector<Range> merged;
    for (const Range &range : ranges) {
        if (!merged.empty() && range.begin <= merged.back().end)
            merged.back().end = std::max(merged.back().end, range.end);
        else
            merged.push_back(range);
    }
    return merged;
}

// Draws the item without its text, then the tints, then the text, the way QCommonStyle lays out item text.
void FileListDelegate::paintHighlighted(QPainter *painter, QStyleOptionViewItem option, const std::vector<Range> &ranges) const {
    const QWidget *widget = option.widget;
    const QStyle *style = widget ? widget->style() : QApplication::style();
    const int margin = style->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, widget) + 1;
    const QRect textRect = style->subElementRect(QStyle::SE_ItemViewItemText, &option, widget).adjusted(margin, 0, -margin, 0);
    const QString text = option.text;
    option.text.clear();
    style->drawControl(QStyle::CE_ItemViewItem, &option, painter, widget); // background, selection, focus

    const QFontMetrics metrics(option.font);
    const QString shown = metrics.elidedText(text, option.textElideMode, textRect.width());
    // Elided on the right, the shown text is a prefix of the text plus "…"; other elide modes get no tint.
    qsizetype visible = shown.size();
    if (shown != text) visible = option.textElideMode == Qt::ElideRight ? shown.size() - 1 : 0;

    painter->save();
    painter->setClipRect(textRect);
    const QRect line =
        QStyle::alignedRect(option.direction, option.displayAlignment, QSize(textRect.width(), metrics.height()), textRect);
    for (const Range &range : ranges) {
        const qsizetype begin = std::min<qsizetype>(range.begin, visible);
        const qsizetype end = std::min<qsizetype>(range.end, visible);
        if (begin >= end) continue;
        const int x = metrics.horizontalAdvance(shown.left(begin));
        const int width = metrics.horizontalAdvance(shown.mid(begin, end - begin));
        painter->fillRect(QRect(line.left() + x, line.top(), width, line.height()), kTint);
    }

    QPalette::ColorGroup group = (option.state & QStyle::State_Enabled) ? QPalette::Normal : QPalette::Disabled;
    if (group == QPalette::Normal && !(option.state & QStyle::State_Active)) group = QPalette::Inactive;
    const bool selected = (option.state & QStyle::State_Selected) != 0;
    painter->setPen(option.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text));
    painter->setFont(option.font);
    QTextOption textOption(option.displayAlignment);
    textOption.setWrapMode(QTextOption::NoWrap);
    painter->drawText(QRectF(textRect), shown, textOption);
    painter->restore();
}

} // namespace ldirstat
