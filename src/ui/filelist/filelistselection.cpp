#include "filelistselection.h"

#include "filelistmodel.h"

#include <QScrollBar>
#include <QTableView>

#include <algorithm>

namespace ldirstat {

FileListSelection::FileListSelection(FileListModel &model, QTableView *table)
    : QItemSelectionModel(&model, table),
      files_(model),
      table_(table) {
    connect(this, &QItemSelectionModel::selectionChanged, this, &FileListSelection::updateTotals);
    // Qt clears selection silently on reset.
    connect(&files_, &QAbstractItemModel::modelReset, this, [this] {
        count_ = 0;
        size_ = {};
    });
}

void FileListSelection::selectAll() {
    if (files_.rowCount() == 0) return;
    select(QItemSelection(files_.index(0, 0), files_.index(files_.rowCount() - 1, FileListModel::ColumnCount - 1)),
           ClearAndSelect);
}

void FileListSelection::invert() {
    QItemSelection gaps;
    int next = static_cast<int>(files_.rowMap().mainStart());
    const auto gapTo = [&](int end) {
        if (next < end) gaps.select(files_.index(next, 0), files_.index(end - 1, FileListModel::ColumnCount - 1));
    };
    for (const auto &range : mainSelection()) {
        gapTo(range.top());
        next = range.bottom() + 1;
    }
    gapTo(files_.rowCount());
    // From an empty selection Qt skips comparing the old and new blocks.
    clearSelection();
    if (!gaps.isEmpty()) select(gaps, Select);
}

// Expand a gesture to both copies before Qt applies it, including during a drag or a Shift extension.
// Keep ranges disjoint so a Toggle touching both copies still toggles each exactly once.
void FileListSelection::select(const QItemSelection &ranges, SelectionFlags command) {
    const auto &positions = files_.snapshot()->stripPositions;
    if (positions.empty() || ranges.isEmpty()) {
        QItemSelectionModel::select(ranges, command);
        return;
    }

    const int first = static_cast<int>(files_.rowMap().mainStart());
    QItemSelection rows;
    auto append = [&](int top, int bottom) {
        rows.select(files_.index(top, 0), files_.index(bottom, FileListModel::ColumnCount - 1));
    };
    for (const auto &range : ranges) {
        if (range.bottom() >= first) append(std::max(first, range.top()), range.bottom());
    }
    const auto touches = [&](int row) {
        return std::ranges::any_of(ranges, [row](const auto &range) { return range.top() <= row && row <= range.bottom(); });
    };
    for (size_t i = 0; i < positions.size(); ++i) {
        const int strip = static_cast<int>(FileListRowMap::stripStart() + i);
        const int main = first + static_cast<int>(positions[i]);
        const bool inMain = touches(main);
        if (!inMain && !touches(strip)) continue;
        append(strip, strip);
        if (!inMain) append(main, main);
    }
    QItemSelectionModel::select(rows, command & ~Rows);
}

QItemSelection FileListSelection::mainSelection() const {
    QItemSelection ranges = selection();
    const int first = static_cast<int>(files_.rowMap().mainStart());
    ranges.removeIf([first](const auto &range) { return range.top() < first; });
    std::ranges::sort(ranges, {}, &QItemSelectionRange::top);
    return ranges;
}

void FileListSelection::updateTotals(const QItemSelection &added, const QItemSelection &removed) {
    const int first = static_cast<int>(files_.rowMap().mainStart());
    const auto countRows = [first](const QItemSelection &ranges) {
        int n = 0;
        for (const auto &range : ranges)
            if (range.top() >= first) n += range.height();
        return n;
    };
    const int plus = countRows(added);
    const int minus = countRows(removed);
    count_ += plus - minus;
    const auto &snapshot = *files_.snapshot();
    const int total = static_cast<int>(snapshot.rows->size());
    if (count_ == 0) {
        size_ = {};
    } else if (count_ == total) {
        size_ = snapshot.size;
    } else {
        const auto add = [&](const QItemSelection &ranges, FileListSize size) {
            for (const auto &range : ranges)
                for (int row = std::max(first, range.top()); row <= range.bottom(); ++row)
                    size.add(files_.fileEntry((*snapshot.rows)[row - first]));
            return size;
        };
        // Replacing a huge selection with a few rows is cheaper to count from scratch.
        size_ = count_ < plus + minus ? add(selection(), {}) : add(added, size_) - add(removed, {});
    }
}

FileListViewState FileListSelection::save(FileIndex::RowRange files) const {
    FileListViewState state;
    const auto position = [&](int row) {
        return FileListViewState::Position{files_.fileRowAt(row), row < static_cast<int>(files_.rowMap().mainStart())};
    };
    state.current = position(currentIndex().row());
    state.column = currentIndex().column();
    state.verticalScroll = table_->verticalScrollBar()->value();
    // Follow the top file only when the user has selected files and scrolled down.
    if (count_ > 0 && state.verticalScroll > 0) state.top = position(table_->rowAt(0));
    state.horizontalScroll = table_->horizontalScrollBar()->value();
    const auto &rows = *files_.snapshot()->rows;
    state.all = count_ != 0 && static_cast<size_t>(count_) == rows.size();
    if (!count_ || state.all) return state;

    state.firstFile = files.begin;
    state.selected.resize(files.size());
    const int first = static_cast<int>(files_.rowMap().mainStart());
    for (const auto &range : selection())
        for (int row = std::max(first, range.top()); row <= range.bottom(); ++row)
            state.selected.setBit(rows[row - first] - files.begin);
    return state;
}

// shortcut: after a sort a partial selection can split into one block per run, up to half the rows.
// Qt checks every block for each painted cell and compares blocks pairwise in Ctrl+Shift and Ctrl+drag
// merges: about 0.3 s per repaint at 100,000 blocks and 6.6 s for a Ctrl+Shift+click over 30,000.
void FileListSelection::restore(const FileListViewState &state) {
    const auto &snapshot = *files_.snapshot();
    const int first = static_cast<int>(files_.rowMap().mainStart());
    if (state.all) {
        selectAll();
    } else if (!state.selected.isEmpty()) {
        QItemSelection ranges;
        int start = -1;
        for (int row = first; row <= files_.rowCount(); ++row) {
            if (row < files_.rowCount() && state.selected.testBit((*snapshot.rows)[row - first] - state.firstFile)) {
                if (start < 0) start = row;
            } else if (start >= 0) {
                ranges.select(files_.index(start, 0), files_.index(row - 1, FileListModel::ColumnCount - 1));
                start = -1;
            }
        }
        select(ranges, ClearAndSelect);
    }

    const auto locate = [&](FileListViewState::Position position) {
        if (!position.file) return -1;
        if (position.inStrip) {
            const auto it = std::ranges::find(snapshot.strip, *position.file);
            if (it != snapshot.strip.end())
                return static_cast<int>(FileListRowMap::stripStart()) + static_cast<int>(it - snapshot.strip.begin());
        }
        const auto it = std::ranges::find(*snapshot.rows, *position.file);
        return it == snapshot.rows->end() ? -1 : first + static_cast<int>(it - snapshot.rows->begin());
    };
    setCurrentIndex(files_.index(locate(state.current), state.column), NoUpdate);
    const int top = locate(state.top);
    if (top < 0)
        table_->verticalScrollBar()->setValue(state.verticalScroll);
    else
        table_->scrollTo(files_.index(top, 0), QAbstractItemView::PositionAtTop);
    table_->horizontalScrollBar()->setValue(state.horizontalScroll);
}

} // namespace ldirstat
