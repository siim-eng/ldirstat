#include "dirlistcolumn.h"
#include "entrytooltip.h"
#include "iconutil.h"

#include <QEvent>
#include <QHelpEvent>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QWheelEvent>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace ldirstat {

namespace {

QString formatSize(uint64_t bytes) {
    auto formatUnit = [](double value, const char *suffix) {
        if (value < 10.0) {
            const double truncated = std::floor(value * 10.0) / 10.0;
            return QString::number(truncated, 'f', 1) + " " + suffix;
        }
        return QString::number(static_cast<uint64_t>(value)) + " " + suffix;
    };

    if (bytes < 1024) return QString::number(bytes) + " B";

    const double kb = bytes / 1024.0;
    if (kb < 1024.0) return formatUnit(kb, "KB");

    const double mb = bytes / (1024.0 * 1024.0);
    if (mb < 1024.0) return formatUnit(mb, "MB");

    const double gb = bytes / (1024.0 * 1024.0 * 1024.0);
    return formatUnit(gb, "GB");
}

QString formatPercent(uint64_t entrySize, uint64_t rootSize) {
    if (rootSize == 0) return {};
    double pct = 100.0 * entrySize / rootSize;
    if (pct < 0.05) return {};
    if (pct < 10.0) return QString::number(pct, 'f', 1) + "%";
    return QString::number(static_cast<int>(std::round(pct))) + "%";
}

bool matchesFilter(std::string_view haystack, const QByteArray &needle) {
    if (needle.isEmpty()) return true;

    // TODO: Replace this raw UTF-8 byte search with StringZilla / faster UTF handling later.
    const std::string_view needleView(needle.constData(), static_cast<size_t>(needle.size()));
    return haystack.find(needleView) != std::string_view::npos;
}

QColor makePathHighlightColor(const QPalette &palette, const ThemeColors &themeColors) {
    QColor color = themeColors.primaryForeground;
    color.setAlpha(palette.color(QPalette::Window).lightness() < 128 ? 48 : 28);
    return color;
}

void paintProblemIcon(QPainter &painter, const QStyle *style, int x, int y, bool denied) {
    if (denied) {
        // A padlock remains legible even with no desktop icon theme.
        painter.save();
        painter.translate(x, y);
        painter.setPen(QPen(painter.pen().color(), 1.6));
        painter.drawRoundedRect(QRectF(5, 1, 6, 9), 3, 3);
        painter.setBrush(painter.pen().color());
        painter.drawRoundedRect(QRectF(3, 7, 10, 7), 1, 1);
        painter.restore();
        return;
    }
    style->standardIcon(QStyle::SP_MessageBoxWarning).paint(&painter, x, y, 16, 16);
}

} // namespace

DirListColumn::SizeTier DirListColumn::sizeTierFor(uint64_t bytes) {
    if (bytes < 1024) return SizeTier::Bytes;
    if (bytes < 1024ULL * 1024) return SizeTier::KB;
    if (bytes < 1024ULL * 1024 * 1024) return SizeTier::MB;
    return SizeTier::GB;
}

