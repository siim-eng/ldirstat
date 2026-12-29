#include "duplicateswindow.h"

#include "appsettings.h"
#include "clipboardutil.h"
#include "duplicatesearch.h"
#include "duplicatesmodel.h"
#include "entrytooltip.h"
#include "filelist/filelisthub.h"
#include "filemanager.h"
#include "iconutil.h"
#include "scanerrors.h"
#include "sizelimitedit.h"

#include <QAction>
#include <QCheckBox>
#include <QCloseEvent>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QScrollBar>
#include <QShortcut>
#include <QToolTip>
#include <QTreeView>
#include <QVBoxLayout>

#include <algorithm>
#include <unordered_set>

namespace ldirstat {
namespace {

constexpr int kProgressSteps = 1000;

int permille(uint64_t done, uint64_t total) {
    if (total == 0) return 0;
    return static_cast<int>(static_cast<double>(std::min(done, total)) / static_cast<double>(total) * kProgressSteps);
}

} // namespace

DuplicatesWindow::DuplicatesWindow(FileListHub &hub, EntryRef root, std::vector<std::string> devices)
    : QWidget(nullptr, Qt::Window),
      hub_(hub),
      root_(root),
      rootPath_(entryFullPath(hub.entries(), hub.names(), root)),
      devices_(std::move(devices)) {
    setWindowTitle(tr("Find Duplicate Files — %1").arg(rootPath_));
    auto *closeShortcut = new QShortcut(QKeySequence(Qt::Key_Escape), this, this, &QWidget::close);
    closeShortcut->setAutoRepeat(false);

    const AppSettings settings;
    auto *layout = new QVBoxLayout(this);
    auto *options = new QHBoxLayout;
    options->addWidget(new QLabel(tr("Minimum size:"), this));
    minimumSize_ = new SizeLimitEdit(loadDuplicatesMinimumSize(settings), this);
    minimumSize_->setMaximumWidth(420);
    options->addWidget(minimumSize_, 1);
    verifyCheck_ = new QCheckBox(tr("Compare byte by byte before reporting"), this);
    verifyCheck_->setChecked(settings.value(settingskeys::kDuplicatesVerifyBytes, false).toBool());
    verifyCheck_->setToolTip(
        tr("Reads matching files again and compares every byte. This takes longer. It protects against\n"
           "files that were deliberately crafted to look alike."));
    options->addWidget(verifyCheck_);
    options->addStretch(1);
    startButton_ = new QPushButton(tr("Start"), this);
    startButton_->setFocus();
    options->addWidget(startButton_);
    layout->addLayout(options);

    model_ = new DuplicatesModel(hub_.entries(), hub_.names(), root_, this);
    tree_ = new QTreeView(this);
    tree_->setModel(model_);
    tree_->setUniformRowHeights(true);
    tree_->setAlternatingRowColors(true);
    tree_->setAllColumnsShowFocus(true);
    tree_->setTextElideMode(Qt::ElideMiddle);
    tree_->setExpandsOnDoubleClick(true);
    tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    QHeaderView *header = tree_->header();
    header->setStretchLastSection(false);
    header->setSectionResizeMode(DuplicatesModel::FolderColumn, QHeaderView::Stretch);
    header->setSectionsClickable(true);
    header->setSortIndicatorShown(true);
    syncSortIndicator();
    connect(header, &QHeaderView::sectionClicked, this, &DuplicatesWindow::onHeaderClicked);
    const QFontMetrics metrics = tree_->fontMetrics();
    const int sortArrow = style()->pixelMetric(QStyle::PM_HeaderMarkSize, nullptr, header);
    const auto fitColumn = [&](int column, int contentWidth) {
        tree_->setColumnWidth(column, std::max(contentWidth, header->sectionSizeHint(column) + sortArrow));
    };
    tree_->setColumnWidth(DuplicatesModel::NameColumn, 260);
    fitColumn(DuplicatesModel::SizeColumn, metrics.horizontalAdvance(QStringLiteral("9999.9 GB")) + 20);
    fitColumn(DuplicatesModel::CopiesColumn, metrics.horizontalAdvance(tr("Copy 10 · hard link")) + 30);
    fitColumn(DuplicatesModel::SavingsColumn, metrics.horizontalAdvance(QStringLiteral("9999.9 GB")) + 20);
    tree_->setColumnWidth(DuplicatesModel::ModifiedColumn, metrics.horizontalAdvance(QStringLiteral("2099-12-31 23:59")) + 24);
    layout->addWidget(tree_, 1);

    if (hub_.entries()[root_].hasIncompleteTotal()) layout->addWidget(new QLabel(coverageWarning(), this));

    auto *statusLayout = new QHBoxLayout;
    statusLabel_ = new QLabel(this);
    statusLabel_->setWordWrap(true);
    statusLayout->addWidget(statusLabel_, 1);
    progressBar_ = new QProgressBar(this);
    progressBar_->setMaximumWidth(240);
    progressBar_->setVisible(false);
    statusLayout->addWidget(progressBar_);
    layout->addLayout(statusLayout);

    auto *footer = new QHBoxLayout;
    selectButton_ = new QPushButton(tr("Select"), this);
    auto *selectMenu = new QMenu(selectButton_);
    buildSelectMenu(selectMenu);
    selectButton_->setMenu(selectMenu);
    footer->addWidget(selectButton_);
    tickedLabel_ = new QLabel(this);
    footer->addWidget(tickedLabel_, 1);
    buildFileActions();
    for (QAction *action : {trashAction_, deleteAction_}) {
        auto *button = new QPushButton(action->icon(), action->text(), this);
        button->setAutoDefault(false);
        button->setToolTip(tr("Acts on the ticked files"));
        connect(button, &QPushButton::clicked, action, &QAction::trigger);
        connect(action, &QAction::enabledChanged, button, &QWidget::setEnabled);
        button->setEnabled(action->isEnabled());
        footer->addWidget(button);
    }
    layout->addLayout(footer);

    search_ = new DuplicateSearch(hub_.entries(), hub_.names(), hub_.scan(), this);
    connect(search_, &DuplicateSearch::progress, this, &DuplicatesWindow::showProgress);
    connect(search_, &DuplicateSearch::finished, this, &DuplicatesWindow::showResult);
    connect(startButton_, &QPushButton::clicked, this, &DuplicatesWindow::toggleSearch);
    connect(&hub_, &FileListHub::operationActiveChanged, this, &DuplicatesWindow::updateActions);
    connect(model_, &DuplicatesModel::ticksChanged, this, [this] {
        tree_->viewport()->update();
        updateActions();
    });
    connect(model_, &DuplicatesModel::lastFileKept, this, [this] {
        QToolTip::showText(QCursor::pos(), tr("At least one file in each group must stay unticked."), tree_);
    });
    connect(tree_, &QTreeView::doubleClicked, this, [this](const QModelIndex &index) {
        if (const EntryRef ref = model_->fileAt(index); ref.valid()) hub_.requestShowEntry(ref);
    });
    // The view itself ticks with Space only while the current cell is the one with the check box.
    auto *tickShortcut = new QShortcut(QKeySequence(Qt::Key_Space), tree_);
    tickShortcut->setContext(Qt::WidgetShortcut);
    tickShortcut->setAutoRepeat(false);
    connect(tickShortcut, &QShortcut::activated, this, [this] {
        const QModelIndex name = tree_->currentIndex().siblingAtColumn(DuplicatesModel::NameColumn);
        const bool ticked = name.data(Qt::CheckStateRole).toInt() == Qt::Checked;
        model_->setData(name, ticked ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole);
    });
    connect(tree_, &QWidget::customContextMenuRequested, this, &DuplicatesWindow::showContextMenu);
    connect(tree_->selectionModel(), &QItemSelectionModel::currentChanged, this, &DuplicatesWindow::updateActions);

    resize(std::min(1100, screen()->availableGeometry().width()), 620);
    updateStatus();
    updateActions();
}

DuplicatesWindow::~DuplicatesWindow() {
    // Child widgets are destroyed after this. A confirmation among them can still signal the hub.
    disconnect(&hub_, nullptr, this, nullptr);
    search_->abandon();
    hub_.setDuplicateSearchRunning(this, false);
}

void DuplicatesWindow::closeEvent(QCloseEvent *event) {
    // The hub changes the stores right after closing this window.
    search_->abandon();
    hub_.setDuplicateSearchRunning(this, false);
    QWidget::closeEvent(event);
}

void DuplicatesWindow::buildSelectMenu(QMenu *menu) {
    menu->addAction(tr("Keep Newest"), this, [this] { model_->tickAllBut(DuplicatesModel::Keep::Newest); });
    menu->addAction(tr("Keep Oldest"), this, [this] { model_->tickAllBut(DuplicatesModel::Keep::Oldest); });
    menu->addAction(tr("Keep Shortest Path"), this, [this] { model_->tickAllBut(DuplicatesModel::Keep::ShortestPath); });
    menu->addAction(tr("Tick All in a Folder…"), this, [this] {
        // Asynchronous: the window can be closed by a rescan while the dialog is open.
        auto *dialog = new QFileDialog(this, tr("Tick All in a Folder"), rootPath_);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setFileMode(QFileDialog::Directory);
        dialog->setOption(QFileDialog::ShowDirsOnly);
        connect(dialog, &QFileDialog::fileSelected, this, &DuplicatesWindow::tickFolder);
        dialog->open();
    });
    menu->addSeparator();
    menu->addAction(tr("Clear"), this, [this] { model_->clearTicks(); });
}

void DuplicatesWindow::buildFileActions() {
    fileMenu_ = new QMenu(this);
    showAction_ = fileMenu_->addAction(tr("Show in Main Window"));
    showAction_->setShortcuts({QKeySequence(Qt::Key_Return), QKeySequence(Qt::Key_Enter)});
    showInFileManagerAction_ =
        fileMenu_->addAction(themedIcon(this, QStringLiteral("system-file-manager-symbolic"), QStyle::SP_DirOpenIcon),
                             tr("Show in File Manager"));
    showInFileManagerAction_->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O));
    copyPathAction_ =
        fileMenu_->addAction(themedIcon(this, QStringLiteral("edit-copy-symbolic"), QStyle::SP_FileIcon), tr("Copy Path"));
    copyPathAction_->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_C));
    trashAction_ =
        new QAction(themedIcon(this, QStringLiteral("user-trash-symbolic"), QStyle::SP_TrashIcon), tr("Move to Trash…"), this);
    trashAction_->setShortcut(QKeySequence(Qt::Key_Delete));
    deleteAction_ = new QAction(themedIcon(this, QStringLiteral("edit-delete-symbolic"), QStyle::SP_DialogDiscardButton),
                                tr("Delete Permanently…"),
                                this);
    deleteAction_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Delete));
    for (QAction *action : {showAction_, showInFileManagerAction_, copyPathAction_, trashAction_, deleteAction_}) {
        action->setShortcutContext(Qt::WidgetShortcut);
        action->setAutoRepeat(false);
        tree_->addAction(action);
    }

    connect(showAction_, &QAction::triggered, this, [this] { hub_.requestShowEntry(currentFile()); });
    // A replacement character in a decoded path could point to a different file.
    const auto withPath = [this](const auto &use) {
        const QByteArray bytes = entryPathBytes(hub_.entries(), hub_.names(), currentFile());
        const QString path = QString::fromUtf8(bytes);
        if (QFile::encodeName(path) == bytes) {
            use(QStringList{path});
            return;
        }
        auto *warning = new QMessageBox(QMessageBox::Warning,
                                        tr("Find Duplicate Files"),
                                        tr("This path cannot be represented exactly."),
                                        QMessageBox::Ok,
                                        this);
        warning->setAttribute(Qt::WA_DeleteOnClose);
        warning->open();
    };
    connect(showInFileManagerAction_, &QAction::triggered, this, [this, withPath] {
        if (!hub_.canModifyLiveFiles()) return;
        withPath([this](const QStringList &paths) { showInFileManager(this, hub_.scan(), paths); });
    });
    connect(copyPathAction_, &QAction::triggered, this, [withPath] { withPath(copyPathsToClipboard); });
    connect(trashAction_, &QAction::triggered, this, [this] { requestRemoval(false); });
    connect(deleteAction_, &QAction::triggered, this, [this] { requestRemoval(true); });
}

