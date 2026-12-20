#include "filelistwindow.h"

#include "clipboardutil.h"
#include "entrytooltip.h"
#include "filelistdelegate.h"
#include "filelisthub.h"
#include "filelistmodel.h"
#include "filelistselection.h"
#include "filemanager.h"
#include "filetypepicker.h"
#include "iconutil.h"
#include "modifiedrangedialog.h"
#include "themecolors.h"

#include <QAction>
#include <QActionGroup>
#include <QCheckBox>
#include <QDateTime>
#include <QEvent>
#include <QFile>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QPalette>
#include <QProgressBar>
#include <QScreen>
#include <QScrollBar>
#include <QShortcut>
#include <QSizePolicy>
#include <QStyle>
#include <QTableView>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>
#include <utility>

namespace ldirstat {

namespace {

constexpr int kDebounceMs = 150;
constexpr int kBusyDelayMs = 200;
constexpr uint32_t kSumCheckInterval = 65536;
constexpr int kInitialNameWidth = 280;
constexpr int kInitialFolderWidth = 340;
constexpr int kMinNameFloor = 140;
constexpr int kMinFolderFloor = 160;

// First click on a header: size, date and links largest / newest first; name, folder, owner, group and
// permissions ascending.
bool defaultDescending(SortKey key) {
    return key == SortKey::Size || key == SortKey::Modified || key == SortKey::Links;
}

bool sameSort(SortSpec a, SortSpec b) {
    return a.key == b.key && a.descending == b.descending;
}

bool sameQuery(const FileQuery &a, const FileQuery &b) {
    if (a.typeFilter != b.typeFilter || a.modifiedTime != b.modifiedTime) return false;
    if (!a.terms.empty() && a.scope != b.scope) return false;
    return std::equal(a.terms.begin(), a.terms.end(), b.terms.begin(), b.terms.end(), [](const QueryTerm &x, const QueryTerm &y) {
        return x.kind == y.kind && x.text == y.text;
    });
}

// Total allocated size of rows, for the counts line. Returns false when the request was cancelled.
bool sumBytes(const std::vector<uint32_t> &rows, const QueryRequest &request, FileListSize &size) {
    size = {};
    uint32_t sinceCheck = 0;
    for (const uint32_t row : rows) {
        if (++sinceCheck == kSumCheckInterval) {
            sinceCheck = 0;
            if (request.cancel.cancelled()) return false;
        }
        size.add((*request.entries)[request.index->fileRef(row)]);
    }
    return true;
}

QString formatListSize(FileListSize size) {
    return (size.unknown ? QStringLiteral("≥") : QString()) + formatSizePrecise(size.bytes);
}

} // namespace

FileListWindow::FileListWindow(FileListHub *hub,
                               EntryRef root,
                               TypeFilter initialTypeFilter,
                               std::optional<ModifiedTimeRange> initialModifiedTime)
    : QWidget(nullptr, Qt::Window),
      hub_(hub),
      root_(root),
      typeFilter_(initialTypeFilter),
      modifiedPreset_(initialModifiedTime ? ModifiedPreset::Custom : ModifiedPreset::Any),
      modifiedTime_(initialModifiedTime) {
    setAttribute(Qt::WA_DeleteOnClose);
    // Closing the main window quits the application even while search windows are open.
    setAttribute(Qt::WA_QuitOnClose, false);
    rootPath_ = entryFullPath(hub_->entries(), hub_->names(), root_);
    setWindowTitle(tr("Find Files — %1").arg(rootPath_));
    auto *closeShortcut = new QShortcut(QKeySequence(Qt::Key_Escape), this, this, &QWidget::close);
    closeShortcut->setAutoRepeat(false);
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_F), this, this, &FileListWindow::focusSearch);

    auto *layout = new QVBoxLayout(this);

    // File names are not markup, and a long path must not widen the window: elide it to the label's width.
    rootLabel_ = new QLabel(this);
    rootLabel_->setTextFormat(Qt::PlainText);
    rootLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    rootLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    rootLabel_->setToolTip(QStringLiteral("<p style='white-space:pre'>%1</p>").arg(rootPath_.toHtmlEscaped()));
    rootLabel_->installEventFilter(this);
    auto *pathLayout = new QHBoxLayout;
    pathLayout->addWidget(rootLabel_, 1);
    updateRootLabel();

    typeButton_ = new QToolButton(this);
    modifiedButton_ = new QToolButton(this);
    auto *actionsButton = new QToolButton(this);
    for (QToolButton *button : {typeButton_, modifiedButton_, actionsButton}) {
        button->setPopupMode(QToolButton::InstantPopup);
        button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        button->setIconSize(QSize(12, 12));
        pathLayout->addWidget(button);
    }
    buildTypeMenu();
    buildModifiedMenu();
    updateFilterButtons();
    layout->addLayout(pathLayout);

    auto *searchLayout = new QHBoxLayout;
    searchEdit_ = new QLineEdit(this);
    searchEdit_->setClearButtonEnabled(true);
    searchEdit_->setPlaceholderText(tr("Search paths (all words must match)"));
    searchEdit_->setFocus();
    searchLayout->addWidget(searchEdit_, 1);
    filenameOnlyCheck_ = new QCheckBox(tr("Filename only"), this);
    filenameOnlyCheck_->setChecked(false);
    searchLayout->addWidget(filenameOnlyCheck_);
    rankCheck_ = new QCheckBox(tr("Best matches"), this);
    rankCheck_->setChecked(true);
    rankCheck_->setToolTip(tr("Show the files whose names match best above the list"));
    searchLayout->addWidget(rankCheck_);
    layout->addLayout(searchLayout);

    diagnosticLabel_ = new QLabel(this);
    diagnosticLabel_->setTextFormat(Qt::PlainText);
    diagnosticLabel_->setVisible(false);
    layout->addWidget(diagnosticLabel_);

    model_ = new FileListModel(hub_->entries(), hub_->names(), this);
    table_ = new QTableView(this);
    table_->setModel(model_);
    auto *delegate = new FileListDelegate(model_, table_);
    table_->setItemDelegateForColumn(FileListModel::NameColumn, delegate);
    table_->setItemDelegateForColumn(FileListModel::FolderColumn, delegate);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    selection_ = new FileListSelection(*model_, table_);
    auto *defaultSelection = table_->selectionModel();
    table_->setSelectionModel(selection_);
    delete defaultSelection;
    table_->installEventFilter(this);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setShowGrid(false);
    table_->setWordWrap(false);
    table_->setAlternatingRowColors(true);
    QHeaderView *rowHeader = table_->verticalHeader();
    rowHeader->hide();
    rowHeader->setSectionResizeMode(QHeaderView::Fixed);
    rowHeader->setDefaultSectionSize(fontMetrics().height() + 6);
    QHeaderView *header = table_->horizontalHeader();
    header->setSectionsClickable(true);
    header->setSortIndicatorShown(true);
    header->setHighlightSections(false);
    header->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    header->setStretchLastSection(false);
    const QFontMetrics metrics = table_->fontMetrics();
    const QFontMetrics fixedMetrics(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    const QStyle *style = table_->style();
    const int cellPad = 2 * (style->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, table_) + 1) + 6;
    const int sortArrow = style->pixelMetric(QStyle::PM_HeaderMarkSize, nullptr, header);
    const auto fitFixedColumn = [this, header, sortArrow](int column, int minWidth, int contentWidth) {
        table_->setColumnWidth(column, std::max({minWidth, header->sectionSizeHint(column) + sortArrow, contentWidth}));
    };
    minNameWidth_ = std::max(kMinNameFloor, metrics.averageCharWidth() * 20);
    minFolderWidth_ = std::max(kMinFolderFloor, metrics.averageCharWidth() * 24);
    nameShare_ = static_cast<double>(kInitialNameWidth) / (kInitialNameWidth + kInitialFolderWidth);
    table_->setColumnWidth(FileListModel::NameColumn, kInitialNameWidth);
    table_->setColumnWidth(FileListModel::FolderColumn, kInitialFolderWidth);
    fitFixedColumn(FileListModel::SizeColumn, 90, metrics.horizontalAdvance(QStringLiteral("999.9 GB")) + cellPad);
    fitFixedColumn(FileListModel::ModifiedColumn, 130, metrics.horizontalAdvance(QStringLiteral("2099-12-31 23:59")) + cellPad);
    fitFixedColumn(FileListModel::LinksColumn, 50, metrics.horizontalAdvance(QStringLiteral("9999")) + cellPad);
    fitFixedColumn(FileListModel::OwnerColumn, 90, 0);
    fitFixedColumn(FileListModel::GroupColumn, 90, 0);
    fitFixedColumn(FileListModel::PermissionsColumn, 112, fixedMetrics.horizontalAdvance(QStringLiteral("rwxr-xr-x")) + cellPad);
    table_->viewport()->installEventFilter(this);
    table_->setContextMenuPolicy(Qt::CustomContextMenu);
    layout->addWidget(table_, 1);
    // Wide enough to show every column at its initial width, but no wider than the screen.
    int columnsWidth = 0;
    for (int column = 0; column < FileListModel::ColumnCount; ++column)
        columnsWidth += table_->columnWidth(column);
    const QMargins margins = layout->contentsMargins();
    const int width = columnsWidth + table_->verticalScrollBar()->sizeHint().width() + 2 * table_->frameWidth() + margins.left()
                      + margins.right();
    resize(std::min(width, screen()->availableGeometry().width()), 620);

    coverageLabel_ = new QLabel(this);
    layout->addWidget(coverageLabel_);
    auto *statusLayout = new QHBoxLayout;
    countsLabel_ = new QLabel(this);
    statusLayout->addWidget(countsLabel_, 1);
    busyLabel_ = new QLabel(this);
    busyLabel_->setVisible(false);
    statusLayout->addWidget(busyLabel_);
    busyBar_ = new QProgressBar(this);
    busyBar_->setRange(0, 0);
    busyBar_->setTextVisible(false);
    busyBar_->setMaximumWidth(120);
    busyBar_->setVisible(false);
    statusLayout->addWidget(busyBar_);
    selectionLabel_ = new QLabel(this);
    statusLayout->addWidget(selectionLabel_);
    layout->addLayout(statusLayout);
    buildActions(actionsButton);

    debounceTimer_ = new QTimer(this);
    debounceTimer_->setSingleShot(true);
    debounceTimer_->setInterval(kDebounceMs);
    busyTimer_ = new QTimer(this);
    busyTimer_->setSingleShot(true);
    busyTimer_->setInterval(kBusyDelayMs);

    connect(searchEdit_, &QLineEdit::textChanged, this, [this] {
        debounceTimer_->start();
        updateActions();
    });
    connect(debounceTimer_, &QTimer::timeout, this, [this]() { applyQuery(false); });
    connect(searchEdit_, &QLineEdit::returnPressed, this, [this]() {
        debounceTimer_->stop();
        applyQuery(false);
    });
    connect(filenameOnlyCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        // With no terms the scope changes without launching a new query.
        if (query_.terms.empty()) {
            selection_->clear();
            table_->scrollToTop();
        }
        searchEdit_->setPlaceholderText(checked ? tr("Search filenames (all words must match)")
                                                : tr("Search paths (all words must match)"));
        debounceTimer_->stop();
        applyQuery(false);
    });
    connect(busyTimer_, &QTimer::timeout, this, [this]() {
        busyLabel_->setVisible(true);
        busyBar_->setVisible(true);
    });
    connect(header, &QHeaderView::sectionClicked, this, &FileListWindow::onHeaderClicked);
    connect(header, &QHeaderView::sectionResized, this, [this](int section) {
        if (resizingColumns_) return;
        if (section != FileListModel::NameColumn && section != FileListModel::FolderColumn) return;
        const int nameWidth = table_->columnWidth(FileListModel::NameColumn);
        const int folderWidth = table_->columnWidth(FileListModel::FolderColumn);
        if (nameWidth + folderWidth > 0) nameShare_ = static_cast<double>(nameWidth) / (nameWidth + folderWidth);
    });
    // Not QAbstractItemView::activated: some styles activate on a single click.
    connect(table_, &QTableView::doubleClicked, this, [this](const QModelIndex &index) {
        showInMainWindow(fileAt(index.row()));
    });
    connect(table_, &QWidget::customContextMenuRequested, this, &FileListWindow::showContextMenu);
    connect(rankCheck_, &QCheckBox::toggled, this, [this]() {
        if (queryApplied_ && query_.needsNames()) startFilter();
    });
    syncSortIndicator();

    attachToHub(hub);
}