DirListColumn::DirListColumn(const DirEntryStore &store,
                             const NameStore &names,
                             EntryRef dirRef,
                             uint64_t rootSize,
                             bool rootIncomplete,
                             const ThemeColors &themeColors,
                             int columnWidth,
                             QWidget *parent)
    : QWidget(parent),
      store_(store),
      names_(names),
      dirRef_(dirRef),
      rootSize_(rootSize),
      rootIncomplete_(rootIncomplete),
      themeColors_(themeColors),
      pathHighlightColor_(makePathHighlightColor(palette(), themeColors_)) {
    setFixedWidth(columnWidth);

    scrollBar_ = new QScrollBar(Qt::Vertical, this);
    scrollBar_->setFocusPolicy(Qt::NoFocus);
    connect(scrollBar_, &QScrollBar::valueChanged, this, [this]() { update(); });

    filterEdit_ = new QLineEdit(this);
    filterEdit_->setPlaceholderText(tr("Filter"));
    filterEdit_->installEventFilter(this);

    directoryMenuButton_ = new QToolButton(this);
    directoryMenuButton_->setFocusPolicy(Qt::NoFocus);
    directoryMenuButton_->setPopupMode(QToolButton::InstantPopup);
    directoryMenuButton_->setToolButtonStyle(Qt::ToolButtonIconOnly);
    directoryMenuButton_->setIcon(themedIcon(this, QStringLiteral("open-menu-symbolic"), QStyle::SP_ArrowDown));
    directoryMenuButton_->setToolTip(tr("Directory Actions"));
    directoryMenuButton_->installEventFilter(this);

    directoryMenu_ = new QMenu(directoryMenuButton_);
    directoryMenuButton_->setMenu(directoryMenu_);

    directoryMenu_->addAction(tr("Select All"), this, [this]() {
        emit activated();
        selectAllVisible();
    });
    directoryMenu_->addAction(tr("Invert Selection"), this, [this]() {
        emit activated();
        invertVisibleSelection();
    });
    directoryMenu_->addAction(tr("Clear Filter"), this, [this]() {
        emit activated();
        clearFilter();
    });

    filterTimer_ = new QTimer(this);
    filterTimer_->setSingleShot(true);
    filterTimer_->setInterval(250);
    connect(filterTimer_, &QTimer::timeout, this, &DirListColumn::applyFilter);
    connect(filterEdit_, &QLineEdit::textChanged, this, [this]() { filterTimer_->start(); });

    QFontMetrics fm(font());
    pctFieldWidth_ = fm.horizontalAdvance("100%");

    buildChildList();
    rebuildVisibleRows();
    updateScrollBar();
    layoutChildWidgets();
}

bool DirListColumn::eventFilter(QObject *watched, QEvent *event) {
    if (watched == filterEdit_ || watched == directoryMenuButton_) {
        switch (event->type()) {
        case QEvent::FocusIn:
        case QEvent::MouseButtonPress: emit activated(); break;
        default: break;
        }
    }

    return QWidget::eventFilter(watched, event);
}

void DirListColumn::buildChildList() {
    const DirEntry &dir = store_[dirRef_];

    dirIncomplete_ = dir.hasIncompleteTotal();
    sizeFieldWidth_ = fontMetrics().horizontalAdvance(dirIncomplete_ ? QStringLiteral("≥9999 MB") : QStringLiteral("9999 MB"));
    dirUnknown_ = dir.hasUnknownSize();
    emptyReason_ = dirUnknown_ ? scanProblemLabel(dir) + QStringLiteral("\n") + scanReason(dir) : QString();
    if (dir.scanProblem() == ScanProblem::StatFailed) emptyReason_ += tr("\nDirectory contents unknown.");

    children_.clear();
    children_.reserve(dir.childCount);

    EntryRef childRef = dir.firstChild;
    while (childRef.valid()) {
        const DirEntry &child = store_[childRef];
        children_.push_back({.allocatedSize = child.allocatedSize,
                             .name = child.name,
                             .ref = childRef,
                             .isDir = child.isDir(),
                             .isMountPoint = child.isMountPoint(),
                             .problem = child.hasDirectProblem(),
                             .denied = child.scanErrno == EACCES || child.scanErrno == EPERM,
                             .unknownSize = child.hasUnknownSize(),
                             .incomplete = child.hasIncompleteTotal()});
        childRef = child.nextSibling;
    }

    visibleRows_.clear();
    visibleRowByChild_.assign(children_.size(), -1);
    selectionFlags_.assign(children_.size(), 0);
    focusedChildIndex_ = -1;
    anchorChildIndex_ = -1;
    pathChildIndex_ = -1;
    selectedCount_ = 0;
}

QString DirListColumn::sizeText(const ChildEntry &child) const {
    if (child.unknownSize) return QStringLiteral("?");
    if (child.isMountPoint) return tr("mnt");
    return (child.incomplete ? QStringLiteral("≥") : QString()) + formatSize(child.allocatedSize);
}