void DuplicatesWindow::onHeaderClicked(int section) {
    if (DuplicatesModel::isSortable(section)) {
        const bool descending =
            section == model_->sortColumn() ? model_->sortOrder() == Qt::AscendingOrder : section != DuplicatesModel::NameColumn;
        model_->sort(section, descending ? Qt::DescendingOrder : Qt::AscendingOrder);
    }
    // QHeaderView moves the indicator on its own, also to a column that does not sort.
    syncSortIndicator();
}

void DuplicatesWindow::syncSortIndicator() {
    tree_->header()->setSortIndicator(model_->sortColumn(), model_->sortOrder());
}

void DuplicatesWindow::toggleSearch() {
    if (search_->running()) {
        search_->stop();
        stopping_ = true;
        updateActions();
        statusLabel_->setText(tr("Stopping…"));
        return;
    }
    if (!hub_.canModifyLiveFiles()) return;
    minimumSize_->commitText();
    AppSettings settings;
    settings.setValue(settingskeys::kDuplicatesMinimumSize, QVariant::fromValue<qulonglong>(minimumSize_->value()));
    settings.setValue(settingskeys::kDuplicatesVerifyBytes, verifyCheck_->isChecked());

    error_.clear();
    searched_ = false;
    model_->clear();
    search_->start(
        {.root = root_, .minSize = minimumSize_->value(), .verifyBytes = verifyCheck_->isChecked(), .devices = devices_});
    progressBar_->setRange(0, 0);
    progressBar_->setVisible(true);
    updateStatus();
    updateActions();
}