void FileListWindow::attachToHub(FileListHub *hub) {
    hub_ = hub;
    connect(hub_, &FileListHub::removalBusyChanged, this, &FileListWindow::updateActions);
    const bool incomplete = hub_->entries()[root_].hasIncompleteTotal();
    coverageLabel_->setText(incomplete ? coverageWarning() : QString());
    coverageLabel_->setVisible(incomplete);
    if (hub_->index() || hub_->indexFailed()) {
        onIndexReady();
    } else {
        connect(hub_, &FileListHub::indexReady, this, &FileListWindow::onIndexReady);
        startBusy(tr("Building file index…"));
        hub_->ensureIndex();
    }
}

FileListWindow::~FileListWindow() {
    ++cancel_;
    if (hub_) {
        // A child confirmation can release the reservation while QWidget destroys its children.
        disconnect(hub_, nullptr, this, nullptr);
        hub_->joinJobs(this);
        hub_->windowDestroyed(this);
    }
}

void FileListWindow::changeEvent(QEvent *event) {
    if (event->type() == QEvent::PaletteChange) updateFilterButtons();
    QWidget::changeEvent(event);
}

bool FileListWindow::eventFilter(QObject *watched, QEvent *event) {
    if (watched == rootLabel_ && event->type() == QEvent::Resize) updateRootLabel();
    if (table_ && watched == table_->viewport() && event->type() == QEvent::Resize) resizeNameAndFolderColumns();
    // When Copy is disabled QTableView would still copy the current cell as text.
    if (watched == table_ && event->type() == QEvent::KeyPress && !selection_->count()
        && static_cast<QKeyEvent *>(event)->matches(QKeySequence::Copy))
        return true;
    return QWidget::eventFilter(watched, event);
}