void DirListColumn::rebuildVisibleRows() {
    visibleRows_.clear();
    visibleRows_.reserve(children_.size());
    std::fill(visibleRowByChild_.begin(), visibleRowByChild_.end(), -1);

    const bool filtering = !appliedFilterUtf8_.isEmpty();
    if (filtering) {
        footerDirs_ = 0;
        footerFiles_ = 0;
        footerBytes_ = 0;
    } else {
        const DirEntry &dir = store_[dirRef_];
        footerDirs_ = dir.dirCount;
        footerFiles_ = dir.fileCount;
        footerBytes_ = dir.allocatedSize;
    }

    for (int childIndex = 0; childIndex < static_cast<int>(children_.size()); ++childIndex) {
        if (filtering && !matchesFilter(names_.get(children_[childIndex].name), appliedFilterUtf8_)) continue;

        visibleRowByChild_[childIndex] = static_cast<int>(visibleRows_.size());
        visibleRows_.push_back(childIndex);

        if (!filtering) continue;

        const DirEntry &child = store_[children_[childIndex].ref];
        if (child.isDir()) {
            footerDirs_ += child.dirCount + 1;
            footerFiles_ += child.fileCount;
        } else {
            ++footerFiles_;
        }
        footerBytes_ += child.allocatedSize;
    }
}

void DirListColumn::applyFilter() {
    // A delayed filter can fire while a continued scan is changing the stores.
    if (!isEnabled()) return;
    const EntryRef previousFocus = focusedRef();
    appliedFilterUtf8_ = filterEdit_->text().toUtf8();

    rebuildVisibleRows();

    for (int childIndex = 0; childIndex < static_cast<int>(children_.size()); ++childIndex) {
        if (selectionFlags_[childIndex] != 0 && visibleRowByChild_[childIndex] < 0) setSelectionState(childIndex, false);
    }

    if (focusedChildIndex_ >= 0 && visibleRowByChild_[focusedChildIndex_] < 0) focusedChildIndex_ = -1;

    if (focusedChildIndex_ < 0) {
        for (int childIndex : visibleRows_) {
            if (selectionFlags_[childIndex] != 0) {
                focusedChildIndex_ = childIndex;
                break;
            }
        }
    }

    if (focusedChildIndex_ < 0 && !visibleRows_.empty() && previousFocus.valid()) focusedChildIndex_ = visibleRows_.front();

    if (anchorChildIndex_ >= 0 && visibleRowByChild_[anchorChildIndex_] < 0) anchorChildIndex_ = focusedChildIndex_;
    if (pathChildIndex_ >= 0 && visibleRowByChild_[pathChildIndex_] < 0) pathChildIndex_ = -1;

    updateScrollBar();
    layoutChildWidgets();
    if (focusedIndex() >= 0) ensureRowVisible(focusedIndex());
    update();

    if (focusedRef() != previousFocus) emitFocusChanged();
}

void DirListColumn::rebuild(uint64_t rootSize) {
    const EntryRef previousFocus = focusedRef();
    const std::vector<EntryRef> previousSelection = selectedRefs();
    const EntryRef previousPath = pathChildIndex_ >= 0 ? children_[pathChildIndex_].ref : kNoEntry;

    rootSize_ = rootSize;
    buildChildList();
    appliedFilterUtf8_ = filterEdit_->text().toUtf8();
    rebuildVisibleRows();

    for (EntryRef ref : previousSelection) {
        const int childIndex = childIndexForRef(ref);
        if (childIndex >= 0 && visibleRowByChild_[childIndex] >= 0) setSelectionState(childIndex, true);
    }

    const int focusChildIndex = childIndexForRef(previousFocus);
    if (focusChildIndex >= 0 && visibleRowByChild_[focusChildIndex] >= 0)
        focusedChildIndex_ = focusChildIndex;
    else if (!visibleRows_.empty() && previousFocus.valid())
        focusedChildIndex_ = visibleRows_.front();

    anchorChildIndex_ = focusedChildIndex_;
    setPathRef(previousPath);
    updateScrollBar();
    layoutChildWidgets();
    if (focusedIndex() >= 0) ensureRowVisible(focusedIndex());
    update();

    if (focusedRef() != previousFocus) emitFocusChanged();
}

int DirListColumn::rowsPerPage() const {
    return std::max(1, listRect().height() / kRowHeight);
}