void DuplicatesWindow::showProgress(const DedupProgress &progress) {
    if (stopping_) return; // keep "Stopping…"
    progressBar_->setRange(0, kProgressSteps);
    const QLocale locale;
    const QString files = tr("%1 of %2 files").arg(locale.toString(progress.filesDone), locale.toString(progress.filesTotal));
    switch (progress.stage) {
    case DedupStage::Identify:
        statusLabel_->setText(tr("Step 1 of 3: Looking up files · %1").arg(files));
        progressBar_->setValue(permille(progress.filesDone, progress.filesTotal));
        break;
    case DedupStage::Sample:
        statusLabel_->setText(tr("Step 2 of 3: Comparing samples · %1").arg(files));
        progressBar_->setValue(permille(progress.filesDone, progress.filesTotal));
        break;
    case DedupStage::Hash:
        statusLabel_->setText(tr("Step 3 of 3: Reading whole files · %1 of %2")
                                  .arg(formatSizePrecise(progress.bytesDone), formatSizePrecise(progress.bytesTotal)));
        progressBar_->setValue(permille(progress.bytesDone, progress.bytesTotal));
        break;
    case DedupStage::Done: progressBar_->setValue(kProgressSteps); break;
    }
}

void DuplicatesWindow::showResult(const std::shared_ptr<DedupResult> &result, const QString &error) {
    error_ = error;
    searched_ = true;
    stopping_ = false;
    progressBar_->setVisible(false);
    model_->setResult(std::move(*result));
    updateStatus();
    updateActions();
}

