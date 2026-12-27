#include "dirlistview.h"
#include "dirlistcolumn.h"

#include <QApplication>
#include <QFocusEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace ldirstat {

DirListView::DirListView(QWidget *parent)
    : QWidget(parent) {
    setFocusPolicy(Qt::StrongFocus);

    scrollArea_ = new QScrollArea(this);
    scrollArea_->setFocusPolicy(Qt::NoFocus);
    scrollArea_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scrollArea_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scrollArea_->setWidgetResizable(false);

    scrollContent_ = new QWidget();
    columnsLayout_ = new QHBoxLayout(scrollContent_);
    columnsLayout_->setContentsMargins(0, 0, 0, 0);
    columnsLayout_->setSpacing(3);
    columnsLayout_->addStretch();

    scrollArea_->setWidget(scrollContent_);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(scrollArea_);

    columnWidth_ = computeColumnWidth();

    connect(scrollArea_->horizontalScrollBar(), &QScrollBar::rangeChanged, this, [this]() { syncColumnHeights(); });
}

std::vector<EntryRef> DirListView::selectedEntries() const {
    if (activeColumnIndex_ < 0 || activeColumnIndex_ >= static_cast<int>(columns_.size())) return {};
    return columns_[activeColumnIndex_]->selectedRefs();
}

void DirListView::setThemeColors(const ThemeColors &colors) {
    themeColors_ = colors;
    for (auto *col : columns_)
        col->setThemeColors(colors);
}

bool DirListView::handleKeyPress(const QKeyEvent &event) {
    const auto modifiers = event.modifiers() & ~Qt::KeypadModifier;
    if (modifiers & ~(Qt::ShiftModifier | Qt::ControlModifier)) return false;

    if (activeColumnIndex_ < 0 || activeColumnIndex_ >= static_cast<int>(columns_.size())) return false;

    const int key = event.key();
    const bool menu =
        (key == Qt::Key_Space && modifiers == Qt::NoModifier) || (key == Qt::Key_F10 && modifiers == Qt::ShiftModifier);
    DirListColumn *column = columns_[activeColumnIndex_];
    if (menu) {
        if (event.isAutoRepeat() || column->focusedIndex() < 0) return true;
        setFocus(Qt::OtherFocusReason);
        scrollArea_->ensureWidgetVisible(column);
        column->requestFocusedContextMenu();
        return true;
    }

    const int row = column->focusedIndex();
    const int last = column->rowCount() - 1;
    int targetRow = 0;
    switch (key) {
    case Qt::Key_Home: break;
    case Qt::Key_End: targetRow = last; break;
    case Qt::Key_Up: targetRow = row < 0 ? last : row - 1; break;
    case Qt::Key_Down: targetRow = row + 1; break;
    case Qt::Key_PageUp: targetRow = row - column->rowsPerPage(); break;
    case Qt::Key_PageDown: targetRow = row + column->rowsPerPage(); break;
    case Qt::Key_Backspace:
    case Qt::Key_Left:
        if (modifiers != Qt::NoModifier) return false;
        setFocus(Qt::OtherFocusReason);
        moveToParentColumn();
        return true;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Right:
        if (modifiers != Qt::NoModifier) return false;
        setFocus(Qt::OtherFocusReason);
        enterFocusedDirectory();
        return true;
    default: return false;
    }

    setFocus(Qt::OtherFocusReason);
    if (last >= 0)
        applyFocusInColumn(activeColumnIndex_, std::clamp(targetRow, 0, last), modifiers, modifiers == Qt::ControlModifier);
    return true;
}

void DirListView::moveToParentColumn() {
    if (rootFocused_) return;
    if (activeColumnIndex_ == 0) {
        enterRootFocus();
        return;
    }

    DirListColumn *column = columns_[activeColumnIndex_];
    const EntryRef focusedDir = column->dirRef();
    const EntryRef parentDir = (*store_)[focusedDir].parent;

    suppressColumnFocusChanges_ = true;
    truncateColumnsAfter(activeColumnIndex_);
    setActiveColumnIndex(activeColumnIndex_ - 1);
    column->clearFocusedEntry();
    columns_[activeColumnIndex_]->setFocusedRef(focusedDir, true);
    syncPathHighlights();
    suppressColumnFocusChanges_ = false;

    emit entrySelected(focusedDir);
    emit directorySelected(parentDir.valid() ? parentDir : focusedDir);
}