int DirListColumn::focusedIndex() const {
    if (focusedChildIndex_ < 0 || focusedChildIndex_ >= static_cast<int>(visibleRowByChild_.size())) return -1;
    return visibleRowByChild_[focusedChildIndex_];
}

EntryRef DirListColumn::focusedRef() const {
    if (focusedChildIndex_ >= 0 && focusedChildIndex_ < static_cast<int>(children_.size()))
        return children_[focusedChildIndex_].ref;
    return kNoEntry;
}

std::vector<EntryRef> DirListColumn::selectedRefs() const {
    std::vector<EntryRef> refs;
    refs.reserve(selectedCount_);
    for (int childIndex = 0; childIndex < static_cast<int>(children_.size()); ++childIndex) {
        if (selectionFlags_[childIndex] != 0) refs.push_back(children_[childIndex].ref);
    }
    return refs;
}

EntryRef DirListColumn::refAtRow(int row) const {
    const int childIndex = childIndexAtRow(row);
    return childIndex >= 0 ? children_[childIndex].ref : kNoEntry;
}

bool DirListColumn::rowIsDir(int row) const {
    const int childIndex = childIndexAtRow(row);
    return childIndex >= 0 && children_[childIndex].isDir;
}

void DirListColumn::applySelectionAtRow(int row, Qt::KeyboardModifiers modifiers, bool preserveSelection) {
    applyMouseSelection(childIndexAtRow(row), modifiers, preserveSelection);
}

void DirListColumn::setFocusedIndex(int row, bool selectFocused) {
    const EntryRef previousFocus = focusedRef();
    const int childIndex = childIndexAtRow(row);
    if (childIndex < 0) {
        if (selectFocused) clearSelection();
        clearFocusedEntry();
        return;
    }

    focusedChildIndex_ = childIndex;
    anchorChildIndex_ = childIndex;
    if (selectFocused) setSingleSelection(childIndex);

    ensureRowVisible(row);
    update();

    if (focusedRef() != previousFocus) emitFocusChanged();
}

void DirListColumn::setFocusedRef(EntryRef ref, bool selectFocused) {
    const int childIndex = childIndexForRef(ref);
    if (childIndex < 0 || visibleRowByChild_[childIndex] < 0) {
        if (selectFocused) clearSelection();
        clearFocusedEntry();
        return;
    }

    setFocusedIndex(visibleRowByChild_[childIndex], selectFocused);
}

void DirListColumn::setPathRef(EntryRef ref) {
    const int previousPath = pathChildIndex_;
    const int childIndex = childIndexForRef(ref);
    pathChildIndex_ = (childIndex >= 0 && visibleRowByChild_[childIndex] >= 0) ? childIndex : -1;

    if (pathChildIndex_ != previousPath) update();
}

void DirListColumn::setKeyboardActive(bool active) {
    if (keyboardActive_ == active) return;
    keyboardActive_ = active;
    update();
}

void DirListColumn::setThemeColors(const ThemeColors &colors) {
    themeColors_ = colors;
    pathHighlightColor_ = makePathHighlightColor(palette(), themeColors_);
    update();
}

void DirListColumn::clearSelection() {
    if (selectedCount_ == 0) return;

    std::fill(selectionFlags_.begin(), selectionFlags_.end(), 0);
    selectedCount_ = 0;
    update();
}

void DirListColumn::clearFocusedEntry() {
    const EntryRef previousFocus = focusedRef();
    if (!previousFocus.valid()) return;

    focusedChildIndex_ = -1;
    anchorChildIndex_ = -1;
    update();
    emitFocusChanged();
}

void DirListColumn::selectAllVisible() {
    const EntryRef previousFocus = focusedRef();

    std::fill(selectionFlags_.begin(), selectionFlags_.end(), 0);
    selectedCount_ = 0;
    for (int childIndex : visibleRows_)
        setSelectionState(childIndex, true);

    if (focusedChildIndex_ < 0 && !visibleRows_.empty()) focusedChildIndex_ = visibleRows_.front();
    if (focusedChildIndex_ >= 0 && visibleRowByChild_[focusedChildIndex_] < 0)
        focusedChildIndex_ = visibleRows_.empty() ? -1 : visibleRows_.front();
    anchorChildIndex_ = focusedChildIndex_;

    if (focusedIndex() >= 0) ensureRowVisible(focusedIndex());
    update();

    if (focusedRef() != previousFocus) emitFocusChanged();
}