void DuplicatesWindow::updateStatus() {
    if (search_->running()) {
        statusLabel_->setText(tr("Collecting files of equal size…"));
        return;
    }
    if (!searched_) {
        statusLabel_->setText(tr("Press Start to look for files with the same content. Files are read only after that."));
        return;
    }
    if (!error_.isEmpty()) {
        statusLabel_->setText(tr("The search failed: %1").arg(error_));
        return;
    }
    const DedupResult &result = model_->result();
    const QLocale locale;
    QString text =
        result.groups.empty()
            ? tr("No duplicates found")
            : (result.groups.size() == 1 ? tr("%1 group · up to %2 can be freed") : tr("%1 groups · up to %2 can be freed"))
                  .arg(locale.toString(result.groups.size()), formatSizePrecise(model_->reclaimableBytes()));
    if (result.filesSkipped) text += tr(" · %1 files skipped (unreadable or changed)").arg(locale.toString(result.filesSkipped));
    if (!result.complete) text += tr("\nThe search was stopped early. Only groups that were checked completely are listed.");
    statusLabel_->setText(text);
}

void DuplicatesWindow::updateActions() {
    const bool running = search_->running();
    hub_.setDuplicateSearchRunning(this, running);
    startButton_->setText(running ? tr("Stop") : tr("Start"));
    startButton_->setEnabled(running ? !stopping_ : hub_.canModifyLiveFiles());
    model_->setTicksLocked(hub_.operationActive());
    minimumSize_->setEnabled(!running);
    verifyCheck_->setEnabled(!running);
    selectButton_->setEnabled(!running && !hub_.operationActive() && !model_->result().groups.empty());

    const size_t count = model_->tickedCount();
    tickedLabel_->setText(
        count ? tr("%1 ticked · frees up to %2").arg(QLocale().toString(count), formatSizePrecise(model_->tickedBytes()))
              : QString());
    const bool file = currentFile().valid();
    for (QAction *action : {showAction_, copyPathAction_})
        action->setEnabled(file);
    showInFileManagerAction_->setEnabled(file && hub_.canModifyLiveFiles());
    const bool removable = count > 0 && !running && hub_.canModifyLiveFiles();
    trashAction_->setEnabled(removable);
    deleteAction_->setEnabled(removable);
}