void FileListWindow::updateRootLabel() {
    rootLabel_->setText(rootLabel_->fontMetrics().elidedText(rootPath_, Qt::ElideMiddle, rootLabel_->contentsRect().width()));
}

void FileListWindow::resizeNameAndFolderColumns() {
    const int viewportWidth = table_->viewport()->width();
    if (viewportWidth <= 0) return;

    int fixedWidth = 0;
    for (int column = 0; column < FileListModel::ColumnCount; ++column) {
        if (column != FileListModel::NameColumn && column != FileListModel::FolderColumn)
            fixedWidth += table_->columnWidth(column);
    }

    const int available = viewportWidth - fixedWidth;
    int nameWidth = minNameWidth_;
    int folderWidth = minFolderWidth_;
    if (available > minNameWidth_ + minFolderWidth_) {
        nameWidth = std::clamp(qRound(available * nameShare_), minNameWidth_, available - minFolderWidth_);
        folderWidth = available - nameWidth;
    }

    resizingColumns_ = true;
    if (table_->columnWidth(FileListModel::NameColumn) != nameWidth) table_->setColumnWidth(FileListModel::NameColumn, nameWidth);
    if (table_->columnWidth(FileListModel::FolderColumn) != folderWidth)
        table_->setColumnWidth(FileListModel::FolderColumn, folderWidth);
    resizingColumns_ = false;
}