void DirListColumn::invertVisibleSelection() {
    const EntryRef previousFocus = focusedRef();

    for (int childIndex = 0; childIndex < static_cast<int>(children_.size()); ++childIndex) {
        if (visibleRowByChild_[childIndex] >= 0) {
            setSelectionState(childIndex, selectionFlags_[childIndex] == 0);
            continue;
        }

        if (selectionFlags_[childIndex] != 0) setSelectionState(childIndex, false);
    }

    if (focusedChildIndex_ < 0 && !visibleRows_.empty()) focusedChildIndex_ = visibleRows_.front();
    if (focusedChildIndex_ >= 0 && visibleRowByChild_[focusedChildIndex_] < 0)
        focusedChildIndex_ = visibleRows_.empty() ? -1 : visibleRows_.front();
    anchorChildIndex_ = focusedChildIndex_;

    if (focusedIndex() >= 0) ensureRowVisible(focusedIndex());
    update();

    if (focusedRef() != previousFocus) emitFocusChanged();
}

void DirListColumn::clearFilter() {
    if (filterEdit_->text().isEmpty()) return;

    filterTimer_->stop();
    filterEdit_->clear();
    applyFilter();
}

void DirListColumn::ensureRowVisible(int row) {
    if (row < 0 || row >= static_cast<int>(visibleRows_.size())) return;

    scrollBar_->setValue(rowScroll().valueToShow(row, scrollBar_->value()));
}

void DirListColumn::paintEvent(QPaintEvent * /*event*/) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::TextAntialiasing);
    painter.setRenderHint(QPainter::Antialiasing);

    painter.fillRect(rect(), palette().base());

    if (keyboardActive_) {
        QColor focusColor = themeColors_.primaryForeground;
        focusColor.setAlpha(170);
        painter.setPen(QPen(focusColor, 2));
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(rect().adjusted(1, 1, -2, -2));
    }

    paintRows(painter, listRect());
    paintFooter(painter, footerRect());

    painter.setPen(palette().mid().color());
    painter.drawLine(width() - 1, 0, width() - 1, height());
}

// Row tooltips expose details for entries too small to appear in the graph.
bool DirListColumn::event(QEvent *event) {
    if (!isEnabled() || event->type() != QEvent::ToolTip) return QWidget::event(event);

    const auto *help = static_cast<QHelpEvent *>(event);
    const int childIndex = childIndexAtRow(hitTestRow(help->pos()));
    if (childIndex < 0) {
        QToolTip::hideText();
        event->ignore();
        return true;
    }
    const QString note = rootIncomplete_ ? percentageCoverageNote() : QString();
    QToolTip::showText(help->globalPos(), entryTooltip(store_, names_, children_[childIndex].ref, note), this);
    return true;
}

void DirListColumn::requestFocusedContextMenu() {
    const int row = focusedIndex();
    if (row < 0) return;

    ensureRowVisible(row);
    const int y = static_cast<int>(rowScroll().rowTop(row, scrollBar_->value())) + kRowHeight / 2;
    requestContextMenu(focusedChildIndex_, mapToGlobal(QPoint(listRect().center().x(), y)));
}

void DirListColumn::requestContextMenu(int childIndex, QPoint globalPos) {
    if (selectionFlags_[childIndex] == 0) {
        setSingleSelection(childIndex);
        update();
    }
    emit contextMenuRequested(children_[childIndex].ref, globalPos);
}