void DirListView::enterFocusedDirectory() {
    if (rootFocused_) {
        applyFocusInColumn(0, 0);
        return;
    }

    const DirListColumn *column = columns_[activeColumnIndex_];
    const int next = activeColumnIndex_ + 1;
    if (!column->rowIsDir(column->focusedIndex()) || next >= static_cast<int>(columns_.size())) return;

    if (columns_[next]->rowCount() > 0)
        applyFocusInColumn(next, 0);
    else
        setActiveColumnIndex(next);
}

void DirListView::setRoot(const DirEntryStore &store, const NameStore &names, EntryRef root) {
    store_ = &store;
    names_ = &names;
    rootSize_ = store[root].allocatedSize;
    rootIncomplete_ = store[root].hasIncompleteTotal();

    suppressColumnFocusChanges_ = true;
    truncateColumnsAfter(-1);
    addColumn(root);
    syncPathHighlights();
    suppressColumnFocusChanges_ = false;

    rootFocused_ = true;
    activeColumnIndex_ = 0;
    updateActiveColumnState();
}

void DirListView::clear() {
    truncateColumnsAfter(-1);
    store_ = nullptr;
    names_ = nullptr;
}

void DirListView::selectEntry(EntryRef ref) {
    if (!store_ || !ref.valid()) return;

    std::vector<EntryRef> path;
    EntryRef cur = ref;
    while (cur.valid()) {
        path.push_back(cur);
        cur = (*store_)[cur].parent;
    }
    std::reverse(path.begin(), path.end());

    if (path.empty()) return;

    rootSize_ = (*store_)[path.front()].allocatedSize;
    rootIncomplete_ = (*store_)[path.front()].hasIncompleteTotal();

    suppressColumnFocusChanges_ = true;
    truncateColumnsAfter(-1);

    for (EntryRef pathRef : path) {
        const DirEntry &entry = (*store_)[pathRef];
        if (entry.isDir()) addColumn(pathRef);
    }

    syncPathHighlights();

    int focusColumnIndex = -1;
    if (ref != path.front()) {
        if ((*store_)[ref].isDir())
            focusColumnIndex = static_cast<int>(columns_.size()) - 2;
        else
            focusColumnIndex = static_cast<int>(columns_.size()) - 1;
    }

    if (focusColumnIndex >= 0 && focusColumnIndex < static_cast<int>(columns_.size())) {
        columns_[focusColumnIndex]->setFocusedRef(ref, true);
        activeColumnIndex_ = focusColumnIndex;
        rootFocused_ = false;
    } else {
        activeColumnIndex_ = columns_.empty() ? -1 : 0;
        rootFocused_ = true;
        if (!columns_.empty()) {
            columns_[0]->clearSelection();
            columns_[0]->clearFocusedEntry();
        }
    }

    suppressColumnFocusChanges_ = false;
    updateActiveColumnState();
    scrollToLastColumn();

    if (focusColumnIndex >= 0) {
        emit entrySelected(ref);
        const EntryRef parent = (*store_)[ref].parent;
        emit directorySelected(parent.valid() ? parent : ref);
    } else if (!columns_.empty()) {
        emit entrySelected(kNoEntry);
        emit directorySelected(columns_[0]->dirRef());
    }
}

void DirListView::keyPressEvent(QKeyEvent *event) {
    if (hasFocus() && handleKeyPress(*event)) {
        event->accept();
        return;
    }

    QWidget::keyPressEvent(event);
}

void DirListView::focusInEvent(QFocusEvent *event) {
    QWidget::focusInEvent(event);
    updateActiveColumnState();
}