void FileListWindow::focusSearch() {
    searchEdit_->setFocus(Qt::ShortcutFocusReason);
    searchEdit_->selectAll();
}

EntryRef FileListWindow::fileAt(int viewRow) const {
    if (!index_) return kNoEntry;
    const std::optional<uint32_t> fileRow = model_->fileRowAt(viewRow);
    return fileRow ? index_->fileRef(*fileRow) : kNoEntry;
}

void FileListWindow::showInMainWindow(EntryRef ref) {
    if (hub_ && ref.valid()) hub_->requestShowEntry(ref);
}

void FileListWindow::buildActions(QToolButton *button) {
    actionsMenu_ = new QMenu(button);
    button->setText(tr("Actions"));
    button->setMenu(actionsMenu_);
    selectAllAction_ = actionsMenu_->addAction(tr("Select All"));
    selectAllAction_->setShortcut(QKeySequence::SelectAll);
    invertAction_ = actionsMenu_->addAction(tr("Invert Selection"));
    clearAction_ = actionsMenu_->addAction(tr("Clear Selection"));
    actionsMenu_->addSeparator();
    showAction_ = actionsMenu_->addAction(tr("Show in Main Window"));
    showAction_->setShortcuts({QKeySequence(Qt::Key_Return), QKeySequence(Qt::Key_Enter)});
    showInFileManagerAction_ =
        actionsMenu_->addAction(themedIcon(this, QStringLiteral("system-file-manager-symbolic"), QStyle::SP_DirOpenIcon),
                                tr("Show in File Manager"));
    showInFileManagerAction_->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O));
    actionsMenu_->addSeparator();
    const QIcon copyIcon = themedIcon(this, QStringLiteral("edit-copy-symbolic"), QStyle::SP_FileIcon);
    copyAction_ = actionsMenu_->addAction(copyIcon, tr("Copy"));
    copyAction_->setShortcuts(QKeySequence::Copy);
    copyPathAction_ = actionsMenu_->addAction(copyIcon, tr("Copy Path"));
    copyPathAction_->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_C));
    actionsMenu_->addSeparator();
    trashAction_ = actionsMenu_->addAction(themedIcon(this, QStringLiteral("user-trash-symbolic"), QStyle::SP_TrashIcon),
                                           tr("Move to Trash…"));
    trashAction_->setShortcut(QKeySequence(Qt::Key_Delete));
    deleteAction_ =
        actionsMenu_->addAction(themedIcon(this, QStringLiteral("edit-delete-symbolic"), QStyle::SP_DialogDiscardButton),
                                tr("Delete Permanently…"));
    deleteAction_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Delete));
    trashAction_->setAutoRepeat(false);
    deleteAction_->setAutoRepeat(false);
    connect(trashAction_, &QAction::triggered, this, [this] { requestRemoval(false); });
    connect(deleteAction_, &QAction::triggered, this, [this] { requestRemoval(true); });
    for (QAction *action :
         {selectAllAction_, showAction_, showInFileManagerAction_, copyAction_, copyPathAction_, trashAction_, deleteAction_}) {
        action->setShortcutContext(Qt::WidgetShortcut);
        table_->addAction(action);
    }
    connect(selectAllAction_, &QAction::triggered, this, [this] { selection_->selectAll(); });
    connect(invertAction_, &QAction::triggered, selection_, &FileListSelection::invert);
    connect(clearAction_, &QAction::triggered, selection_, &QItemSelectionModel::clearSelection);
    connect(showAction_, &QAction::triggered, this, [this] { showInMainWindow(fileAt(table_->currentIndex().row())); });
    connect(showInFileManagerAction_, &QAction::triggered, this, [this] { showInFileManager(this, selectedPaths()); });
    connect(copyAction_, &QAction::triggered, this, [this] { copyFilesToClipboard(selectedPaths()); });
    connect(copyPathAction_, &QAction::triggered, this, [this] { copyPathsToClipboard(selectedPaths()); });
    connect(selection_, &QItemSelectionModel::selectionChanged, this, &FileListWindow::updateActions);
    connect(selection_, &QItemSelectionModel::currentRowChanged, this, &FileListWindow::updateActions);
    connect(model_, &QAbstractItemModel::modelReset, this, &FileListWindow::updateActions);
    updateActions();
}

void FileListWindow::updateActions() {
    // Both entry points share this popup. Never leave it open against a different selection or snapshot.
    if (actionsMenu_->isVisible()) actionsMenu_->close();
    const int count = selection_->count();
    selectAllAction_->setEnabled(model_->rowCount() > 0);
    invertAction_->setEnabled(model_->rowCount() > 0);
    showAction_->setEnabled(count && fileAt(selection_->currentIndex().row()).valid());
    for (QAction *action : {clearAction_, showInFileManagerAction_, copyAction_, copyPathAction_})
        action->setEnabled(count > 0);
    const bool removable = count && hub_ && published_ && !debounceTimer_->isActive() && !hub_->removalBusy();
    trashAction_->setEnabled(removable);
    deleteAction_->setEnabled(removable);
    copyPathAction_->setText(count > 1 ? tr("Copy Paths") : tr("Copy Path"));
    selectionLabel_->setText(count ? tr("%1 selected · %2").arg(QLocale().toString(count), formatListSize(selection_->size()))
                                   : QString());
}