void DirListColumn::mousePressEvent(QMouseEvent *event) {
    emit activated();

    const int row = hitTestRow(event->pos());
    const int childIndex = childIndexAtRow(row);
    if (childIndex < 0) return;

    if (event->button() == Qt::RightButton) {
        requestContextMenu(childIndex, event->globalPosition().toPoint());
        return;
    }

    const EntryRef previousFocus = focusedRef();
    const bool keepCurrentSelection = selectionFlags_[childIndex] != 0;
    applyMouseSelection(childIndex, event->modifiers(), keepCurrentSelection);

    if (event->button() == Qt::LeftButton && event->modifiers() == Qt::NoModifier && focusedRef() == previousFocus
        && focusedChildIndex_ == childIndex && previousFocus.valid()) {
        emitFocusChanged();
    }
}

void DirListColumn::wheelEvent(QWheelEvent *event) {
    if (!scrollBar_->isVisible() || scrollBar_->maximum() <= 0) {
        event->accept();
        return;
    }

    const int pixels = event->pixelDelta().isNull() ? event->angleDelta().y() : event->pixelDelta().y();
    scrollBar_->setValue(rowScroll().valueAfterWheel(scrollBar_->value(), pixels, wheelRest_));

    event->accept();
}

void DirListColumn::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    updateScrollBar();
    layoutChildWidgets();
}

int DirListColumn::childIndexAtRow(int row) const {
    if (row < 0 || row >= static_cast<int>(visibleRows_.size())) return -1;
    return visibleRows_[row];
}

int DirListColumn::childIndexForRef(EntryRef ref) const {
    if (!ref.valid()) return -1;
    for (int childIndex = 0; childIndex < static_cast<int>(children_.size()); ++childIndex) {
        if (children_[childIndex].ref == ref) return childIndex;
    }
    return -1;
}

int DirListColumn::hitTestRow(const QPoint &pos) const {
    const QRect rowsRect = listRect();
    if (!rowsRect.contains(pos)) return -1;
    return rowScroll().rowAt(pos.y() - rowsRect.y(), scrollBar_->value());
}

void DirListColumn::layoutChildWidgets() {
    const int scrollBarWidth = scrollBar_->isVisible() ? scrollBar_->sizeHint().width() : 0;
    const int contentWidth = width() - scrollBarWidth;
    const int filterHeight = filterEdit_->sizeHint().height();
    const int buttonWidth = directoryMenuButton_->sizeHint().width();
    const int filterY = height() - kFilterBottomPadding - filterHeight;
    const int buttonX = std::max(kLeftPadding, contentWidth - kPadding - buttonWidth);
    const int editWidth = std::max(0, buttonX - kFilterButtonGap - kLeftPadding);

    filterEdit_->setGeometry(kLeftPadding, filterY, editWidth, filterHeight);
    directoryMenuButton_->setGeometry(buttonX, filterY, buttonWidth, filterHeight);
}

void DirListColumn::applyMouseSelection(int childIndex, Qt::KeyboardModifiers modifiers, bool preserveSelection) {
    if (childIndex < 0 || visibleRowByChild_[childIndex] < 0) return;

    const EntryRef previousFocus = focusedRef();

    const bool shift = modifiers.testFlag(Qt::ShiftModifier);
    const bool ctrl = modifiers.testFlag(Qt::ControlModifier);

    focusedChildIndex_ = childIndex;
    if (!shift) anchorChildIndex_ = childIndex;

    if (shift && anchorChildIndex_ >= 0 && visibleRowByChild_[anchorChildIndex_] >= 0) {
        selectVisibleRange(anchorChildIndex_, childIndex);
    } else if (ctrl) {
        if (!preserveSelection) setSelectionState(childIndex, selectionFlags_[childIndex] == 0);
    } else if (!preserveSelection || selectedCount_ != 1 || selectionFlags_[childIndex] == 0) {
        setSingleSelection(childIndex);
    }

    ensureRowVisible(visibleRowByChild_[childIndex]);
    update();

    if (focusedRef() != previousFocus) emitFocusChanged();
}

void DirListColumn::setSingleSelection(int childIndex) {
    std::fill(selectionFlags_.begin(), selectionFlags_.end(), 0);
    selectedCount_ = 0;

    if (childIndex >= 0) setSelectionState(childIndex, true);
}