void DirListView::focusOutEvent(QFocusEvent *event) {
    QWidget::focusOutEvent(event);
    updateActiveColumnState();
}

void DirListView::onColumnActivated() {
    auto *col = qobject_cast<DirListColumn *>(sender());
    if (!col) return;

    const int colIndex = indexOfColumn(col);
    if (colIndex < 0) return;

    setActiveColumnIndex(colIndex);
    rootFocused_ = !col->focusedRef().valid() && colIndex == 0;
    updateActiveColumnState();
}

void DirListView::onColumnFocusChanged(EntryRef ref, bool isDir) {
    if (suppressColumnFocusChanges_) return;

    auto *col = qobject_cast<DirListColumn *>(sender());
    if (!col) return;

    const int colIndex = indexOfColumn(col);
    if (colIndex < 0) return;

    QWidget *focusWidget = QApplication::focusWidget();
    if (focusWidget == nullptr || !col->isAncestorOf(focusWidget)) setFocus(Qt::MouseFocusReason);
    setActiveColumnIndex(colIndex);
    rootFocused_ = !ref.valid() && colIndex == 0;

    truncateColumnsAfter(colIndex);
    if (ref.valid() && isDir) {
        addColumn(ref);
        scrollToLastColumn();
        rootFocused_ = false;
    }

    syncPathHighlights();

    if (ref.valid()) {
        emit entrySelected(ref);

        const EntryRef parent = (*store_)[ref].parent;
        const EntryRef focusDir = parent.valid() ? parent : ref;

        emit directorySelected(focusDir);
        return;
    }

    emit entrySelected(kNoEntry);
    emit directorySelected(col->dirRef());
}

void DirListView::onColumnContextMenuRequested(EntryRef ref, QPoint globalPos) {
    auto *col = qobject_cast<DirListColumn *>(sender());
    if (!col) return;

    const int colIndex = indexOfColumn(col);
    if (colIndex >= 0) {
        setActiveColumnIndex(colIndex);
        rootFocused_ = false;
    }

    emit contextMenuRequested(ref, globalPos);
}

void DirListView::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    syncColumnHeights();
}

void DirListView::applyFocusInColumn(int columnIndex, int rowIndex, Qt::KeyboardModifiers modifiers, bool preserveSelection) {
    if (columnIndex < 0 || columnIndex >= static_cast<int>(columns_.size())) return;

    DirListColumn *column = columns_[columnIndex];
    if (!column || rowIndex < 0 || rowIndex >= column->rowCount()) return;

    setActiveColumnIndex(columnIndex);
    rootFocused_ = false;
    column->applySelectionAtRow(rowIndex, modifiers, preserveSelection);
}

void DirListView::addColumn(EntryRef dirRef) {
    auto *col =
        new DirListColumn(*store_, *names_, dirRef, rootSize_, rootIncomplete_, themeColors_, columnWidth_, scrollContent_);

    const int insertIndex = columnsLayout_->count() - 1;
    columnsLayout_->insertWidget(insertIndex, col);
    columns_.push_back(col);

    connect(col, &DirListColumn::activated, this, &DirListView::onColumnActivated);
    connect(col, &DirListColumn::focusChanged, this, &DirListView::onColumnFocusChanged);
    connect(col, &DirListColumn::contextMenuRequested, this, &DirListView::onColumnContextMenuRequested);
    emit directoryMenuCreated(col->directoryMenu(), dirRef);

    syncColumnHeights();
    updateActiveColumnState();
    QTimer::singleShot(0, this, [this]() { syncColumnHeights(); });
}

void DirListView::enterRootFocus(bool emitSelection) {
    if (columns_.empty()) return;

    truncateColumnsAfter(0);
    columns_[0]->clearSelection();
    columns_[0]->clearFocusedEntry();
    syncPathHighlights();
    rootFocused_ = true;
    setActiveColumnIndex(0);
    scrollArea_->horizontalScrollBar()->setValue(0);

    if (emitSelection) {
        emit entrySelected(kNoEntry);
        emit directorySelected(columns_[0]->dirRef());
    }
}