void FileListWindow::requestRemoval(bool permanent) {
    if (!hub_ || !published_ || debounceTimer_->isActive() || hub_->removalBusy() || !selection_->count()) return;
    std::vector<EntryRef> refs;
    refs.reserve(selection_->count());
    for (const auto &range : selection_->mainSelection())
        for (int row = range.top(); row <= range.bottom(); ++row)
            refs.push_back(fileAt(row));
    const bool all = refs.size() == model_->snapshot()->rows->size();
    emit hub_->removalRequested(this, std::move(refs), permanent, all);
}

QStringList FileListWindow::selectedPaths() {
    QStringList paths;
    if (!hub_) return paths;
    paths.reserve(selection_->count());
    for (const auto &range : selection_->mainSelection()) {
        for (int row = range.top(); row <= range.bottom(); ++row) {
            const QByteArray bytes = entryPathBytes(hub_->entries(), hub_->names(), fileAt(row));
            const QString path = QString::fromUtf8(bytes);
            // A replacement character could point to a different file.
            if (QFile::encodeName(path) != bytes) {
                auto *warning = new QMessageBox(
                    QMessageBox::Warning,
                    tr("Find Files"),
                    tr("A selected path cannot be represented exactly. No paths were copied or sent to the file manager."),
                    QMessageBox::Ok,
                    this);
                warning->setAttribute(Qt::WA_DeleteOnClose);
                warning->open();
                return {};
            }
            paths.append(path);
        }
    }
    return paths;
}