void DirListColumn::setSelectionState(int childIndex, bool selected) {
    if (childIndex < 0 || childIndex >= static_cast<int>(selectionFlags_.size())) return;

    const uint8_t newValue = selected ? 1U : 0U;
    if (selectionFlags_[childIndex] == newValue) return;

    selectionFlags_[childIndex] = newValue;
    selectedCount_ += selected ? 1 : -1;
}

void DirListColumn::selectVisibleRange(int firstChildIndex, int lastChildIndex) {
    const int firstVisible = visibleRowByChild_[firstChildIndex];
    const int lastVisible = visibleRowByChild_[lastChildIndex];
    if (firstVisible < 0 || lastVisible < 0) {
        setSingleSelection(lastChildIndex);
        return;
    }

    std::fill(selectionFlags_.begin(), selectionFlags_.end(), 0);
    selectedCount_ = 0;

    const int begin = std::min(firstVisible, lastVisible);
    const int end = std::max(firstVisible, lastVisible);
    for (int row = begin; row <= end; ++row)
        setSelectionState(visibleRows_[row], true);
}

void DirListColumn::emitFocusChanged() {
    if (!focusedRef().valid()) {
        emit focusChanged(kNoEntry, false);
        return;
    }

    emit focusChanged(focusedRef(), children_[focusedChildIndex_].isDir);
}

QRect DirListColumn::listRect() const {
    const int scrollBarWidth = scrollBar_->isVisible() ? scrollBar_->width() : 0;
    const int contentWidth = width() - scrollBarWidth;
    const int filterHeight = filterEdit_->sizeHint().height();
    const int filterAreaHeight = filterHeight + kFilterGap + kFilterBottomPadding;
    const int listHeight = std::max(0, height() - filterAreaHeight - kFooterHeight - kFooterGap);
    return QRect(0, 0, contentWidth, listHeight);
}

QRect DirListColumn::footerRect() const {
    const QRect rowsRect = listRect();
    return QRect(0, rowsRect.height() + kFooterGap, rowsRect.width(), kFooterHeight);
}

RowScroll DirListColumn::rowScroll() const {
    return {.rows = rowCount(), .rowHeight = kRowHeight, .viewHeight = listRect().height()};
}

void DirListColumn::updateScrollBar() {
    const QRect rowsRect = listRect();
    const int listHeight = rowsRect.height();
    const RowScroll scroll = rowScroll();

    if (scroll.contentHeight() <= listHeight || listHeight <= 0) {
        scrollBar_->setVisible(false);
        scrollBar_->setValue(0);
    } else {
        scrollBar_->setVisible(true);
        scrollBar_->setRange(0, scroll.maximum());
        scrollBar_->setPageStep(scroll.pageStep());
        scrollBar_->setSingleStep(scroll.singleStep());
    }

    scrollBar_->setGeometry(width() - scrollBar_->sizeHint().width(), 0, scrollBar_->sizeHint().width(), rowsRect.height());
}