int DirListView::indexOfColumn(const DirListColumn *column) const {
    auto it = std::find(columns_.begin(), columns_.end(), column);
    if (it == columns_.end()) return -1;
    return static_cast<int>(std::distance(columns_.begin(), it));
}

void DirListView::setActiveColumnIndex(int columnIndex) {
    if (columns_.empty()) {
        activeColumnIndex_ = -1;
        updateActiveColumnState();
        return;
    }

    const int clamped = std::clamp(columnIndex, 0, static_cast<int>(columns_.size()) - 1);
    if (activeColumnIndex_ >= 0 && activeColumnIndex_ < static_cast<int>(columns_.size()) && activeColumnIndex_ != clamped) {
        columns_[activeColumnIndex_]->clearSelection();
    }

    activeColumnIndex_ = clamped;
    updateActiveColumnState();
}

void DirListView::syncPathHighlights() {
    for (int i = 0; i < static_cast<int>(columns_.size()); ++i) {
        const EntryRef nextDir = i + 1 < static_cast<int>(columns_.size()) ? columns_[i + 1]->dirRef() : kNoEntry;
        columns_[i]->setPathRef(nextDir);
    }
}

void DirListView::truncateColumnsAfter(int columnIndex) {
    const int startRemove = columnIndex + 1;
    for (int i = static_cast<int>(columns_.size()) - 1; i >= startRemove; --i)
        delete columns_[i];

    if (startRemove < static_cast<int>(columns_.size())) columns_.erase(columns_.begin() + startRemove, columns_.end());

    if (columns_.empty()) {
        activeColumnIndex_ = -1;
        rootFocused_ = true;
    } else {
        activeColumnIndex_ = std::clamp(activeColumnIndex_, 0, static_cast<int>(columns_.size()) - 1);
    }

    syncPathHighlights();
    updateActiveColumnState();
    syncColumnHeights();
    QTimer::singleShot(0, this, [this]() { syncColumnHeights(); });
}

void DirListView::updateActiveColumnState() {
    const QWidget *focusWidget = QApplication::focusWidget();
    const bool showActiveColumn =
        activeColumnIndex_ >= 0 && (hasFocus() || (focusWidget != nullptr && isAncestorOf(const_cast<QWidget *>(focusWidget))));

    for (int i = 0; i < static_cast<int>(columns_.size()); ++i)
        columns_[i]->setKeyboardActive(showActiveColumn && i == activeColumnIndex_);
}

void DirListView::syncColumnHeights() {
    const int h = scrollArea_->viewport()->height();
    for (auto *col : columns_)
        col->setFixedHeight(h);

    const int spacing = columnsLayout_->spacing();
    const int n = static_cast<int>(columns_.size());
    const int totalWidth = n * columnWidth_ + (n > 1 ? (n - 1) * spacing : 0);
    scrollContent_->setFixedWidth(std::max(totalWidth, scrollArea_->viewport()->width()));
    scrollContent_->setFixedHeight(h);
}

void DirListView::scrollToLastColumn() {
    QTimer::singleShot(0, this, [this]() {
        if (!columns_.empty()) scrollArea_->ensureWidgetVisible(columns_.back());
    });
}

int DirListView::computeColumnWidth() const {
    QFontMetrics fm(font());
    const int sizeField = fm.horizontalAdvance("9999 MB");
    const int pctField = fm.horizontalAdvance("100%");
    const int nameField = fm.horizontalAdvance("directoryname123");
    const int arrowSpace = DirListColumn::kArrowSize * 2 + DirListColumn::kPadding;
    const int scrollBarW = style()->pixelMetric(QStyle::PM_ScrollBarExtent);
    return DirListColumn::kLeftPadding + sizeField + DirListColumn::kPadding + pctField + DirListColumn::kPadding + nameField
           + arrowSpace + DirListColumn::kPadding + scrollBarW;
}

} // namespace ldirstat