void FileListWindow::showContextMenu(QPoint pos) {
    const QModelIndex index = table_->indexAt(pos);
    if (!hub_ || !fileAt(index.row()).valid()) return;
    selection_->setCurrentIndex(index,
                                selection_->isSelected(index) ? QItemSelectionModel::NoUpdate
                                                              : QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    actionsMenu_->popup(table_->viewport()->mapToGlobal(pos));
}

void FileListWindow::cancelJobs() {
    ++cancel_;
}

void FileListWindow::detachFromHub(bool refreshing) {
    if (refreshing) {
        const int vertical = table_->verticalScrollBar()->value();
        const int row = table_->rowAt(0);
        refreshAnchor_ = ScrollAnchor{vertical ? fileAt(row) : kNoEntry,
                                      vertical,
                                      table_->horizontalScrollBar()->value(),
                                      row < static_cast<int>(model_->rowMap().mainStart())};
        showStatus(tr("Updating results…"));
        setEnabled(false);
    }
    emit detached();
    published_ = false;
    filterRunning_ = false;
    queryApplied_ = false;
    pendingSnapshot_.reset();
    typePicker_->invalidateCounts();
    if (hub_) disconnect(hub_, nullptr, this, nullptr);
    hub_ = nullptr;
    ready_ = false;
    debounceTimer_->stop();
    // The Type menu counts files in the stores: no more of it once detached.
    typeMenu_->hide();
    modifiedMenu_->hide();
    actionsMenu_->hide();
    stopBusy();
    model_->clear();
    index_.reset();
}

void FileListWindow::onIndexReady() {
    if (ready_ || !hub_) return;
    stopBusy();

    index_ = hub_->index();
    if (!index_) {
        setEnabled(true);
        showStatus(tr("The file index could not be built."));
        return;
    }
    const std::optional<uint32_t> rootDir = index_->dirIndexOf(root_);
    if (!rootDir) {
        index_.reset();
        setEnabled(true);
        showStatus(tr("This folder is not part of the scan."));
        return;
    }

    rootDir_ = *rootDir;
    totalFiles_ = index_->rowsUnder(rootDir_, ListMode::Files).size();
    model_->setSource(index_, rootDir_);
    ready_ = true;
    applyQuery(true);
}

void FileListWindow::onHeaderClicked(int section) {
    const SortKey key = FileListModel::sortKeyFor(section);
    if (key != SortKey::None) {
        sort_.descending = key == sort_.key ? !sort_.descending : defaultDescending(key);
        sort_.key = key;
    }
    // QHeaderView moves or flips the indicator on its own; it shows the published order until the
    // re-sorted snapshot is published.
    syncSortIndicator();
    if (key != SortKey::None) startSort();
}

void FileListWindow::syncSortIndicator() {
    const SortSpec shown = model_->snapshot()->sort;
    table_->horizontalHeader()->setSortIndicator(FileListModel::columnFor(shown.key),
                                                 shown.descending ? Qt::DescendingOrder : Qt::AscendingOrder);
}

QueryRequest FileListWindow::makeRequest(uint64_t ticket) const {
    QueryRequest request;
    request.index = index_.get();
    request.entries = &hub_->entries();
    request.names = &hub_->names();
    request.rootDir = rootDir_;
    request.mode = ListMode::Files;
    request.sort = sort_;
    request.threadCount = hub_->threadCount();
    request.cancel = CancelTicket{&cancel_, ticket};
    return request;
}

void FileListWindow::applyQuery(bool force) {
    ParsedQuery parsed = parseFileQuery(searchEdit_->text().toStdString());
    if (parsed.diagnostics.empty()) {
        diagnosticLabel_->clear();
        diagnosticLabel_->setVisible(false);
    } else {
        diagnosticLabel_->setText(QString::fromStdString(parsed.diagnostics.front().message));
        diagnosticLabel_->setVisible(true);
    }

    parsed.query.typeFilter = typeFilter_;
    parsed.query.modifiedTime = modifiedTime_;
    parsed.query.scope = filenameOnlyCheck_->isChecked() ? TextScope::FileName : TextScope::RelativePath;

    if (!force && queryApplied_ && sameQuery(parsed.query, query_)) {
        updateActions();
        return;
    }
    selection_->clear();
    query_ = std::move(parsed.query);
    queryApplied_ = true;
    startFilter();
}

void FileListWindow::setTypeFilter(TypeFilter filter) {
    typeFilter_ = filter;
    updateFilterButtons();
    debounceTimer_->stop();
    applyQuery(false);
}

void FileListWindow::setModifiedFilter(ModifiedPreset preset, std::optional<ModifiedTimeRange> range) {
    modifiedPreset_ = range ? preset : ModifiedPreset::Any;
    modifiedTime_ = range;
    updateFilterButtons();
    debounceTimer_->stop();
    applyQuery(false);
}

void FileListWindow::buildTypeMenu() {
    typeMenu_ = new QMenu(typeButton_);
    typePicker_ = new FileTypePicker(nullptr);
    auto *pickerAction = new QWidgetAction(typeMenu_);
    pickerAction->setDefaultWidget(typePicker_); // owns the picker
    typeMenu_->addAction(pickerAction);
    typeButton_->setMenu(typeMenu_);

    connect(typeMenu_, &QMenu::aboutToShow, this, &FileListWindow::prepareTypeMenu);
    connect(typePicker_, &FileTypePicker::picked, this, [this](TypeFilter filter) {
        typeMenu_->hide();
        setTypeFilter(filter);
    });
    auto *clear = new QShortcut(QKeySequence(Qt::Key_Delete), typeButton_, this, [this]() { setTypeFilter(TypeFilter::none()); });
    clear->setContext(Qt::WidgetShortcut);
}

void FileListWindow::prepareTypeMenu() {
    if (!typePicker_->hasCounts() && hub_) {
        FileCategoryCounter counter(hub_->entries());
        counter.countTree(root_);
        typePicker_->setCounts(counter.items(), counter.typeItems(), ThemeColors::fromPalette(palette()));
    }
    typePicker_->reset(typeFilter_);
}

void FileListWindow::buildModifiedMenu() {
    modifiedMenu_ = new QMenu(modifiedButton_);
    modifiedMenu_->setToolTipsVisible(true);
    auto *group = new QActionGroup(modifiedMenu_);
    const auto addPreset = [this, group](ModifiedPreset preset) {
        QAction *action = modifiedMenu_->addAction(modifiedPresetLabel(preset));
        action->setCheckable(true);
        action->setData(static_cast<int>(preset));
        group->addAction(action);
        connect(action, &QAction::triggered, this, [this, preset]() {
            if (preset != ModifiedPreset::Custom) {
                setModifiedFilter(preset, modifiedPresetRange(preset, QDateTime::currentDateTime()));
                return;
            }
            // After the menu has closed and the button is released.
            QMetaObject::invokeMethod(this, &FileListWindow::editModifiedRange, Qt::QueuedConnection);
        });
    };
    addPreset(ModifiedPreset::Any);
    modifiedMenu_->addSeparator();
    for (const ModifiedPreset preset :
         {ModifiedPreset::Today, ModifiedPreset::Last7Days, ModifiedPreset::Last30Days, ModifiedPreset::Last12Months})
        addPreset(preset);
    modifiedMenu_->addSeparator();
    for (const ModifiedPreset preset :
         {ModifiedPreset::OlderThan1Year, ModifiedPreset::OlderThan2Years, ModifiedPreset::OlderThan5Years})
        addPreset(preset);
    modifiedMenu_->addSeparator();
    addPreset(ModifiedPreset::Custom);
    modifiedButton_->setMenu(modifiedMenu_);

    // Checks the current choice; the tooltips show the range each preset would pick now.
    connect(modifiedMenu_, &QMenu::aboutToShow, this, [this]() {
        const QDateTime now = QDateTime::currentDateTime();
        for (QAction *action : modifiedMenu_->actions()) {
            if (action->isSeparator()) continue;
            const auto preset = static_cast<ModifiedPreset>(action->data().toInt());
            action->setChecked(preset == modifiedPreset_);
            if (const std::optional<ModifiedTimeRange> range = modifiedPresetRange(preset, now))
                action->setToolTip(describeModifiedRange(*range));
            else if (preset == ModifiedPreset::Custom)
                action->setToolTip(tr("Pick the first and the last minute"));
            else
                action->setToolTip(tr("No time filter"));
        }
    });
    auto *clear = new QShortcut(QKeySequence(Qt::Key_Delete), modifiedButton_, this, [this]() {
        setModifiedFilter(ModifiedPreset::Any, std::nullopt);
    });
    clear->setContext(Qt::WidgetShortcut);
}

void FileListWindow::editModifiedRange() {
    if (!hub_) return;
    auto *dialog = new ModifiedRangeDialog(modifiedTime_, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(this, &FileListWindow::detached, dialog, &QDialog::reject);
    connect(dialog, &QDialog::accepted, this, [this, dialog] { setModifiedFilter(ModifiedPreset::Custom, dialog->range()); });
    dialog->open();
}

void FileListWindow::updateFilterButtons() {
    // Native styles can lighten the button face, so use less highlight behind light text.
    const QColor base = palette().color(QPalette::Button);
    const QColor highlight = palette().color(QPalette::Highlight);
    const int weight = palette().color(QPalette::ButtonText).lightness() > 127 ? 2 : 1;
    const auto tint = [weight](int button, int accent) {
        return (weight * button + accent) / (weight + 1);
    };
    QPalette active;
    active.setColor(
        QPalette::Button,
        QColor(tint(base.red(), highlight.red()), tint(base.green(), highlight.green()), tint(base.blue(), highlight.blue())));
    typeButton_->setPalette(typeFilter_.active() ? active : QPalette{});
    modifiedButton_->setPalette(modifiedTime_ ? active : QPalette{});

    const QColor border = palette().color(QPalette::Mid);
    const ThemeColors colors = ThemeColors::fromPalette(palette());
    const QString clearHint = tr("Delete clears the filter.");
    switch (typeFilter_.kind) {
    case TypeFilter::Kind::None:
        typeButton_->setText(tr("Type"));
        typeButton_->setIcon({});
        typeButton_->setToolTip(tr("Show only the regular files of one category or file type"));
        break;
    case TypeFilter::Kind::Category: {
        const QString category = QString::fromUtf8(FileCategorizer::displayCategoryName(typeFilter_.category));
        typeButton_->setText(category);
        typeButton_->setIcon(colorSwatchIcon(colors.colorForFileCategory(typeFilter_.category), border, devicePixelRatioF()));
        typeButton_->setToolTip(tr("Regular files of every type in the %1 category\n%2").arg(category, clearHint));
        break;
    }
    case TypeFilter::Kind::FileType: {
        const FileCategory categoryId = FileCategorizer::categoryForType(typeFilter_.fileType);
        const QString category = QString::fromUtf8(FileCategorizer::displayCategoryName(categoryId));
        const QString type = formatFileTypeLabel(typeFilter_.fileType);
        typeButton_->setText(type);
        typeButton_->setIcon(colorSwatchIcon(colors.colorForFileCategory(categoryId), border, devicePixelRatioF()));
        typeButton_->setToolTip(tr("Regular files of type %1 (%2 category)\n%3").arg(type, category, clearHint));
        break;
    }
    }

    typeButton_->setAccessibleName(typeFilter_.active() ? tr("Type: %1").arg(typeButton_->text()) : tr("Type"));

    if (!modifiedTime_) {
        modifiedButton_->setText(tr("Modified"));
        modifiedButton_->setAccessibleName(tr("Modified"));
        modifiedButton_->setToolTip(tr("Show only the regular files modified in a time range"));
        return;
    }
    const bool custom = modifiedPreset_ == ModifiedPreset::Custom;
    modifiedButton_->setText(custom ? tr("Custom range") : modifiedPresetLabel(modifiedPreset_));
    modifiedButton_->setAccessibleName(
        tr("Modified: %1").arg(custom ? formatModifiedRange(*modifiedTime_) : modifiedButton_->text()));
    modifiedButton_->setToolTip(tr("%1 (regular files only)\n%2").arg(describeModifiedRange(*modifiedTime_), clearHint));
}

void FileListWindow::startFilter() {
    if (!hub_ || !ready_) return;

    const uint64_t ticket = ++cancel_;
    filterRunning_ = true;
    pendingSnapshot_.reset();
    published_ = false;
    updateActions();
    startBusy(tr("Searching…"));

    struct State {
        bool invalid = false;
        std::shared_ptr<const FileListSnapshot> snapshot; // null when cancelled or invalid
    };
    auto state = std::make_shared<State>();
    auto query = std::make_shared<const FileQuery>(query_);
    QueryRequest request = makeRequest(ticket);
    request.query = query.get();
    request.rankMatches = rankCheck_->isChecked();

    hub_->runJob(this, [state, request, query]() {
        QueryResult result = runFileQuery(request);
        state->invalid = result.invalid;
        if (result.cancelled || result.invalid) return;
        auto snapshot = std::make_shared<FileListSnapshot>();
        if (!sumBytes(result.rows, request, snapshot->size)) return;
        snapshot->rows = std::make_shared<const std::vector<uint32_t>>(std::move(result.rows));
        if (!result.ranking.empty()) snapshot->ranking = std::make_shared<const MatchRanking>(std::move(result.ranking));
        snapshot->query = query;
        snapshot->sort = request.sort;
        snapshot->pickStrip(request);
        state->snapshot = std::move(snapshot);
    }, [this, state, ticket]() {
        if (cancel_.load() != ticket) return; // a newer job owns the busy state
        if (!state->snapshot) {
            filterRunning_ = false;
            stopBusy();
            setEnabled(true);
            queryApplied_ = false;
            if (state->invalid) showStatus(tr("The search could not be run."));
            return;
        }
        if (sameSort(state->snapshot->sort, sort_)) {
            publish(state->snapshot);
            return;
        }
        // A header was clicked while the filter ran: keep its result and apply the latest sort to it.
        pendingSnapshot_ = state->snapshot;
        startSort();
    });
}

void FileListWindow::startSort() {
    if (!hub_ || !ready_ || !queryApplied_) return;
    // A running filter re-sorts its own result by the latest sort_ when it finishes (see startFilter).
    if (filterRunning_ && !pendingSnapshot_) return;

    const uint64_t ticket = ++cancel_;
    published_ = false;
    updateActions();
    startBusy(tr("Sorting…"));

    // Immutable snapshot: the model keeps showing it while the worker sorts a copy of its rows and re-picks
    // the strip from the same ranking, so rows and strip are published together.
    const std::shared_ptr<const FileListSnapshot> source = pendingSnapshot_ ? pendingSnapshot_ : model_->snapshot();
    auto sorted = std::make_shared<std::shared_ptr<const FileListSnapshot>>();
    const QueryRequest request = makeRequest(ticket);

    hub_->runJob(this, [sorted, source, request]() {
        std::vector<uint32_t> rows(*source->rows);
        if (sortFileRows(rows, request).cancelled) return;
        auto snapshot = std::make_shared<FileListSnapshot>(*source);
        snapshot->rows = std::make_shared<const std::vector<uint32_t>>(std::move(rows));
        snapshot->sort = request.sort;
        snapshot->pickStrip(request);
        *sorted = std::move(snapshot);
    }, [this, sorted, ticket]() {
        if (cancel_.load() != ticket) return;
        if (!*sorted) {
            filterRunning_ = false;
            pendingSnapshot_.reset();
            queryApplied_ = false;
            setEnabled(true);
            stopBusy();
            return;
        }
        publish(*sorted);
    });
}

void FileListWindow::publish(std::shared_ptr<const FileListSnapshot> snapshot) {
    filterRunning_ = false;
    pendingSnapshot_.reset();
    stopBusy();
    // Only the order or the Best matches strip changed. The window keeps one index and root until detach.
    published_ = true;
    const bool preserve = !refreshAnchor_ && sameQuery(*model_->snapshot()->query, *snapshot->query);
    FileListViewState state;
    if (preserve) state = selection_->save(index_->rowsUnder(rootDir_, ListMode::Files));
    model_->setSnapshot(std::move(snapshot));
    updateSectionSpans();
    syncSortIndicator();
    if (refreshAnchor_) {
        const auto anchor = *refreshAnchor_;
        refreshAnchor_.reset();
        setEnabled(true);
        // The intermediate empty model reset the scroll range to zero. Let Qt
        // compute the new range before clamping either scroll position.
        table_->doItemsLayout();
        table_->verticalScrollBar()->setValue(anchor.vertical);
        if (anchor.top.valid()) {
            // Stay in the main list even if the same file also appears in Best matches.
            const int first = anchor.inStrip ? 0 : static_cast<int>(model_->rowMap().mainStart());
            for (int row = first; row < model_->rowCount(); ++row) {
                if (fileAt(row) == anchor.top) {
                    table_->scrollTo(model_->index(row, 0), QAbstractItemView::PositionAtTop);
                    break;
                }
            }
        }
        table_->horizontalScrollBar()->setValue(anchor.horizontal);
    } else if (preserve)
        selection_->restore(state);
    else
        table_->scrollToTop();
    updateCounts();
}

// Section rows span the whole table width.
void FileListWindow::updateSectionSpans() {
    table_->clearSpans();
    const FileListRowMap &rows = model_->rowMap();
    if (!rows.hasSections()) return;
    for (const size_t row : {FileListRowMap::stripSectionRow(), rows.mainSectionRow()})
        table_->setSpan(static_cast<int>(row), 0, 1, FileListModel::ColumnCount);
}

void FileListWindow::startBusy(const QString &text) {
    busyLabel_->setText(text);
    if (!busyBar_->isVisible() && !busyTimer_->isActive()) busyTimer_->start();
}

void FileListWindow::stopBusy() {
    busyTimer_->stop();
    busyLabel_->setVisible(false);
    busyBar_->setVisible(false);
}

void FileListWindow::showStatus(const QString &text) {
    countsLabel_->setText(text);
}

// Counts result rows, never view rows: strip rows are copies of main rows.
void FileListWindow::updateCounts() {
    const QLocale locale;
    const FileListSnapshot &shown = *model_->snapshot();
    countsLabel_->setText(tr("%1 of %2 files · %3 shown")
                              .arg(locale.toString(static_cast<qulonglong>(shown.rows->size())),
                                   locale.toString(static_cast<qulonglong>(totalFiles_)),
                                   formatListSize(shown.size)));
}

} // namespace ldirstat