void DirListColumn::paintRows(QPainter &painter, const QRect &rowsRect) {
    if (rowsRect.height() <= 0) return;
    if (!emptyReason_.isEmpty()) {
        painter.save();
        painter.setClipRect(rowsRect);
        painter.setPen(palette().color(QPalette::Text));
        painter.drawText(rowsRect.adjusted(kLeftPadding, kPadding, -kPadding, 0), Qt::AlignTop | Qt::TextWordWrap, emptyReason_);
        painter.restore();
        return;
    }
    if (visibleRows_.empty()) return;

    painter.save();
    painter.setClipRect(rowsRect);

    const QPalette &pal = palette();
    const QFontMetrics fm = painter.fontMetrics();
    const RowScroll scroll = rowScroll();
    const int scrollValue = scrollBar_->value();
    const int firstRow = scroll.rowAt(0, scrollValue);
    const int lastRow = std::min(rowCount() - 1, scroll.rowAt(rowsRect.height(), scrollValue));
    const int arrowSpace = kArrowSize * 2 + kPadding;

    for (int row = firstRow; row <= lastRow; ++row) {
        const int childIndex = visibleRows_[row];
        const ChildEntry &child = children_[childIndex];
        const int rowY = rowsRect.y() + static_cast<int>(scroll.rowTop(row, scrollValue));
        const bool selected = selectionFlags_[childIndex] != 0;
        const bool focused = childIndex == focusedChildIndex_;
        const bool pathRow = childIndex == pathChildIndex_ && childIndex != focusedChildIndex_;

        if (pathRow && !selected) painter.fillRect(0, rowY, rowsRect.width(), kRowHeight, pathHighlightColor_);
        if (selected) painter.fillRect(0, rowY, rowsRect.width(), kRowHeight, pal.highlight());

        QColor textColor = selected ? pal.color(QPalette::HighlightedText) : pal.color(QPalette::Text);
        QColor sizeColor = textColor;
        if (!selected) {
            if (child.isMountPoint)
                sizeColor = themeColors_.mountForeground;
            else if (sizeTierFor(child.allocatedSize) == SizeTier::MB)
                sizeColor = themeColors_.primaryForeground;
            else if (sizeTierFor(child.allocatedSize) == SizeTier::GB)
                sizeColor = themeColors_.secondaryForeground;
        }

        int x = kLeftPadding;
        painter.setPen(sizeColor);
        painter.drawText(x, rowY, sizeFieldWidth_, kRowHeight, Qt::AlignRight | Qt::AlignVCenter, sizeText(child));
        x += sizeFieldWidth_ + kPadding;

        const QString percent = child.unknownSize ? QString() : formatPercent(child.allocatedSize, rootSize_);
        painter.drawText(x, rowY, pctFieldWidth_, kRowHeight, Qt::AlignRight | Qt::AlignVCenter, percent);
        x += pctFieldWidth_ + kPadding;

        painter.setPen(textColor);
        if (child.problem) {
            if (!selected) painter.setPen(pal.color(QPalette::Link));
            paintProblemIcon(painter, style(), x, rowY + 3, child.denied);
            x += 16 + kPadding;
        }
        const int nameAvail = std::max(0, rowsRect.width() - x - (child.isDir ? arrowSpace : 0) - kPadding);
        const std::string_view name = names_.get(child.name);
        const QString elidedName =
            fm.elidedText(QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size())), Qt::ElideRight, nameAvail);
        painter.drawText(x, rowY, nameAvail, kRowHeight, Qt::AlignLeft | Qt::AlignVCenter, elidedName);

        if (child.isDir) {
            const int arrowX = rowsRect.width() - kArrowSize - kPadding;
            const int arrowY = rowY + (kRowHeight - kArrowSize * 2) / 2;
            QPolygon triangle;
            triangle << QPoint(arrowX, arrowY) << QPoint(arrowX + kArrowSize, arrowY + kArrowSize)
                     << QPoint(arrowX, arrowY + kArrowSize * 2);
            painter.setBrush(textColor);
            painter.setPen(Qt::NoPen);
            painter.drawPolygon(triangle);
            painter.setBrush(Qt::NoBrush);
        }

        if (focused) {
            QColor outline = themeColors_.selectionBorder;
            outline.setAlpha(keyboardActive_ ? 220 : 170);
            painter.setPen(QPen(outline, 1));
            painter.setBrush(Qt::NoBrush);
            painter.drawRect(QRect(0, rowY, rowsRect.width() - 1, kRowHeight - 1));
        }
    }

    painter.restore();
}

void DirListColumn::paintFooter(QPainter &painter, const QRect &footerRect) {
    const QPalette &pal = palette();

    painter.setPen(pal.mid().color());
    painter.drawLine(0, footerRect.y(), footerRect.width(), footerRect.y());

    painter.setPen(pal.text().color());
    const QString prefix = dirIncomplete_ ? QStringLiteral("≥") : QString();
    const QString footerText =
        dirUnknown_ ? tr("? size, ? dirs, ? files")
                    : tr("%1%2, %1%3 dirs, %1%4 files").arg(prefix, formatSize(footerBytes_)).arg(footerDirs_).arg(footerFiles_);
    painter.drawText(kLeftPadding,
                     footerRect.y(),
                     footerRect.width() - kLeftPadding - kPadding,
                     footerRect.height(),
                     Qt::AlignLeft | Qt::AlignVCenter,
                     footerText);
}

} // namespace ldirstat
