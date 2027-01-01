#include "mainwindow.h"
#include "appsettings.h"
#include "mainwindowbuilder.h"

#include "capacityformat.h"
#include "clipboardutil.h"
#include "dedup/duplicateswindow.h"
#include "dirlistview.h"
#include "entrytooltip.h"
#include "filecategorystatsdialog.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistwindow.h"
#include "filemanager.h"
#include "fileremoval.h"
#include "graphwidget.h"
#include "jobprogressdialog.h"
#include "modifiedtimehistogramdialog.h"
#include "mountspacebar.h"
#include "recentdirectories.h"
#include "scanerrors.h"
#include "scanfile.h"
#include "scanprogresswidget.h"
#include "startuppath.h"
#include "welcomewidget.h"
#include "windowsettings.h"
#include "zfspools.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWindow>

#include <algorithm>
#include <atomic>

namespace ldirstat {
namespace {

// Does not wait for the user. The text can contain file names, so it is never formatted.
void showWarning(QWidget *parent, const QString &title, const QString &text) {
    auto *box = new QMessageBox(QMessageBox::Warning, title, {}, QMessageBox::Ok, parent);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setText(text);
    box->open();
}

} // namespace

MainWindow::MainWindow(QWidget *parent, bool loadWelcome)
    : QMainWindow(parent),
      scanner_(entryStore_, nameStore_) {
    fileListHub_ = new FileListHub(entryStore_, nameStore_, scanInfo_, this);
    MainWindowBuilder::build(this);
    if (isMaximized() || isFullScreen()) pendingNormalGeometry_ = normalGeometry();
    qApp->installEventFilter(this);

    themeColors_ = ThemeColors::fromPalette(palette());
    dirListView_->setThemeColors(themeColors_);
    if (graphTypeStack_) {
        for (int i = 0; i < graphTypeStack_->count(); ++i) {
            auto *widget = qobject_cast<GraphWidget *>(graphTypeStack_->widget(i));
            if (widget) widget->setThemeColors(themeColors_);
        }
    }

    connect(fileListHub_, &FileListHub::showEntryRequested, this, &MainWindow::showFileListEntry);

    connect(fileListHub_, &FileListHub::duplicateSearchRunningChanged, this, &MainWindow::updateActions);
    connect(fileListHub_,
            &FileListHub::removalRequested,
            this,
            [this](FileListWindow *origin, std::vector<EntryRef> refs, bool permanent, bool all) {
        beginRemoval(origin, origin->root(), std::move(refs), permanent, all);
    });

    if (loadWelcome) refreshWelcomeScreen();
    updateActions();
    updateBreadcrumbPath();
}

MainWindow::~MainWindow() {
    if (qApp) qApp->removeEventFilter(this);

    // Request Stop and join before the stores or the origin are torn down.
    removalWorker_ = {};
    removal_.reset();
    saveWorker_ = {};
    loadWorker_ = {};

    // File List jobs read the stores: join them before anything else is torn down.
    fileListHub_->closeAll();

    if (mountProcess_) {
        // waitForFinished() reports the end of the process, which must not reach a window that is being destroyed.
        activeOp_ = Operation::None;
        setMountInProgress(false); // the busy cursor belongs to the application
        mountProcess_->kill();
        mountProcess_->waitForFinished();
        delete mountProcess_;
    }

    if (scanThread_) {
        // Retry because scan startup can clear an early stop request.
        do {
            scanner_.stop();
        } while (!scanThread_->wait(50));
        delete scanThread_;
    }
}

void MainWindow::changeEvent(QEvent *event) {
    if (event->type() == QEvent::PaletteChange) {
        themeColors_ = ThemeColors::fromPalette(palette());
        dirListView_->setThemeColors(themeColors_);
        if (graphTypeStack_) {
            for (int i = 0; i < graphTypeStack_->count(); ++i) {
                auto *widget = qobject_cast<GraphWidget *>(graphTypeStack_->widget(i));
                if (widget) widget->setThemeColors(themeColors_);
            }
        }
    }
    QMainWindow::changeEvent(event);
}

void MainWindow::closeEvent(QCloseEvent *event) {
    AppSettings settings;
    saveWindowGeometry(*this, settings);
    QMainWindow::closeEvent(event);
}

void MainWindow::clampFrameIfNeeded() {
    if (!pendingFrameClamp_ || !isVisible() || !windowHandle() || !windowHandle()->isExposed()) return;
    if (isMaximized() || isFullScreen() || isMinimized()) return;

    // Leaving fullscreen can resize the client before X11 reinstates the frame.
    // If we resized an undecorated window, recheck it on the resulting exposure.
    const QRect before = geometry();
    const bool undecorated = frameGeometry() == before;
    // Some window managers still report the maximized size on the first return to normal.
    if (pendingNormalGeometry_.isValid()) {
        setGeometry(pendingNormalGeometry_);
        pendingNormalGeometry_ = {};
    }
    clampWindowFrameToScreens(*this);
    pendingFrameClamp_ = undecorated && geometry() != before;
}

void MainWindow::beginOperation(Operation operation) {
    Q_ASSERT(!operationActive() && operation != Operation::None);
    // Started in the analysis view, for example a rescan: no welcome entry belongs to it.
    if (viewStack_->currentWidget() != welcomeWidget_) welcomeWidget_->clearInitiator();
    activeOp_ = operation;
    ++opGeneration_;
    welcomeWidget_->setBusy(true);
    fileListHub_->setOperationActive(true);
    updateActions();
}

void MainWindow::endOperation() {
    activeOp_ = Operation::None;
    welcomeWidget_->setBusy(false);
    fileListHub_->setOperationActive(false);
    updateActions();
}

bool MainWindow::isCurrent(OperationTag tag) const {
    return operationActive() && tag.operation == opGeneration_ && tag.document == scanInfo_.documentGeneration;
}

bool MainWindow::canModifyLiveFiles() const {
    return currentRoot_.valid() && fileListHub_->canModifyLiveFiles();
}

bool MainWindow::isGraphPageVisible() const {
    return viewStack_ && flameStack_ && graphTypeStack_ && viewStack_->currentWidget() != welcomeWidget_
           && flameStack_->currentWidget() == graphTypeStack_;
}

bool MainWindow::entryShortcutAllowed() const {
    if (!isGraphPageVisible()) return false;
    return contextMenuFromDirList_ || !qobject_cast<QLineEdit *>(QApplication::focusWidget());
}

EntryRef MainWindow::graphFocusForEntry(EntryRef ref) const {
    if (!currentRoot_.valid()) return kNoEntry;
    if (!ref.valid()) return currentRoot_;

    const EntryRef parent = entryStore_[ref].parent;
    return parent.valid() ? parent : ref;
}

bool MainWindow::isEntryInSubtree(EntryRef ref, EntryRef ancestor) const {
    while (ref.valid()) {
        if (ref == ancestor) return true;
        ref = entryStore_[ref].parent;
    }
    return false;
}

void MainWindow::setCurrentEntry(EntryRef ref) {
    currentEntry_ = ref;
    updateActions();
}

void MainWindow::openEntry(EntryRef ref) {
    if (!canModifyLiveFiles() || !ref.valid() || !isGraphPageVisible()) return;

    const QString path = pathForEntry(ref);
    if (path.isEmpty()) return;

    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

namespace {

QStringList terminalArguments(const QString &program, const QString &dir) {
    const QString name = QFileInfo(program).fileName();
    if (name == QLatin1String("konsole")) return {QStringLiteral("--workdir"), dir};
    if (name == QLatin1String("gnome-terminal") || name == QLatin1String("xfce4-terminal"))
        return {QStringLiteral("--working-directory=") + dir};
    return {};
}

} // namespace

void MainWindow::openEntryTerminal(EntryRef ref) {
    if (!canModifyLiveFiles() || !ref.valid() || !isGraphPageVisible()) return;

    const DirEntry &entry = entryStore_[ref];
    const QString path = pathForEntry(ref);
    if (path.isEmpty()) return;

    const QString dir = entry.isDir() ? path : QFileInfo(path).path();
    QStringList candidates;
    const QString envTerminal = QString::fromLocal8Bit(qgetenv("TERMINAL")).trimmed();
    if (!envTerminal.isEmpty()) candidates.push_back(envTerminal);
    candidates << QStringLiteral("xdg-terminal-exec") << QStringLiteral("konsole") << QStringLiteral("gnome-terminal")
               << QStringLiteral("xfce4-terminal") << QStringLiteral("xterm");

    for (const QString &candidate : candidates) {
        const QString program = QStandardPaths::findExecutable(candidate);
        if (program.isEmpty()) continue;
        if (QProcess::startDetached(program, terminalArguments(program, dir), dir)) return;
    }

    QMessageBox::warning(this,
                         tr("Open Terminal"),
                         tr("Unable to open a terminal in \"%1\".\n\nSet $TERMINAL, or install xdg-terminal-exec, "
                            "konsole, gnome-terminal, xfce4-terminal or xterm.")
                             .arg(dir));
}

void MainWindow::showEntriesInFileManager(const std::vector<EntryRef> &refs) {
    if (!canModifyLiveFiles() || !isGraphPageVisible()) return;
    showInFileManager(this, scanInfo_, pathsForEntries(refs));
}

void MainWindow::copyEntries(const std::vector<EntryRef> &refs) {
    // Pasting would copy the live files.
    if (!canModifyLiveFiles() || !isGraphPageVisible()) return;
    copyFilesToClipboard(pathsForEntries(refs));
}

void MainWindow::copyEntryPaths(const std::vector<EntryRef> &refs) {
    if (!isGraphPageVisible()) return;
    copyPathsToClipboard(pathsForEntries(refs));
}

void MainWindow::syncGraphHighlight() {
    if (!graphWidget_) return;

    graphWidget_->setSelectedEntry(currentEntry_);
}

void MainWindow::syncGraphSelection() {
    if (!graphWidget_) return;

    const EntryRef focusDir = graphFocusDir_.valid() ? graphFocusDir_ : currentRoot_;
    graphWidget_->setDirectory(focusDir.valid() ? focusDir : kNoEntry);
    syncGraphHighlight();
    updateBreadcrumbPath();
}

void MainWindow::updateActions() {
    const bool live = canModifyLiveFiles();
    const bool selected = isGraphPageVisible() && currentEntry_.valid();
    copyEntryPathAction_->setEnabled(selected);
    for (QAction *action : {openEntryAction_, showInFileManagerAction_, openEntryTerminalAction_, copyEntryAction_})
        action->setEnabled(selected && live);
    for (QAction *action : {trashEntryAction_, deleteEntryPermanentlyAction_})
        action->setEnabled(selected && live && currentEntry_ != currentRoot_);

    const bool scanShown = viewStack_->currentWidget() != welcomeWidget_;
    actionsMenuAction_->setVisible(scanShown);
    openScanAction_->setVisible(scanShown);
    openScanAction_->setEnabled(canOpenSavedScan());
    const QString blocked =
        fileListHub_->duplicateSearchRunning() ? tr("Not available while a duplicate search is running") : QString();
    openScanAction_->setToolTip(blocked);
    welcomeWidget_->setOpenSavedScanBlocked(blocked);
    for (QAction *action : {rescanAction_, saveScanAction_}) {
        action->setVisible(scanShown && scanInfo_.origin != ScanInfo::Origin::Saved);
        action->setEnabled(live);
    }
}

bool MainWindow::dirListSelectionIsActive() const {
    if (!dirListView_ || !isGraphPageVisible()) return false;
    if (contextMenuFromDirList_) return true;

    QWidget *focusWidget = QApplication::focusWidget();
    return focusWidget != nullptr && (focusWidget == dirListView_ || dirListView_->isAncestorOf(focusWidget));
}

std::vector<EntryRef> MainWindow::actionTargets() const {
    if (dirListSelectionIsActive()) return collapseNestedTargets(dirListView_->selectedEntries());

    std::vector<EntryRef> refs;

    if (currentEntry_.valid() && currentEntry_ != currentRoot_) refs.push_back(currentEntry_);

    return collapseNestedTargets(refs);
}

std::vector<EntryRef> MainWindow::selectedEntriesOr(EntryRef fallback) const {
    if (dirListSelectionIsActive()) {
        std::vector<EntryRef> refs = dirListView_->selectedEntries();
        if (!refs.empty()) return refs;
    }

    if (fallback.valid()) return {fallback};
    return {};
}

std::vector<EntryRef> MainWindow::collapseNestedTargets(const std::vector<EntryRef> &refs) const {
    std::vector<EntryRef> collapsed;
    collapsed.reserve(refs.size());

    for (EntryRef ref : refs) {
        if (!ref.valid() || ref == currentRoot_) continue;

        bool containedByExisting = false;
        for (EntryRef existing : collapsed) {
            if (isEntryInSubtree(ref, existing)) {
                containedByExisting = true;
                break;
            }
        }
        if (containedByExisting) continue;

        collapsed.erase(std::remove_if(collapsed.begin(),
                                       collapsed.end(),
                                       [this, ref](EntryRef existing) { return isEntryInSubtree(existing, ref); }),
                        collapsed.end());
        collapsed.push_back(ref);
    }

    return collapsed;
}

void MainWindow::applyPostRemovalState(const std::vector<EntryRef> &removedRefs) {
    if (!currentRoot_.valid()) return;

    scanInfo_.details.modifiedAfterScan = true;
    const bool filesOnly = removal_->fileRoot.valid();
    bool currentEntryRemoved = false;
    bool graphFocusRemoved = false;
    EntryRef fallbackDir = currentRoot_;

    for (EntryRef ref : removedRefs) {
        if (!ref.valid()) continue;

        if (filesOnly) {
            if (ref == currentEntry_) currentEntryRemoved = true;
            continue;
        }
        const EntryRef parentDir = entryStore_[ref].parent;
        if (parentDir.valid()) fallbackDir = parentDir;

        currentEntryRemoved = currentEntryRemoved || (currentEntry_.valid() && isEntryInSubtree(currentEntry_, ref));
        graphFocusRemoved = graphFocusRemoved || (graphFocusDir_.valid() && isEntryInSubtree(graphFocusDir_, ref));
    }

    if (filesOnly) {
        fileListHub_->closeAll(removalOrigin_ && removalOrigin_->isVisible() ? removalOrigin_.data() : nullptr);
        entryStore_.removeFiles(removedRefs);
        std::vector<DirEntryStore::HardLinks> links;
        links.reserve(removal_->duplicates.size());
        for (const DuplicateCheck &check : removal_->duplicates)
            links.push_back({.ref = check.ref, .count = check.linkCount, .allocatedBytes = check.allocatedBytes});
        entryStore_.updateHardLinks(links);
        if (auto *duplicates = qobject_cast<DuplicatesWindow *>(removalOrigin_))
            duplicates->applyRemoval(removedRefs, removal_->duplicates);
        else
            fileListHub_->reattach(qobject_cast<FileListWindow *>(removalOrigin_), currentRoot_);
    } else {
        fileListHub_->closeAll();
        for (EntryRef ref : removedRefs) {
            if (isEntryInSubtree(ref, currentRoot_)) entryStore_.remove(ref);
        }
    }
    scanner_.pruneProblems(currentRoot_);
    scanErrorBar_->refresh(/*reveal=*/false);

    if (currentEntryRemoved) setCurrentEntry(kNoEntry);

    if (!filesOnly && currentEntry_.valid())
        graphFocusDir_ = graphFocusForEntry(currentEntry_);
    else if (graphFocusRemoved)
        graphFocusDir_ = fallbackDir.valid() ? fallbackDir : currentRoot_;

    if (dirListView_) {
        const EntryRef target = currentEntry_.valid() ? currentEntry_ : (graphFocusDir_.valid() ? graphFocusDir_ : currentRoot_);
        dirListView_->selectEntry(target);
    }

    syncGraphSelection();
}

void MainWindow::startContinueScan(EntryRef ref) {
    if (!canModifyLiveFiles() || !ref.valid() || !entryStore_[ref].isMountPoint()) return;

    beginOperation(Operation::ContinueScan);
    toolbar_->setVisible(true);
    viewStack_->setCurrentIndex(1);
    flameStack_->setCurrentIndex(0);
    scanProgress_->reset();
    scanPollTimer_->start();
    dirListView_->setEnabled(false);
    scanErrorBar_->reset();
    overviewAction_->setEnabled(false);

    // continueScan() writes into the stores on the scan thread.
    fileListHub_->closeAll();

    pendingContinueMount_ = ref;

    const int workers = std::clamp(QThread::idealThreadCount() / 2, 1, 8);
    const auto path = entryPathBytes(entryStore_, nameStore_, ref).toStdString();
    scanThread_ = QThread::create([this, ref, workers, path, tag = operationTag()]() {
        const bool success = scanner_.continueScan(ref, workers);
        const EntryRef root = success ? ref : kNoEntry;
        MountInfo mount = success && !scanner_.stopped() ? queryMountInfo(path) : MountInfo{};
        QMetaObject::invokeMethod(this, [this, tag, root, mount = std::move(mount)]() mutable {
            onScanFinished(tag, root, std::move(mount));
        }, Qt::QueuedConnection);
    });
    scanThread_->start();
}

void MainWindow::addDirectoryActions(QMenu *menu, EntryRef ref) {
    if (entryStore_[ref].type != EntryType::Directory) return;

    menu->addSeparator();
    const uint64_t document = scanInfo_.documentGeneration;
    const auto addAction = [&](const QString &text, void (MainWindow::*open)(EntryRef)) {
        return menu->addAction(text, this, [this, ref, open, document]() {
            if (document == scanInfo_.documentGeneration) (this->*open)(ref);
        });
    };
    QAction *files = addAction(tr("Find Files…"), &MainWindow::findFilesIn);
    QAction *duplicates = addAction(tr("Find Duplicate Files…"), &MainWindow::openDuplicates);
    QAction *categories = addAction(tr("File Category Statistics…"), &MainWindow::openCategoryStats);
    QAction *histogram = addAction(tr("Modified Time Histogram…"), &MainWindow::openModifiedTimeHistogram);
    // A directory list keeps this menu while operations come and go.
    const auto update = [this, document, files, duplicates, categories, histogram] {
        const bool available = document == scanInfo_.documentGeneration && !operationActive();
        for (QAction *action : {files, categories, histogram})
            action->setEnabled(available);
        duplicates->setEnabled(available && canModifyLiveFiles());
    };
    update();
    connect(menu, &QMenu::aboutToShow, this, update);
}

void MainWindow::showEntryContextMenuInternal(EntryRef ref, QPoint globalPos, bool fromDirList) {
    if (!ref.valid()) return;

    contextMenuFromDirList_ = fromDirList;
    if (!fromDirList) {
        setCurrentEntry(ref);
        syncGraphHighlight();
    }

    const std::vector<EntryRef> targets = fromDirList ? selectedEntriesOr(ref) : std::vector<EntryRef>{ref};

    QMenu menu(this);
    const bool live = canModifyLiveFiles();
    // The menu runs an event loop, in which another scan can replace the one that the entries belong to.
    const auto whileCurrent = [this, document = scanInfo_.documentGeneration](auto slot) {
        return [this, document, slot = std::move(slot)] {
            if (document == scanInfo_.documentGeneration) slot();
        };
    };
    const auto addActionCopy = [&](const QAction *templateAction, bool enabled, auto slot) {
        QAction *action = menu.addAction(templateAction->icon(), templateAction->text(), this, whileCurrent(std::move(slot)));
        action->setShortcut(templateAction->shortcut());
        action->setShortcutContext(Qt::WidgetShortcut);
        action->setEnabled(enabled);
    };
    addActionCopy(openEntryAction_, live, [this, ref]() { openEntry(ref); });
    addActionCopy(showInFileManagerAction_, live, [this, targets]() { showEntriesInFileManager(targets); });
    addActionCopy(openEntryTerminalAction_, live, [this, ref]() { openEntryTerminal(ref); });
    addActionCopy(copyEntryAction_, live, [this, targets]() { copyEntries(targets); });
    addActionCopy(copyEntryPathAction_, true, [this, targets]() { copyEntryPaths(targets); });
    addDirectoryActions(&menu, ref);
    if (entryStore_[ref].isMountPoint() && !scanInfo_.readOnly()) {
        menu.addAction(tr("Continue Scanning at Mount Point"), this, whileCurrent([this, ref]() {
            startContinueScan(ref);
        }))->setEnabled(live);
    }
    menu.addSeparator();
    menu.addAction(trashEntryAction_);
    menu.addAction(deleteEntryPermanentlyAction_);
    menu.exec(globalPos);

    contextMenuFromDirList_ = false;
}

bool MainWindow::canListFiles(EntryRef dir) const {
    if (!dir.valid() || !currentRoot_.valid() || operationActive()) return false;
    return entryStore_[dir].type == EntryType::Directory;
}

void MainWindow::findFilesIn(EntryRef ref) {
    openFileList(ref);
}

void MainWindow::openFileList(EntryRef ref,
                              TypeFilter initialTypeFilter,
                              std::optional<ModifiedTimeRange> initialModifiedTime,
                              QWidget *returnTo) {
    if (canListFiles(ref)) fileListHub_->openWindow(currentRoot_, ref, initialTypeFilter, initialModifiedTime, returnTo);
}

void MainWindow::openCategoryStats(EntryRef ref) {
    if (!canListFiles(ref)) return;
    auto *dialog = new FileCategoryStatsDialog(entryStore_, nameStore_, ref, themeColors_);
    fileListHub_->trackWindow(dialog);
    connect(dialog, &FileCategoryStatsDialog::findFilesRequested, this, [this, ref, dialog](TypeFilter filter) {
        openFileList(ref, filter, std::nullopt, dialog);
    });
    dialog->show();
}

void MainWindow::openModifiedTimeHistogram(EntryRef ref) {
    if (!canListFiles(ref)) return;
    auto *dialog = new ModifiedTimeHistogramDialog(entryStore_, nameStore_, ref, themeColors_, scanInfo_.hasCreationTimes());
    fileListHub_->trackWindow(dialog);
    connect(dialog, &ModifiedTimeHistogramDialog::findFilesRequested, this, [this, ref, dialog](ModifiedTimeRange range) {
        openFileList(ref, TypeFilter::none(), range, dialog);
    });
    dialog->show();
}

void MainWindow::openDuplicates(EntryRef ref) {
    if (!canModifyLiveFiles() || !canListFiles(ref)) return;
    std::vector<std::string> devices;
    devices.reserve(mountInfos_.size());
    for (const auto &[root, info] : mountInfos_)
        devices.push_back(info.device);
    auto *window = new DuplicatesWindow(*fileListHub_, ref, std::move(devices));
    fileListHub_->trackWindow(window);
    connect(window,
            &DuplicatesWindow::removalRequested,
            this,
            [this, window](std::vector<EntryRef> refs, std::vector<DuplicateCheck> checks, bool permanent) {
        beginRemoval(window, window->root(), std::move(refs), permanent, false, std::move(checks));
    });
    window->show();
}

void MainWindow::findFiles() {
    if (canListFiles(currentRoot_)) fileListHub_->showWindow(currentRoot_, currentRoot_);
}

void MainWindow::showFileListEntry(EntryRef ref) {
    if (!ref.valid() || !currentRoot_.valid() || operationActive()) return;

    if (viewStack_->currentIndex() != 1) onOverview(); // back from the Overview page
    navigateToEntry(ref);
    dirListView_->setFocus(Qt::OtherFocusReason);
    if (isMinimized()) showNormal();
    raise();
    activateWindow();
}

QString MainWindow::pathForEntry(EntryRef ref) const {
    if (!ref.valid()) return {};
    return entryFullPath(entryStore_, nameStore_, ref);
}

QStringList MainWindow::pathsForEntries(const std::vector<EntryRef> &refs) const {
    QStringList paths;
    paths.reserve(static_cast<qsizetype>(refs.size()));
    for (EntryRef ref : refs) {
        const QString path = pathForEntry(ref);
        if (!path.isEmpty()) paths.push_back(path);
    }
    return paths;
}

EntryRef MainWindow::breadcrumbDirectory() const {
    if (currentEntry_.valid()) {
        const DirEntry &entry = entryStore_[currentEntry_];
        if (entry.isDir()) return currentEntry_;
    }

    if (graphFocusDir_.valid()) return graphFocusDir_;

    return currentRoot_;
}

const MountInfo *MainWindow::mountInfoFor(EntryRef directory) const {
    // Even an unidentified continued mount owns its subtree. Only skipped mounts fall through.
    for (EntryRef dir = directory; dir.valid(); dir = entryStore_[dir].parent) {
        for (const auto &[root, info] : mountInfos_) {
            if (root == dir) return &info;
        }
    }
    return nullptr;
}

void MainWindow::navigateToEntry(EntryRef ref) {
    if (!ref.valid()) return;

    setCurrentEntry(ref);
    graphFocusDir_ = graphFocusForEntry(ref);
    dirListView_->selectEntry(ref);
    syncGraphSelection();
}

void MainWindow::updateBreadcrumbPath() {
    if (!breadcrumbPathWidget_ || !breadcrumbPathLayout_ || !breadcrumbCopyButton_ || !breadcrumbClearButton_) return;

    while (QLayoutItem *item = breadcrumbPathLayout_->takeAt(0)) {
        if (QWidget *widget = item->widget()) widget->deleteLater();
        delete item;
    }

    const EntryRef focusDir = breadcrumbDirectory();
    mountSpaceBar_->setMount(mountInfoFor(focusDir));
    const QString path = pathForEntry(focusDir);
    const QString rootPath = pathForEntry(currentRoot_);

    breadcrumbPathWidget_->setToolTip(plainToolTip(path));
    breadcrumbCopyButton_->setEnabled(!path.isEmpty());
    breadcrumbClearButton_->setEnabled(currentRoot_.valid() && focusDir.valid() && focusDir != currentRoot_);

    if (path.isEmpty()) {
        auto *placeholder = new QLabel(tr("Directory path"), breadcrumbPathWidget_);
        placeholder->setEnabled(false);
        breadcrumbPathLayout_->addWidget(placeholder);
        breadcrumbPathLayout_->addStretch();
        return;
    }

    std::vector<EntryRef> dirChain;
    EntryRef cur = focusDir;
    while (cur.valid()) {
        dirChain.push_back(cur);
        cur = entryStore_[cur].parent;
    }
    std::reverse(dirChain.begin(), dirChain.end());

    auto splitPath = [](const QString &value) {
        const QString normalized = QDir::cleanPath(value);
        QStringList parts = normalized.split(QDir::separator(), Qt::SkipEmptyParts);
        if (normalized.startsWith(QDir::separator())) parts.prepend(QString(1, QDir::separator()));
        if (parts.isEmpty()) parts.append(QString(1, QDir::separator()));
        return parts;
    };

    const QStringList pathParts = splitPath(path);
    const QStringList rootParts = rootPath.isEmpty() ? QStringList{} : splitPath(rootPath);
    const int rootStartIndex = rootParts.isEmpty() ? -1 : static_cast<int>(rootParts.size()) - 1;

    for (int i = 0; i < pathParts.size(); ++i) {
        if (i > 0) {
            auto *separator = new QLabel(QStringLiteral(">"), breadcrumbPathWidget_);
            separator->setEnabled(false);
            breadcrumbPathLayout_->addWidget(separator);
        }

        auto *button = new QToolButton(breadcrumbPathWidget_);
        button->setText(pathParts[i]);
        button->setAutoRaise(true);
        button->setToolButtonStyle(Qt::ToolButtonTextOnly);
        button->setFocusPolicy(Qt::NoFocus);

        const int chainIndex = i - rootStartIndex;
        const bool isClickable = chainIndex > 0 && chainIndex < static_cast<int>(dirChain.size());
        if (isClickable) {
            const EntryRef targetDir = dirChain[chainIndex];
            connect(button, &QToolButton::clicked, this, [this, targetDir]() { navigateToEntry(targetDir); });
        } else {
            button->setEnabled(false);
        }

        breadcrumbPathLayout_->addWidget(button);
    }

    breadcrumbPathLayout_->addStretch();
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event) {
    // X11 may add decorations after show(). Queue the check from the native
    // window so Qt can finish processing the exposure or state transition first.
    if (pendingFrameClamp_ && (event->type() == QEvent::Expose || event->type() == QEvent::WindowStateChange)
        && watched == windowHandle()) {
        QTimer::singleShot(0, this, &MainWindow::clampFrameIfNeeded);
    }
    if (shouldForwardDirListKey(watched, event)) {
        if (dirListView_->handleKeyPress(*static_cast<QKeyEvent *>(event))) return true;
    }

    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::refreshWelcomeScreen() {
    fileSystems_.refresh(readZfsPools);
    welcomeWidget_->populate(fileSystems_.volumes(), fileSystems_.drives());
    welcomeWidget_->refreshRecentDirectories();
}

void MainWindow::setMountInProgress(bool inProgress, const QString &status) {
    if (welcomeWidget_) welcomeWidget_->setBusy(inProgress, status);
    if (toolbar_) toolbar_->setEnabled(!inProgress);

    if (inProgress) {
        if (!QApplication::overrideCursor()) QApplication::setOverrideCursor(Qt::BusyCursor);
        return;
    }

    if (QApplication::overrideCursor()) QApplication::restoreOverrideCursor();
}

bool MainWindow::shouldForwardDirListKey(QObject *watched, QEvent *event) const {
    if (!dirListView_ || event->type() != QEvent::KeyPress) return false;

    if (!isGraphPageVisible()) return false;
    if (!dirListView_->isEnabled() || !dirListView_->isVisible()) return false;
    if (QApplication::activePopupWidget()) return false;

    auto *widget = qobject_cast<QWidget *>(watched);
    // A key ignored by an editor may propagate through several parents.
    if (!widget || widget == dirListView_ || (focusWidget() && widget != focusWidget())) return false;
    if (qobject_cast<QLineEdit *>(widget) || qobject_cast<QAbstractButton *>(widget)) return false;
    if (widget->inherits("QTextEdit") || widget->inherits("QPlainTextEdit") || widget->inherits("QAbstractSpinBox")) {
        return false;
    }

    return widget->window() == this;
}

void MainWindow::onOverview() {
    if (activeOp_ == Operation::Mount) return;

    if (viewStack_->currentIndex() == 1) {
        if (currentRoot_.valid()) graphFocusDir_ = currentRoot_;
        setCurrentEntry(kNoEntry);
        syncGraphSelection();
        refreshWelcomeScreen();
        viewStack_->setCurrentIndex(0);
        overviewAction_->setText(tr("Back"));
    } else if (currentRoot_.valid()) {
        viewStack_->setCurrentIndex(1);
        overviewAction_->setText(tr("Overview"));
    }
}

void MainWindow::onRescan() {
    if (canModifyLiveFiles() && !lastScanPath_.isEmpty()) startScan(lastScanPath_);
}

void MainWindow::onSaveScan() {
    if (!canModifyLiveFiles()) return;

    const uint64_t document = scanInfo_.documentGeneration;
    const ScanFileTarget target = askForSaveTarget();
    // The dialogs run an event loop, in which the scan can change.
    if (!target.path.isEmpty() && document == scanInfo_.documentGeneration) saveScanTo(target);
}

ScanFileTarget MainWindow::askForSaveTarget() {
    if (scanner_.truncated() || !scanner_.problems().refs.empty()) {
        QMessageBox warning(QMessageBox::Warning,
                            tr("Save Scan"),
                            tr("This scan is incomplete. The missing entries will also be missing from the saved file."),
                            QMessageBox::Cancel,
                            this);
        QPushButton *saveButton = warning.addButton(tr("Save Anyway…"), QMessageBox::AcceptRole);
        warning.setDefaultButton(saveButton);
        warning.exec();
        if (warning.clickedButton() != saveButton) return {};
    }

    QString path = QDir::home().filePath(suggestedScanFileName(pathForEntry(currentRoot_), scanInfo_.details.scannedAt));
    while (true) {
        // The file dialog would ask about the name without the suffix.
        path = QFileDialog::getSaveFileName(this,
                                            tr("Save Scan"),
                                            path,
                                            tr("Saved scans (*.json.gz)"),
                                            nullptr,
                                            QFileDialog::DontConfirmOverwrite);
        if (path.isEmpty()) return {};
        path = withScanFileSuffix(path);
        const QFileInfo existing(path);
        if (!existing.exists() && !existing.isSymbolicLink()) return {.path = path};

        QMessageBox replaceBox(QMessageBox::Warning,
                               tr("Save Scan"),
                               tr("“%1” already exists. Do you want to replace it?").arg(path),
                               QMessageBox::Yes | QMessageBox::No,
                               this);
        replaceBox.setTextFormat(Qt::PlainText);
        replaceBox.setDefaultButton(QMessageBox::No);
        if (replaceBox.exec() == QMessageBox::Yes) return {.path = path, .replace = true};
    }
}

void MainWindow::saveScanTo(const ScanFileTarget &target) {
    if (!canModifyLiveFiles()) return;
    beginOperation(Operation::Save);

    enum class Phase : uint8_t {
        Writing,
        Stopping,
        Finishing
    };
    struct State {
        std::atomic<uint64_t> entries{0};
        std::atomic<uint64_t> bytes{0};
        std::atomic<Phase> phase{Phase::Writing};

        // Either Stop or the worker ends the writing, never both. So a file is not replaced after "Stopping…".
        bool endWriting(Phase next) {
            Phase expected = Phase::Writing;
            return phase.compare_exchange_strong(expected, next);
        }
    };
    const auto state = std::make_shared<State>();
    const auto poll = [state]() -> JobProgress {
        const bool finishing = state->phase == Phase::Finishing;
        return {.status = finishing ? tr("Finishing…") : tr("Saving scan…"),
                .details = tr("Entries: %1 · Written: %2")
                               .arg(QLocale().toString(static_cast<qulonglong>(state->entries.load())),
                                    formatCapacity(state->bytes.load())),
                .canStop = !finishing};
    };
    const auto requestStop = [this, state] {
        if (state->endWriting(Phase::Stopping)) saveWorker_.request_stop();
    };
    QPointer<QDialog> progress = new JobProgressDialog(this, tr("Save Scan"), poll, requestStop);

    const auto done = [this, progress, tag = operationTag()](const QString &error) {
        delete progress.data(); // it blocks every window, so even a stale result must take it down
        if (!isCurrent(tag)) return;
        if (saveWorker_.joinable()) saveWorker_.join();
        endOperation();
        if (!error.isEmpty()) showWarning(this, tr("Save Failed"), error);
    };

    SavedScanInfo info = scanInfo_.details;
    info.version = QApplication::applicationVersion().toStdString();
    info.exportedAt = QDateTime::currentSecsSinceEpoch();
    const int workers = std::clamp(QThread::idealThreadCount() / 2, 1, 8);
    try {
        saveWorker_ = std::jthread(
            [this, target, root = currentRoot_, info = std::move(info), workers, state, done](const std::stop_token &stop) {
            const auto write = [&](int fd) {
                return saveScan(fd,
                                entryStore_,
                                nameStore_,
                                root,
                                scanner_.devices(),
                                info,
                                workers,
                                stop,
                                state->entries,
                                state->bytes);
            };
            const auto beginPublish = [&] {
                return !stop.stop_requested() && state->endWriting(Phase::Finishing);
            };
            const QString error = writeScanFile(target, write, beginPublish);
            QMetaObject::invokeMethod(this, [done, error] { done(error); }, Qt::QueuedConnection);
        });
    } catch (const std::system_error &e) {
        done(saveErrorMessage(target.path, {.kind = SavedScanError::Kind::Io, .systemError = e.code().value()}));
    }
}

bool MainWindow::canOpenSavedScan() const {
    // Opening a scan closes every window, which would discard the search.
    return !operationActive() && !fileListHub_->duplicateSearchRunning();
}

void MainWindow::onOpenSavedScan() {
    if (!canOpenSavedScan()) return;

    const uint64_t document = scanInfo_.documentGeneration;
    const QString path = QFileDialog::getOpenFileName(this,
                                                      tr("Open Saved Scan"),
                                                      QDir::homePath(),
                                                      tr("Saved scans (*.json.gz *.json);;All files (*)"));
    // The dialog runs an event loop, in which the scan can change.
    if (!path.isEmpty() && document == scanInfo_.documentGeneration) openSavedScan(path);
}

void MainWindow::openSavedScan(const QString &path) {
    if (!canOpenSavedScan()) return;
    beginOperation(Operation::Load);

    const auto state = std::make_shared<ScanFileProgress>();
    const auto poll = [state] {
        return describeLoad(*state);
    };
    QPointer<QDialog> progress = new JobProgressDialog(this, tr("Open Saved Scan"), poll, [this] { loadWorker_.request_stop(); });

    const auto loaded = std::make_shared<LoadedScan>();
    const auto done = [this, progress, path, loaded, tag = operationTag()](const SavedScanError &error) {
        delete progress.data(); // it blocks every window, so even a stale result must take it down
        if (!isCurrent(tag)) return;
        const bool stopped = loadWorker_.get_stop_token().stop_requested(); // also after the file was complete
        loadWorker_ = {};
        const bool success = error.kind == SavedScanError::Kind::None && !stopped;
        if (success) replaceScan(path, *loaded);
        endOperation();
        if (viewStack_->currentWidget() == welcomeWidget_) welcomeWidget_->focusInitiator();
        if (!success && !stopped) showWarning(this, tr("Open Failed"), loadErrorMessage(path, error));
    };

    const int workers = std::clamp(QThread::idealThreadCount() / 2, 1, 8);
    try {
        loadWorker_ = std::jthread([this, path, loaded, workers, state, done](const std::stop_token &stop) {
            const SavedScanError error = readScanFile(path, *loaded, workers, stop, *state);
            QMetaObject::invokeMethod(this, [done, error] { done(error); }, Qt::QueuedConnection);
        });
    } catch (const std::system_error &e) {
        done({.kind = SavedScanError::Kind::Io, .systemError = e.code().value()});
    }
}

void MainWindow::replaceScan(const QString &path, LoadedScan &scan) {
    // Menus belong to entries of the previous scan.
    while (QWidget *popup = QApplication::activePopupWidget()) {
        popup->close();
        if (QApplication::activePopupWidget() == popup) break;
    }

    clearScanData();
    entryStore_.swap(scan.entries);
    nameStore_.swap(scan.names);
    scanner_.adoptProblems(std::move(scan.problems));
    scanInfo_.replace(ScanInfo::Origin::Saved, std::move(scan.info), path);
    updateScanOrigin();

    toolbar_->setVisible(true);
    overviewAction_->setText(tr("Overview"));
    viewStack_->setCurrentIndex(1);
    flameStack_->setCurrentIndex(1);
    showScan(scan.root);
}

void MainWindow::startScan(const QString &path) {
    if (operationActive()) return;

    beginOperation(Operation::Scan);
    lastScanPath_ = path;

    toolbar_->setVisible(true);
    overviewAction_->setText(tr("Overview"));
    overviewAction_->setEnabled(true);

    viewStack_->setCurrentIndex(1);
    flameStack_->setCurrentIndex(0);
    scanProgress_->reset();
    scanPollTimer_->start();
    dirListView_->setEnabled(false);
    scanErrorBar_->reset();
    clearScanData();

    auto scanPath = path.toStdString();
    int workers = std::clamp(QThread::idealThreadCount() / 2, 1, 8);

    scanThread_ = QThread::create([this, scanPath, workers, tag = operationTag()]() {
        EntryRef root = scanner_.scan(scanPath, workers);
        // A stopped full scan is discarded by onScanFinished(), so skip the tree walks.
        if (root.valid() && !scanner_.stopped()) {
            scanner_.propagate(root);
            scanner_.sortBySize(workers);
        }
        MountInfo mount = root.valid() && !scanner_.stopped() ? queryMountInfo(scanPath) : MountInfo{};
        QMetaObject::invokeMethod(this, [this, tag, root, mount = std::move(mount)]() mutable {
            onScanFinished(tag, root, std::move(mount));
        }, Qt::QueuedConnection);
    });
    scanThread_->start();
}

void MainWindow::clearScanData() {
    currentRoot_ = kNoEntry;
    currentEntry_ = kNoEntry;
    graphFocusDir_ = kNoEntry;
    mountInfos_.clear();
    scanInfo_.replace(ScanInfo::Origin::None);
    updateActions();
    updateBreadcrumbPath();
    updateScanOrigin();

    fileListHub_->closeAll();
    dirListView_->clear();
    if (graphTypeStack_) {
        for (int i = 0; i < graphTypeStack_->count(); ++i) {
            auto *widget = qobject_cast<GraphWidget *>(graphTypeStack_->widget(i));
            if (!widget) continue;
            widget->setStores(nullptr, nullptr);
            widget->setDirectory(kNoEntry);
            widget->setSelectedEntry(kNoEntry);
        }
    }
    scanner_.clearResults();
    entryStore_.clear();
    nameStore_.clear();
}

void MainWindow::showScan(EntryRef root) {
    currentRoot_ = root;
    setCurrentEntry(kNoEntry);
    graphFocusDir_ = root;
    dirListView_->setRoot(entryStore_, nameStore_, root);
    graphWidget_->setStores(&entryStore_, &nameStore_);
    syncGraphSelection();
    scanErrorBar_->refresh();
}

void MainWindow::updateScanOrigin() {
    const bool saved = scanInfo_.origin == ScanInfo::Origin::Saved;
    setWindowTitle(saved ? tr("%1 (saved scan) — LDirStat").arg(QFileInfo(scanInfo_.sourceFile).fileName())
                         : QStringLiteral("LDirStat"));
    savedScanBanner_->setText(saved ? savedScanSummary(scanInfo_) : QString());
    savedScanBanner_->setToolTip(saved ? savedScanDetails(scanInfo_) : QString());
    MainWindowBuilder::updateGraphControlsVisibility(this);
}

void MainWindow::scanDirectory(const QString &path) {
    startScan(path);
}

void MainWindow::openStartupPath(const StartupPath &startup) {
    if (startup.isDirectory)
        scanDirectory(startup.path);
    else
        openSavedScan(startup.path);
}

void MainWindow::mountAndScan(const QString &devicePath) {
    if (operationActive() || devicePath.isEmpty()) return;

    beginOperation(Operation::Mount);
    setCurrentEntry(kNoEntry);
    viewStack_->setCurrentIndex(0);
    setMountInProgress(true, tr("Mounting %1...").arg(devicePath));

    auto *process = new QProcess(this);
    mountProcess_ = process;
    process->setProgram(QStringLiteral("udisksctl"));
    process->setArguments({QStringLiteral("mount"), QStringLiteral("-b"), devicePath});

    const auto complete = [this, process, devicePath, tag = operationTag()](bool success, const QString &message) {
        // A failing process can report both an error and its end.
        if (!isCurrent(tag)) return;

        mountProcess_ = nullptr;
        refreshWelcomeScreen();
        setMountInProgress(false);
        process->deleteLater();
        // The scan below takes over the slot before any other event is processed.
        endOperation();

        const VolumeInfo *volume = fileSystems_.findVolumeByDevice(devicePath.toStdString());
        if (!success || !volume || !volume->mounted || volume->mountPoint.empty()) {
            QString error = message;
            if (success)
                error = tr("Mounted %1, but no mount point could be resolved.").arg(devicePath);
            else if (error.isEmpty())
                error = tr("Unable to mount %1.").arg(devicePath);
            welcomeWidget_->focusInitiator(); // closing the message returns there
            showWarning(this, tr("Mount Failed"), error);
            return;
        }

        startScan(QString::fromStdString(volume->mountPoint));
    };

    connect(process,
            qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this,
            [process, complete](int exitCode, QProcess::ExitStatus exitStatus) {
        const QString stdErr = QString::fromUtf8(process->readAllStandardError()).trimmed();
        const QString stdOut = QString::fromUtf8(process->readAllStandardOutput()).trimmed();

        if (exitStatus != QProcess::NormalExit || exitCode != 0) {
            const QString message = !stdErr.isEmpty() ? stdErr : (!stdOut.isEmpty() ? stdOut : process->errorString());
            complete(false, message);
            return;
        }

        complete(true, {});
    });

    connect(process, &QProcess::errorOccurred, this, [process, complete](QProcess::ProcessError) {
        const QString message = QString::fromUtf8(process->readAllStandardError()).trimmed();
        complete(false, message.isEmpty() ? process->errorString() : message);
    });

    process->start();
}

void MainWindow::onScanPollTick() {
    scanProgress_->updateCounts(scanner_.filesScanned(), scanner_.dirsScanned());
}

void MainWindow::onStopScan() {
    scanner_.stop();
}

void MainWindow::onScanFinished(OperationTag tag, EntryRef root, MountInfo mount) {
    if (!isCurrent(tag)) return;

    scanPollTimer_->stop();

    if (scanThread_) {
        scanThread_->wait();
        delete scanThread_;
        scanThread_ = nullptr;
    }

    const auto rootFailure = [this](const QString &path) {
        return tr("Unable to scan \"%1\".\n\n%2").arg(path, errnoMessage(scanner_.rootError()));
    };
    if (activeOp_ == Operation::ContinueScan) {
        const EntryRef continuedMount = pendingContinueMount_;
        const EntryRef fallbackTarget =
            currentEntry_.valid() ? currentEntry_ : (graphFocusDir_.valid() ? graphFocusDir_ : currentRoot_);
        bool continueSucceeded = false;

        if (scanner_.stopped()) {
            scanner_.revertContinueScan(continuedMount);
        } else if (!root.valid()) {
            scanner_.revertContinueScan(continuedMount);
            QMessageBox::warning(this, tr("Continue Scan Failed"), rootFailure(pathForEntry(continuedMount)));
        } else {
            onScanPollTick();
            scanner_.commitContinueScan(continuedMount);
            mountInfos_.emplace_back(continuedMount, std::move(mount));
            scanInfo_.details.modifiedAfterScan = true;
            continueSucceeded = true;
        }

        flameStack_->setCurrentIndex(1);
        dirListView_->setEnabled(true);
        overviewAction_->setEnabled(true);

        if (currentRoot_.valid()) {
            dirListView_->setRoot(entryStore_, nameStore_, currentRoot_);
            graphWidget_->setStores(&entryStore_, &nameStore_);

            const EntryRef refreshTarget = continueSucceeded ? continuedMount : fallbackTarget;
            const EntryRef target = refreshTarget.valid() ? refreshTarget : currentRoot_;
            if (target.valid() && target != currentRoot_) dirListView_->selectEntry(target);

            syncGraphSelection();
        }

        pendingContinueMount_ = kNoEntry;
        scanErrorBar_->refresh();
        endOperation();
        if (continueSucceeded && scanner_.truncated()) showTruncatedScanWarning();
        return;
    }

    if (scanner_.stopped()) {
        clearScanData();
        endOperation();
        setCurrentEntry(kNoEntry);
        graphFocusDir_ = kNoEntry;
        dirListView_->setEnabled(true);
        viewStack_->setCurrentIndex(0);
        refreshWelcomeScreen();
        welcomeWidget_->focusInitiator();
        if (!currentRoot_.valid()) {
            toolbar_->setVisible(false);
        } else {
            overviewAction_->setText(tr("Back"));
        }
        return;
    }

    if (!root.valid()) {
        clearScanData();
        endOperation();
        setCurrentEntry(kNoEntry);
        graphFocusDir_ = kNoEntry;
        dirListView_->setEnabled(true);
        viewStack_->setCurrentIndex(0);
        refreshWelcomeScreen();
        welcomeWidget_->focusInitiator();
        toolbar_->setVisible(false);
        if (scanner_.truncated()) {
            QMessageBox::warning(
                this,
                tr("Scan Failed"),
                tr("Unable to scan \"%1\": out of memory.\n\nNo entries could be allocated.").arg(lastScanPath_));
        } else {
            QMessageBox::warning(this, tr("Scan Failed"), rootFailure(lastScanPath_));
        }
        return;
    }

    onScanPollTick();
    flameStack_->setCurrentIndex(1);
    dirListView_->setEnabled(true);

    scanInfo_.replace(ScanInfo::Origin::Live, {.scannedAt = scanner_.startedAt()});
    mountInfos_.emplace_back(root, std::move(mount));

    // Only a scan that shows a result counts: a failed or stopped one leaves the list as it was.
    AppSettings settings;
    addRecentDirectory(settings, lastScanPath_);
    // Overview may be open while the scan finishes, and it would keep showing the list from before.
    welcomeWidget_->refreshRecentDirectories();

    showScan(root);
    endOperation();
    if (scanner_.truncated()) showTruncatedScanWarning();
}

void MainWindow::showTruncatedScanWarning() {
    QMessageBox::warning(this,
                         tr("Scan Incomplete"),
                         tr("Scan incomplete: entry limit reached.\n\nThe scan stopped because no more entries could be "
                            "allocated. Sizes and counts cover only the part that was scanned."));
}

void MainWindow::onDirSelected(EntryRef ref) {
    graphFocusDir_ = ref.valid() ? ref : currentRoot_;
    syncGraphSelection();
}

void MainWindow::onEntrySelected(EntryRef ref) {
    setCurrentEntry(ref);
}

void MainWindow::onGraphEntrySelected(EntryRef ref) {
    setCurrentEntry(ref);
    graphFocusDir_ = graphFocusForEntry(ref);

    // Navigate the dir list to show this entry selected.
    dirListView_->selectEntry(ref);
    syncGraphSelection();
}

void MainWindow::openCurrentEntry() {
    openEntry(currentEntry_);
}

void MainWindow::showCurrentSelectionInFileManager() {
    if (entryShortcutAllowed()) showEntriesInFileManager(selectedEntriesOr(currentEntry_));
}

void MainWindow::openCurrentEntryTerminal() {
    openEntryTerminal(currentEntry_);
}

void MainWindow::copyCurrentEntry() {
    if (!entryShortcutAllowed()) return;

    copyEntries(selectedEntriesOr(currentEntry_));
}

void MainWindow::copyCurrentEntryPath() {
    if (!entryShortcutAllowed()) return;

    copyEntryPaths(selectedEntriesOr(currentEntry_));
}

void MainWindow::copyCurrentDirectoryPath() {
    const EntryRef focusDir = breadcrumbDirectory();
    const QString path = pathForEntry(focusDir);
    if (path.isEmpty()) return;

    copyPathsToClipboard({path});
}

void MainWindow::clearDirectoryBreadcrumb() {
    if (!currentRoot_.valid() || breadcrumbDirectory() == currentRoot_) return;

    setCurrentEntry(kNoEntry);
    graphFocusDir_ = currentRoot_;
    dirListView_->selectEntry(currentRoot_);
    syncGraphSelection();
}

void MainWindow::openHelpPage() {
    QDesktopServices::openUrl(QUrl(QStringLiteral("https://github.com/siim-eng/ldirstat/blob/main/docs/HELP.md")));
}

void MainWindow::reportIssue() {
    QDesktopServices::openUrl(QUrl(QStringLiteral("https://github.com/siim-eng/ldirstat/issues")));
}

void MainWindow::showAboutDialog() {
    QDialog dialog(this);
    const QString appName = QApplication::applicationName();
    const QString appVersion = QApplication::applicationVersion();

    dialog.setWindowTitle(tr("About %1").arg(appName));
    dialog.setModal(true);

    auto *layout = new QVBoxLayout(&dialog);
    auto *text =
        new QLabel(tr("<p><b>%1</b><br>Version %2</p>"
                      "<p>LDirStat scans directories and helps you understand disk usage with flame graph and tree map views. "
                      "It is built for fast, low-latency analysis with low memory usage for exploring large directory trees.</p>"
                      "<p>Copyright: Siim Suisalu 2026<br>"
                      "License: MIT</p>"
                      "<p>Uses <a href=\"https://www.qt.io\">Qt</a>, copyright The Qt Company Ltd. and contributors (LGPL v3)<br>"
                      "Uses <a href=\"https://xxhash.com\">xxHash</a>, copyright Yann Collet (BSD 2-Clause)<br>"
                      "Tested with <a href=\"https://github.com/doctest/doctest\">doctest</a>, copyright Viktor Kirilov (MIT)</p>"
                      "<p><a href=\"https://github.com/siim-eng/ldirstat\">Source code repository</a></p>")
                       .arg(appName, appVersion),
                   &dialog);
    text->setWordWrap(true);
    text->setTextFormat(Qt::RichText);
    text->setTextInteractionFlags(Qt::TextBrowserInteraction);
    text->setOpenExternalLinks(true);
    layout->addWidget(text);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    dialog.exec();
}

void MainWindow::trashCurrentEntry() {
    if (entryShortcutAllowed()) beginRemoval(nullptr, kNoEntry, actionTargets(), false, false);
}

void MainWindow::deleteCurrentEntryPermanently() {
    if (entryShortcutAllowed()) beginRemoval(nullptr, kNoEntry, actionTargets(), true, false);
}

void MainWindow::beginRemoval(QWidget *origin,
                              EntryRef fileRoot,
                              std::vector<EntryRef> refs,
                              bool permanent,
                              bool all,
                              std::vector<DuplicateCheck> duplicates) {
    if (!canModifyLiveFiles() || refs.empty()) return;
    if (origin && (!fileListHub_->holdsWindow(origin) || !origin->isVisible())) return;
    removalOrigin_ = origin;
    removal_ = std::make_unique<RemovalBatch>(entryStore_,
                                              nameStore_,
                                              scanInfo_,
                                              currentRoot_,
                                              fileRoot,
                                              permanent,
                                              all,
                                              std::move(refs),
                                              std::move(duplicates));
    beginOperation(Operation::Removal);
    runRemovalJob(true);
}

QWidget *MainWindow::removalParent() {
    return removalOrigin_ && removalOrigin_->isVisible() ? removalOrigin_.data() : this;
}

void MainWindow::runRemovalJob(bool preparing) {
    const auto poll = [this, preparing]() -> JobProgress {
        if (!removal_) return {};
        if (preparing) return {.status = tr("Checking selection…")};
        return {.status = tr("Processing files…"),
                .done = static_cast<uint64_t>(removal_->processed.load()),
                .total = removal_->targets.size(),
                .barFormat = QStringLiteral("%v / %m")};
    };
    QPointer<QDialog> progress =
        new JobProgressDialog(removalParent(), removal_->title(), poll, [this] { removalWorker_.request_stop(); });

    // A deletion or Trash destination can affect other roots on the same storage pool.
    std::vector<std::pair<EntryRef, std::string>> localRoots;
    if (!preparing) {
        for (const auto &[root, info] : mountInfos_) {
            if (info.isLocal()) localRoots.emplace_back(root, entryPathBytes(entryStore_, nameStore_, root).toStdString());
        }
    }

    // Independent of the hub: closing the origin must not drop a partially completed batch.
    const auto done = [this, preparing, progress, tag = operationTag()](MountInfos refreshed) {
        delete progress.data(); // it blocks every window, so even a stale result must take it down
        if (!isCurrent(tag)) return;
        if (removalWorker_.joinable()) removalWorker_.join();
        if (!preparing) {
            for (auto &[root, info] : refreshed) {
                auto it = std::ranges::find(mountInfos_, root, &MountInfos::value_type::first);
                if (it != mountInfos_.end()) it->second = std::move(info);
            }
            if (!removal_->removed.empty()) applyPostRemovalState(removal_->removed);
            finishRemoval(removal_->report());
        } else if (removalWorker_.get_stop_token().stop_requested() || !removalOriginReady()) {
            finishRemoval({});
        } else if (!removal_->error.isEmpty() || removal_->targets.empty()) {
            finishRemoval(removal_->error.isEmpty() ? removal_->prompt : removal_->error);
        } else {
            confirmRemoval();
        }
    };
    try {
        removalWorker_ = std::jthread([this, preparing, done, localRoots = std::move(localRoots)](const std::stop_token &stop) {
            MountInfos refreshed;
            try {
                if (preparing)
                    removal_->prepare(stop, mountInfos_);
                else {
                    removal_->run(stop, [](const QString &path) { return QFile::moveToTrash(path); });
                    if (!removal_->removed.empty()) {
                        for (const auto &[root, path] : localRoots)
                            refreshed.emplace_back(root, queryMountInfo(path));
                    }
                }
            } catch (const std::exception &e) {
                removal_->error = QString::fromLocal8Bit(e.what());
            } catch (...) {
                removal_->error = tr("An unexpected error interrupted the operation.");
            }
            QMetaObject::invokeMethod(this, [done, refreshed = std::move(refreshed)]() mutable {
                done(std::move(refreshed));
            }, Qt::QueuedConnection);
        });
    } catch (const std::system_error &e) {
        removal_->error = QString::fromLocal8Bit(e.what());
        done({});
    }
}

bool MainWindow::removalOriginReady() const {
    return !removal_->fileRoot.valid()
           || (removalOrigin_ && removalOrigin_->isVisible() && fileListHub_->holdsWindow(removalOrigin_));
}

void MainWindow::confirmRemoval() {
    auto *dialog = new QDialog(removalParent());
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowModality(Qt::ApplicationModal);
    dialog->setWindowTitle(removal_->title());
    auto *layout = new QVBoxLayout(dialog);
    auto *label = new QLabel(dialog);
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setWordWrap(true);
    label->setText(removal_->prompt);
    layout->addWidget(label);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, dialog);
    auto *accept = buttons->addButton(removal_->title(), QDialogButtonBox::AcceptRole);
    accept->setAutoDefault(false);
    if (removal_->permanent) {
        auto *input = new QLineEdit(dialog);
        layout->addWidget(input);
        input->setFocus();
        accept->setEnabled(false);
        connect(input, &QLineEdit::textChanged, dialog, [accept](const QString &text) {
            accept->setEnabled(text == QStringLiteral("yes"));
            accept->setDefault(accept->isEnabled());
        });
    } else {
        buttons->button(QDialogButtonBox::Cancel)->setDefault(true);
    }
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    if (const auto *files = qobject_cast<FileListWindow *>(removalOrigin_))
        connect(files, &FileListWindow::detached, dialog, &QDialog::reject);
    // Deleting the parent can destroy a dialog without emitting finished().
    const auto destroyed = connect(dialog, &QObject::destroyed, this, [this] {
        if (removal_) finishRemoval({});
    });
    connect(dialog, &QDialog::finished, this, [this, destroyed, accept](int result) {
        disconnect(destroyed);
        if (!removal_) return;
        if (result != QDialog::Accepted || !accept->isEnabled() || !removalOriginReady()) {
            finishRemoval({});
            return;
        }
        runRemovalJob(false);
    }, Qt::SingleShotConnection);
    dialog->show();
}

void MainWindow::finishRemoval(const QString &message) {
    if (!message.isEmpty()) showWarning(removalParent(), removal_->title(), message);
    removal_.reset();
    removalOrigin_.clear();
    endOperation();
}

void MainWindow::showEntryContextMenu(EntryRef ref, QPoint globalPos) {
    showEntryContextMenuInternal(ref, globalPos, false);
}

void MainWindow::showDirListContextMenu(EntryRef ref, QPoint globalPos) {
    showEntryContextMenuInternal(ref, globalPos, true);
}

} // namespace ldirstat
