#pragma once

#include <QMainWindow>
#include <QPointer>
#include <QThread>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "direntrystore.h"
#include "filelist/filequery.h"
#include "fileremoval.h"
#include "filesystem.h"
#include "namestore.h"
#include "scanfile.h"
#include "scaninfo.h"
#include "scanner.h"
#include "themecolors.h"

class QAction;
class QCloseEvent;
class QHBoxLayout;
class QLabel;
class QMenu;
class QProcess;
class QStackedWidget;
class QSplitter;
class QTimer;
class QToolBar;
class QToolButton;
class QWidget;

namespace ldirstat {

class DirListView;
class FileListHub;
class FileListWindow;
class FlameGraphWidget;
class GraphWidget;
class HeaderTreeMapWidget;
class MainWindowBuilder;
class MountSpaceBar;
class PackedTreeMapWidget;
class ScanProgressWidget;
class ScanErrorBar;
struct StartupPath;
class WelcomeWidget;

class MainWindow : public QMainWindow {
    Q_OBJECT
    friend class MainWindowBuilder;
    friend struct MountSpaceTest;
    friend struct OperationTest;

public:
    explicit MainWindow(QWidget *parent = nullptr, bool loadWelcome = true);
    ~MainWindow() override;

    void scanDirectory(const QString &path);
    // Shows the scan in a file of LDirStat, ncdu or gdu. If that fails, the current scan stays.
    void openSavedScan(const QString &path);
    void openStartupPath(const StartupPath &startup);

protected:
    void changeEvent(QEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void onOverview();
    void onRescan();
    void onSaveScan();
    void onOpenSavedScan();
    void onDirSelected(EntryRef ref);
    void onEntrySelected(EntryRef ref);
    void onGraphEntrySelected(EntryRef ref);
    void onScanPollTick();
    void onStopScan();
    void openCurrentEntry();
    void showCurrentSelectionInFileManager();
    void openCurrentEntryTerminal();
    void copyCurrentEntry();
    void copyCurrentEntryPath();
    void copyCurrentDirectoryPath();
    void clearDirectoryBreadcrumb();
    void openHelpPage();
    void reportIssue();
    void showAboutDialog();
    void trashCurrentEntry();
    void deleteCurrentEntryPermanently();
    void startScan(const QString &path);
    void mountAndScan(const QString &devicePath);
    void showEntryContextMenu(EntryRef ref, QPoint globalPos);
    void showDirListContextMenu(EntryRef ref, QPoint globalPos);
    // Ctrl+F opens Find Files for the whole scan and focuses the search field.
    void findFiles();
    // Show in Main Window from Find Files: raise this window and select ref in its parent directory.
    void showFileListEntry(EntryRef ref);

private:
    // Only one of these can run at a time. A mount passes on to the scan that follows it without a gap, and a
    // removal lasts from the check of the selection through its confirmation to the updated tree.
    enum class Operation : uint8_t {
        None,
        Scan,
        ContinueScan,
        Mount,
        Removal,
        Save,
        Load,
    };
    // Identifies the operation and the scan that a delayed callback belongs to.
    struct OperationTag {
        uint64_t operation = 0;
        uint64_t document = 0;
    };

    bool operationActive() const { return activeOp_ != Operation::None; }
    void beginOperation(Operation operation);
    void endOperation();
    OperationTag operationTag() const { return {opGeneration_, scanInfo_.documentGeneration}; }
    // Every delayed callback must check this before it touches the UI or an EntryRef.
    bool isCurrent(OperationTag tag) const;
    // Whether an action may open, copy, remove or scan the files behind the entries. The entry handlers check
    // this themselves, because a disabled action does not cover every way to reach them.
    bool canModifyLiveFiles() const;
    bool canOpenSavedScan() const;

    void onScanFinished(OperationTag tag, EntryRef root, MountInfo mount);
    void refreshWelcomeScreen();
    void clampFrameIfNeeded();
    void setMountInProgress(bool inProgress, const QString &status = {});
    bool isGraphPageVisible() const;
    bool entryShortcutAllowed() const;
    bool shouldForwardDirListKey(QObject *watched, QEvent *event) const;
    EntryRef graphFocusForEntry(EntryRef ref) const;
    bool isEntryInSubtree(EntryRef ref, EntryRef ancestor) const;
    void setCurrentEntry(EntryRef ref);
    void openEntry(EntryRef ref);
    void openEntryTerminal(EntryRef ref);
    void showEntriesInFileManager(const std::vector<EntryRef> &refs);
    void copyEntries(const std::vector<EntryRef> &refs);
    void copyEntryPaths(const std::vector<EntryRef> &refs);
    void syncGraphHighlight();
    void syncGraphSelection();
    void updateActions();
    void updateBreadcrumbPath();
    EntryRef breadcrumbDirectory() const;
    const MountInfo *mountInfoFor(EntryRef directory) const;
    bool dirListSelectionIsActive() const;
    std::vector<EntryRef> actionTargets() const;
    std::vector<EntryRef> selectedEntriesOr(EntryRef fallback) const;
    std::vector<EntryRef> collapseNestedTargets(const std::vector<EntryRef> &refs) const;
    // `fileRoot` limits a removal from an analysis window to files below its directory. It is invalid for
    // main-window selections. `duplicates` adds the identity checks of a duplicate search.
    void beginRemoval(QWidget *origin,
                      EntryRef fileRoot,
                      std::vector<EntryRef> refs,
                      bool permanent,
                      bool all,
                      std::vector<DuplicateCheck> duplicates = {});
    void runRemovalJob(bool preparing);
    bool removalOriginReady() const;
    QWidget *removalParent();
    void confirmRemoval();
    void finishRemoval(const QString &message);
    void applyPostRemovalState(const std::vector<EntryRef> &removedRefs);
    // Asks where to save the scan. Returns an empty path if the user cancels.
    ScanFileTarget askForSaveTarget();
    void saveScanTo(const ScanFileTarget &target);
    // Shows a loaded scan instead of the current one.
    void replaceScan(const QString &path, LoadedScan &scan);
    // Detaches every view from the stores and empties them.
    void clearScanData();
    // Shows the tree in the stores. `scanInfo_` and `mountInfos_` must describe it already.
    void showScan(EntryRef root);
    // After every change of `scanInfo_.origin`: the window title, and the banner that replaces the free space bar.
    void updateScanOrigin();
    void showTruncatedScanWarning();
    void startContinueScan(EntryRef ref);
    void addDirectoryActions(QMenu *menu, EntryRef ref);
    void showEntryContextMenuInternal(EntryRef ref, QPoint globalPos, bool fromDirList);
    void navigateToEntry(EntryRef ref);
    bool canListFiles(EntryRef dir) const;
    void findFilesIn(EntryRef ref);
    void openFileList(EntryRef ref,
                      TypeFilter initialTypeFilter = TypeFilter::none(),
                      std::optional<ModifiedTimeRange> initialModifiedTime = std::nullopt,
                      QWidget *returnTo = nullptr);
    void openCategoryStats(EntryRef ref);
    void openModifiedTimeHistogram(EntryRef ref);
    void openDuplicates(EntryRef ref);
    QString pathForEntry(EntryRef ref) const;
    QStringList pathsForEntries(const std::vector<EntryRef> &refs) const;

    QThread *scanThread_ = nullptr;
    QProcess *mountProcess_ = nullptr;
    QString lastScanPath_;
    EntryRef pendingContinueMount_ = kNoEntry;

    // Core state.
    FileSystems fileSystems_;
    using MountInfos = std::vector<std::pair<EntryRef, MountInfo>>;
    MountInfos mountInfos_;
    DirEntryStore entryStore_;
    NameStore nameStore_;
    Scanner scanner_;
    ScanInfo scanInfo_;

    Operation activeOp_ = Operation::None;
    uint64_t opGeneration_ = 0;

    EntryRef currentRoot_ = kNoEntry;
    EntryRef currentEntry_ = kNoEntry;
    EntryRef graphFocusDir_ = kNoEntry;
    ThemeColors themeColors_;
    FileListHub *fileListHub_ = nullptr; // child QObject; closeAll() before every store mutation

    std::unique_ptr<RemovalBatch> removal_;
    QPointer<QWidget> removalOrigin_;
    std::jthread removalWorker_;
    std::jthread saveWorker_; // reads the stores
    std::jthread loadWorker_;

    // UI widgets (created by builder, parented to this).
    QToolBar *toolbar_ = nullptr;
    QAction *overviewAction_ = nullptr;
    QAction *actionsMenuAction_ = nullptr; // the toolbar button with the next three
    QAction *rescanAction_ = nullptr;
    QAction *saveScanAction_ = nullptr;
    QAction *openScanAction_ = nullptr;
    QAction *openEntryAction_ = nullptr;
    QAction *showInFileManagerAction_ = nullptr;
    QAction *openEntryTerminalAction_ = nullptr;
    QAction *copyEntryAction_ = nullptr;
    QAction *copyEntryPathAction_ = nullptr;
    QAction *trashEntryAction_ = nullptr;
    QAction *deleteEntryPermanentlyAction_ = nullptr;
    QWidget *breadcrumbPathWidget_ = nullptr;
    QHBoxLayout *breadcrumbPathLayout_ = nullptr;
    QToolButton *breadcrumbCopyButton_ = nullptr;
    QToolButton *breadcrumbClearButton_ = nullptr;
    QToolButton *graphTypeButton_ = nullptr;
    QAction *graphTypeAction_ = nullptr;
    QStackedWidget *viewStack_ = nullptr;
    WelcomeWidget *welcomeWidget_ = nullptr;
    DirListView *dirListView_ = nullptr;
    QStackedWidget *flameStack_ = nullptr;
    QStackedWidget *graphTypeStack_ = nullptr;
    FlameGraphWidget *flameGraphWidget_ = nullptr;
    HeaderTreeMapWidget *headerTreeMapWidget_ = nullptr;
    PackedTreeMapWidget *packedTreeMapWidget_ = nullptr;
    GraphWidget *graphWidget_ = nullptr;
    MountSpaceBar *mountSpaceBar_ = nullptr;
    QLabel *savedScanBanner_ = nullptr;
    ScanErrorBar *scanErrorBar_ = nullptr;
    ScanProgressWidget *scanProgress_ = nullptr;
    QTimer *scanPollTimer_ = nullptr;
    bool contextMenuFromDirList_ = false;
    bool pendingFrameClamp_ = true;
    QRect pendingNormalGeometry_;
};

} // namespace ldirstat