void DuplicatesWindow::requestRemoval(bool permanent) {
    if (model_->tickedCount() == 0 || search_->running() || !hub_.canModifyLiveFiles()) return;
    emit removalRequested(model_->tickedFiles(), model_->removalChecks(), permanent);
}

void DuplicatesWindow::applyRemoval(std::span<const EntryRef> removed, std::span<const DuplicateCheck> checks) {
    // The reset collapses every group and scrolls to the top. Any file identifies a group that remains.
    std::unordered_set<uint32_t> expanded;
    for (int row = 0; row < model_->rowCount(); ++row) {
        const QModelIndex group = model_->index(row, 0);
        if (!tree_->isExpanded(group)) continue;
        for (int file = 0; file < model_->rowCount(group); ++file)
            expanded.insert(model_->fileAt(model_->index(file, 0, group)).value);
    }
    const int scroll = tree_->verticalScrollBar()->value();
    model_->applyRemoval(removed, checks);
    for (int row = 0; row < model_->rowCount(); ++row) {
        const QModelIndex group = model_->index(row, 0);
        if (expanded.contains(model_->fileAt(model_->index(0, 0, group)).value)) tree_->expand(group);
    }
    tree_->verticalScrollBar()->setValue(scroll);
    updateStatus();
    updateActions();
}

EntryRef DuplicatesWindow::currentFile() const {
    return model_->fileAt(tree_->currentIndex());
}

EntryRef DuplicatesWindow::folderAt(const QString &path) const {
    const QByteArray target = QFile::encodeName(path);
    const QByteArray root = entryPathBytes(hub_.entries(), hub_.names(), root_);
    if (target != root && !target.startsWith(root.endsWith('/') ? root : root + '/')) return kNoEntry;

    EntryRef dir = root_;
    for (const QByteArray &part : target.mid(root.size()).split('/')) {
        if (part.isEmpty()) continue;
        EntryRef child = hub_.entries()[dir].firstChild;
        const std::string_view name(part.constData(), static_cast<size_t>(part.size()));
        while (child.valid() && (!hub_.entries()[child].isDir() || hub_.names().get(hub_.entries()[child].name) != name))
            child = hub_.entries()[child].nextSibling;
        if (!child.valid()) return kNoEntry;
        dir = child;
    }
    return dir;
}

void DuplicatesWindow::tickFolder(const QString &path) {
    // A search or removal can have started while the folder dialog was open.
    if (search_->running() || hub_.operationActive()) return;
    const EntryRef folder = folderAt(path);
    QString message;
    if (!folder.valid()) {
        message = tr("\"%1\" is not part of this search.").arg(path);
    } else if (const size_t limited = model_->tickFolder(folder)) {
        message = tr("Every remaining file is in this folder. One stays unticked in each of these groups: %1")
                      .arg(QLocale().toString(limited));
    }
    if (message.isEmpty()) return;
    auto *box = new QMessageBox(QMessageBox::Information, tr("Tick All in a Folder"), {}, QMessageBox::Ok, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setText(message);
    box->open();
}

void DuplicatesWindow::showContextMenu(QPoint pos) {
    const QModelIndex index = tree_->indexAt(pos);
    if (!model_->fileAt(index).valid()) return;
    tree_->setCurrentIndex(index);
    fileMenu_->popup(tree_->viewport()->mapToGlobal(pos));
}

} // namespace ldirstat
