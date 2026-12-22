#include "mainwindow.h"
#include "appsettings.h"
#include "mainwindowbuilder.h"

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
#include "modifiedtimehistogramdialog.h"
#include "mountspacebar.h"
#include "recentdirectories.h"
#include "scanerrors.h"
#include "scanprogresswidget.h"
#include "welcomewidget.h"
#include "windowsettings.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCloseEvent>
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
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QProgressBar>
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

namespace ldirstat {

MainWindow::MainWindow(QWidget *parent, bool loadWelcome)
    : QMainWindow(parent),
      scanner_(entryStore_, nameStore_) {
    fileListHub_ = new FileListHub(entryStore_, nameStore_, this);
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

    connect(fileListHub_,
            &FileListHub::removalRequested,
            this,
            [this](FileListWindow *origin, std::vector<EntryRef> refs, bool permanent, bool all) {
        beginRemoval(origin, origin->root(), std::move(refs), permanent, all);
    });

    if (loadWelcome) refreshWelcomeScreen();
    updateBreadcrumbPath();

    qRegisterMetaType<MountInfo>();
    connect(this, &MainWindow::scanComplete, this, &MainWindow::onScanFinished, Qt::QueuedConnection);
}

MainWindow::~MainWindow() {
    if (qApp) qApp->removeEventFilter(this);

    // Request Stop and join before the stores or the origin are torn down.
    removalWorker_ = {};
    removal_.reset();

    // File List jobs read the stores: join them before anything else is torn down.
    fileListHub_->closeAll();

    if (mountProcess_) {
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
    updateEntryActions();
}

void MainWindow::openEntry(EntryRef ref) {
    if (!ref.valid() || !isGraphPageVisible()) return;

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
    if (!ref.valid() || !isGraphPageVisible()) return;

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

void MainWindow::copyEntries(const std::vector<EntryRef> &refs) {
    if (!isGraphPageVisible()) return;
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

void MainWindow::updateEntryActions() {
    const bool enabled = isGraphPageVisible() && currentEntry_.valid();
    if (openEntryAction_) openEntryAction_->setEnabled(enabled);
    if (showInFileManagerAction_) showInFileManagerAction_->setEnabled(enabled);
    if (openEntryTerminalAction_) openEntryTerminalAction_->setEnabled(enabled);
    if (copyEntryAction_) copyEntryAction_->setEnabled(enabled);
    if (copyEntryPathAction_) copyEntryPathAction_->setEnabled(enabled);
    if (trashEntryAction_) trashEntryAction_->setEnabled(enabled && !removal_ && currentEntry_ != currentRoot_);
    if (deleteEntryPermanentlyAction_)
        deleteEntryPermanentlyAction_->setEnabled(enabled && !removal_ && currentEntry_ != currentRoot_);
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
    if (removal_) return;
    if (!ref.valid() || !currentRoot_.valid()) return;
    if (mountProcess_ || (scanThread_ && scanThread_->isRunning())) return;
    if (!entryStore_[ref].isMountPoint()) return;

    toolbar_->setVisible(true);
    viewStack_->setCurrentIndex(1);
    flameStack_->setCurrentIndex(0);
    scanProgress_->reset();
    scanPollTimer_->start();
    dirListView_->setEnabled(false);
    scanErrorBar_->reset();
    overviewAction_->setEnabled(false);
    rescanAction_->setEnabled(false);

    delete scanThread_;
    scanThread_ = nullptr;

    // continueScan() writes into the stores on the scan thread.
    fileListHub_->closeAll();

    activeScanMode_ = ScanMode::ContinueMountPoint;
    pendingContinueMount_ = ref;

    const int workers = std::clamp(QThread::idealThreadCount() / 2, 1, 8);
    const auto path = entryPathBytes(entryStore_, nameStore_, ref).toStdString();
    scanThread_ = QThread::create([this, ref, workers, path]() {
        const bool success = scanner_.continueScan(ref, workers);
        emit scanComplete(success ? ref : kNoEntry, success && !scanner_.stopped() ? queryMountInfo(path) : MountInfo{});
    });
    scanThread_->start();
}

void MainWindow::addDirectoryActions(QMenu *menu, EntryRef ref) {
    if (entryStore_[ref].type != EntryType::Directory) return;

    menu->addSeparator();
    menu->addAction(tr("Find Files…"), this, [this, ref]() { openFileList(ref); });
    menu->addAction(tr("Find Duplicate Files…"), this, [this, ref]() { openDuplicates(ref); });
    menu->addAction(tr("File Category Statistics…"), this, [this, ref]() { openCategoryStats(ref); });
    menu->addAction(tr("Modified Time Histogram…"), this, [this, ref]() { openModifiedTimeHistogram(ref); });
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
    auto addActionCopy = [&menu, this](const QAction *templateAction, auto slot) {
        QAction *action = menu.addAction(templateAction->icon(), templateAction->text(), this, std::move(slot));
        action->setShortcut(templateAction->shortcut());
        action->setShortcutContext(Qt::WidgetShortcut);
    };
    addActionCopy(openEntryAction_, [this, ref]() { openEntry(ref); });
    addActionCopy(showInFileManagerAction_, [this, targets]() {
        if (isGraphPageVisible()) showInFileManager(this, pathsForEntries(targets));
    });
    addActionCopy(openEntryTerminalAction_, [this, ref]() { openEntryTerminal(ref); });
    addActionCopy(copyEntryAction_, [this, targets]() { copyEntries(targets); });
    addActionCopy(copyEntryPathAction_, [this, targets]() { copyEntryPaths(targets); });
    addDirectoryActions(&menu, ref);
    if (entryStore_[ref].isMountPoint()) {
        menu.addAction(tr("Continue Scanning at Mount Point"), this, [this, ref]() { startContinueScan(ref); });
    }
    menu.addSeparator();
    menu.addAction(trashEntryAction_);
    menu.addAction(deleteEntryPermanentlyAction_);
    menu.exec(globalPos);

    contextMenuFromDirList_ = false;
}

bool MainWindow::canListFiles(EntryRef dir) const {
    if (!dir.valid() || !currentRoot_.valid()) return false;
    if (mountProcess_ || (scanThread_ && scanThread_->isRunning())) return false;
    return entryStore_[dir].type == EntryType::Directory;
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
    auto *dialog = new ModifiedTimeHistogramDialog(entryStore_, nameStore_, ref, themeColors_);
    fileListHub_->trackWindow(dialog);
    connect(dialog, &ModifiedTimeHistogramDialog::findFilesRequested, this, [this, ref, dialog](ModifiedTimeRange range) {
        openFileList(ref, TypeFilter::none(), range, dialog);
    });
    dialog->show();
}

void MainWindow::openDuplicates(EntryRef ref) {
    if (!canListFiles(ref)) return;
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
    if (!ref.valid() || !currentRoot_.valid()) return;
    if (mountProcess_ || (scanThread_ && scanThread_->isRunning())) return;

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

    breadcrumbPathWidget_->setToolTip(path);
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
    fileSystems_.refresh();
    welcomeWidget_->populate(fileSystems_);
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
    if (mountProcess_) return;

    if (viewStack_->currentIndex() == 1) {
        if (currentRoot_.valid()) graphFocusDir_ = currentRoot_;
        setCurrentEntry(kNoEntry);
        syncGraphSelection();
        refreshWelcomeScreen();
        viewStack_->setCurrentIndex(0);
        overviewAction_->setText(tr("Back"));
        rescanAction_->setVisible(false);
    } else if (currentRoot_.valid()) {
        viewStack_->setCurrentIndex(1);
        overviewAction_->setText(tr("Overview"));
        rescanAction_->setVisible(true);
    }
}

void MainWindow::onRescan() {
    if (!lastScanPath_.isEmpty()) startScan(lastScanPath_);
}

void MainWindow::startScan(const QString &path) {
    if (removal_) return;
    if (mountProcess_ || (scanThread_ && scanThread_->isRunning())) return;

    activeScanMode_ = ScanMode::FullRootScan;
    pendingContinueMount_ = kNoEntry;
    lastScanPath_ = path;

    toolbar_->setVisible(true);
    overviewAction_->setText(tr("Overview"));
    rescanAction_->setVisible(true);
    overviewAction_->setEnabled(true);
    rescanAction_->setEnabled(false);

    viewStack_->setCurrentIndex(1);
    flameStack_->setCurrentIndex(0);
    scanProgress_->reset();
    scanPollTimer_->start();
    dirListView_->setEnabled(false);
    scanErrorBar_->reset();

    delete scanThread_;
    scanThread_ = nullptr;

    currentRoot_ = kNoEntry;
    currentEntry_ = kNoEntry;
    graphFocusDir_ = kNoEntry;
    updateEntryActions();
    updateBreadcrumbPath();

    clearScanData();
    if (graphTypeStack_) {
        for (int i = 0; i < graphTypeStack_->count(); ++i) {
            auto *widget = qobject_cast<GraphWidget *>(graphTypeStack_->widget(i));
            if (!widget) continue;
            widget->setStores(nullptr, nullptr);
            widget->setDirectory(kNoEntry);
            widget->setSelectedEntry(kNoEntry);
        }
    }

    auto scanPath = path.toStdString();
    int workers = std::clamp(QThread::idealThreadCount() / 2, 1, 8);

    scanThread_ = QThread::create([this, scanPath, workers]() {
        EntryRef root = scanner_.scan(scanPath, workers);
        // A stopped full scan is discarded by onScanFinished(), so skip the tree walks.
        if (root.valid() && !scanner_.stopped()) {
            scanner_.propagate(root);
            scanner_.sortBySize(workers);
        }
        emit scanComplete(root, root.valid() && !scanner_.stopped() ? queryMountInfo(scanPath) : MountInfo{});
    });
    scanThread_->start();
}

void MainWindow::clearScanData() {
    mountInfos_.clear();
    mountSpaceBar_->setMount(nullptr);
    fileListHub_->closeAll();
    scanner_.clearProblems();
    entryStore_.clear();
    nameStore_.clear();
}

void MainWindow::scanDirectory(const QString &path) {
    startScan(path);
}

void MainWindow::mountAndScan(const QString &devicePath) {
    if (removal_) return;
    if (devicePath.isEmpty() || mountProcess_ || (scanThread_ && scanThread_->isRunning())) return;

    setCurrentEntry(kNoEntry);
    viewStack_->setCurrentIndex(0);
    setMountInProgress(true, tr("Mounting %1...").arg(devicePath));

    auto *process = new QProcess(this);
    mountProcess_ = process;
    process->setProgram(QStringLiteral("udisksctl"));
    process->setArguments({QStringLiteral("mount"), QStringLiteral("-b"), devicePath});

    const auto complete = [this, process, devicePath](bool success, const QString &message) {
        if (process != mountProcess_) return;

        mountProcess_ = nullptr;
        refreshWelcomeScreen();
        setMountInProgress(false);
        process->deleteLater();

        if (!success) {
            QMessageBox::warning(this,
                                 tr("Mount Failed"),
                                 message.isEmpty() ? tr("Unable to mount %1.").arg(devicePath) : message);
            return;
        }

        const VolumeInfo *volume = fileSystems_.findVolumeByDevice(devicePath.toStdString());
        if (!volume || !volume->mounted || volume->mountPoint.empty()) {
            QMessageBox::warning(this,
                                 tr("Mount Failed"),
                                 tr("Mounted %1, but no mount point could be resolved.").arg(devicePath));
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

void MainWindow::onScanFinished(EntryRef root, MountInfo mount) {
    scanPollTimer_->stop();

    if (scanThread_) {
        scanThread_->wait();
        delete scanThread_;
        scanThread_ = nullptr;
    }

    const auto rootFailure = [this](const QString &path) {
        return tr("Unable to scan \"%1\".\n\n%2").arg(path, errnoMessage(scanner_.rootError()));
    };
    if (activeScanMode_ == ScanMode::ContinueMountPoint) {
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
            continueSucceeded = true;
        }

        flameStack_->setCurrentIndex(1);
        dirListView_->setEnabled(true);
        overviewAction_->setEnabled(true);
        rescanAction_->setEnabled(true);

        if (currentRoot_.valid()) {
            dirListView_->setRoot(entryStore_, nameStore_, currentRoot_);
            graphWidget_->setStores(&entryStore_, &nameStore_);

            const EntryRef refreshTarget = continueSucceeded ? continuedMount : fallbackTarget;
            const EntryRef target = refreshTarget.valid() ? refreshTarget : currentRoot_;
            if (target.valid() && target != currentRoot_) dirListView_->selectEntry(target);

            syncGraphSelection();
        }

        activeScanMode_ = ScanMode::FullRootScan;
        pendingContinueMount_ = kNoEntry;
        scanErrorBar_->refresh();
        if (continueSucceeded && scanner_.truncated()) showTruncatedScanWarning();
        return;
    }

    if (scanner_.stopped()) {
        clearScanData();
        setCurrentEntry(kNoEntry);
        graphFocusDir_ = kNoEntry;
        dirListView_->setEnabled(true);
        viewStack_->setCurrentIndex(0);
        refreshWelcomeScreen();
        activeScanMode_ = ScanMode::FullRootScan;
        pendingContinueMount_ = kNoEntry;
        if (!currentRoot_.valid()) {
            toolbar_->setVisible(false);
        } else {
            overviewAction_->setText(tr("Back"));
            rescanAction_->setVisible(false);
        }
        return;
    }

    if (!root.valid()) {
        clearScanData();
        setCurrentEntry(kNoEntry);
        graphFocusDir_ = kNoEntry;
        dirListView_->setEnabled(true);
        viewStack_->setCurrentIndex(0);
        refreshWelcomeScreen();
        toolbar_->setVisible(false);
        activeScanMode_ = ScanMode::FullRootScan;
        pendingContinueMount_ = kNoEntry;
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

    currentRoot_ = root;
    mountInfos_.emplace_back(root, std::move(mount));
    rescanAction_->setEnabled(true);
    setCurrentEntry(kNoEntry);
    graphFocusDir_ = root;

    // Only a scan that shows a result counts: a failed or stopped one leaves the list as it was.
    AppSettings settings;
    addRecentDirectory(settings, lastScanPath_);
    // Overview may be open while the scan finishes, and it would keep showing the list from before.
    welcomeWidget_->refreshRecentDirectories();

    dirListView_->setRoot(entryStore_, nameStore_, root);
    graphWidget_->setStores(&entryStore_, &nameStore_);
    syncGraphSelection();
    activeScanMode_ = ScanMode::FullRootScan;
    pendingContinueMount_ = kNoEntry;
    scanErrorBar_->refresh();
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
    if (entryShortcutAllowed()) showInFileManager(this, pathsForEntries(selectedEntriesOr(currentEntry_)));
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
    if (!removal_ && entryShortcutAllowed()) beginRemoval(nullptr, kNoEntry, actionTargets(), false, false);
}

void MainWindow::deleteCurrentEntryPermanently() {
    if (!removal_ && entryShortcutAllowed()) beginRemoval(nullptr, kNoEntry, actionTargets(), true, false);
}

void MainWindow::beginRemoval(QWidget *origin,
                              EntryRef fileRoot,
                              std::vector<EntryRef> refs,
                              bool permanent,
                              bool all,
                              std::vector<DuplicateCheck> duplicates) {
    if (removal_ || scanThread_ || mountProcess_ || !currentRoot_.valid() || refs.empty()) return;
    if (origin && (!fileListHub_->holdsWindow(origin) || !origin->isVisible())) return;
    removalOrigin_ = origin;
    removal_ = std::make_unique<RemovalBatch>(entryStore_,
                                              nameStore_,
                                              currentRoot_,
                                              fileRoot,
                                              permanent,
                                              all,
                                              std::move(refs),
                                              std::move(duplicates));
    fileListHub_->setRemovalBusy(true);
    updateEntryActions();
    runRemovalJob(true);
}

namespace {

// Stop, Escape and the title-bar close button all request cancellation.
// Only the worker completion dismisses the modal dialog.
class RemovalProgress final : public QDialog {
public:
    RemovalProgress(QWidget *parent, const RemovalBatch &batch, bool preparing, std::jthread &worker)
        : QDialog(parent) {
        setWindowTitle(batch.title());
        setWindowModality(Qt::ApplicationModal);
        auto *layout = new QVBoxLayout(this);
        auto *label = new QLabel(preparing ? tr("Checking selection…") : tr("Processing files…"), this);
        layout->addWidget(label);
        auto *bar = new QProgressBar(this);
        bar->setRange(0, preparing ? 0 : static_cast<int>(batch.targets.size()));
        bar->setFormat(QStringLiteral("%v / %m"));
        layout->addWidget(bar);
        stop_ = new QPushButton(tr("Stop"), this);
        layout->addWidget(stop_, 0, Qt::AlignRight);
        connect(stop_, &QPushButton::clicked, this, [this, &worker, label] {
            worker.request_stop();
            stop_->setEnabled(false);
            label->setText(tr("Stopping…"));
        });
        if (!preparing) {
            auto *timer = new QTimer(this);
            connect(timer, &QTimer::timeout, this, [&batch, bar] { bar->setValue(batch.processed.load()); });
            timer->start(100);
        }
        QTimer::singleShot(300, this, &QWidget::show);
    }

    void reject() override { stop_->click(); }

private:
    QPushButton *stop_;
};

} // namespace

QWidget *MainWindow::removalParent() {
    return removalOrigin_ && removalOrigin_->isVisible() ? removalOrigin_.data() : this;
}

void MainWindow::runRemovalJob(bool preparing) {
    QPointer<QDialog> progress = new RemovalProgress(removalParent(), *removal_, preparing, removalWorker_);

    // A deletion or Trash destination can affect other roots on the same storage pool.
    std::vector<std::pair<EntryRef, std::string>> localRoots;
    if (!preparing) {
        for (const auto &[root, info] : mountInfos_) {
            if (info.isLocal()) localRoots.emplace_back(root, entryPathBytes(entryStore_, nameStore_, root).toStdString());
        }
    }

    // Independent of the hub: closing the origin must not drop a partially completed batch.
    const auto done = [this, preparing, progress](MountInfos refreshed) {
        if (removalWorker_.joinable()) removalWorker_.join();
        delete progress.data();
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
    if (!message.isEmpty()) {
        auto *box = new QMessageBox(QMessageBox::Warning, removal_->title(), {}, QMessageBox::Ok, removalParent());
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->setTextFormat(Qt::PlainText);
        box->setText(message);
        box->open();
    }
    removal_.reset();
    removalOrigin_.clear();
    fileListHub_->setRemovalBusy(false);
    updateEntryActions();
}

void MainWindow::showEntryContextMenu(EntryRef ref, QPoint globalPos) {
    showEntryContextMenuInternal(ref, globalPos, false);
}

void MainWindow::showDirListContextMenu(EntryRef ref, QPoint globalPos) {
    showEntryContextMenuInternal(ref, globalPos, true);
}

} // namespace ldirstat
