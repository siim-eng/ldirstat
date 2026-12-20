#pragma once

#include <QWidget>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>

#include "direntry.h"
#include "filelist/fileindex.h"
#include "filelist/filequery.h"
#include "filelist/filequeryrunner.h"
#include "filelistfilters.h"
#include "filelistsnapshot.h"

class QAction;
class QCheckBox;
class QLabel;
class QLineEdit;
class QMenu;
class QProgressBar;
class QTableView;
class QTimer;
class QToolButton;

namespace ldirstat {

class FileListHub;
class FileListModel;
class FileListSelection;
class FileTypePicker;

// Non-modal "Find Files" window: every file under one directory, with a search field, Type and Modified filters
// and sortable columns. The filters are typed values next to the path text, never words in the search field.
// Filtering and sorting run on the hub's workers; only the result of the newest job is published, as one
// FileListSnapshot (rows, "Best name matches" strip, highlight query and sort indicator together).
// A top-level window without a parent; Ctrl+F focuses the search field, Escape closes the window.
class FileListWindow : public QWidget {
    Q_OBJECT

public:
    FileListWindow(FileListHub *hub,
                   EntryRef root,
                   TypeFilter initialTypeFilter = TypeFilter::none(),
                   std::optional<ModifiedTimeRange> initialModifiedTime = std::nullopt);
    ~FileListWindow() override;

    EntryRef root() const { return root_; }
    void focusSearch();

    // Called by the hub's fence: cancelJobs() before it joins the jobs, detachFromHub() after.
    void cancelJobs();
    void detachFromHub(bool refreshing = false);
    void attachToHub(FileListHub *hub);
    bool attachedTo(const FileListHub *hub) const { return hub_ == hub; }

signals:
    void detached();

protected:
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void onIndexReady();
    void onHeaderClicked(int section);
    // The file at a view row; kNoEntry for a section row or without an index.
    EntryRef fileAt(int viewRow) const;
    // Show in Main Window; ignored for kNoEntry or once detached from the hub.
    void showInMainWindow(EntryRef ref);
    void buildActions(QToolButton *button);
    void updateActions();
    void requestRemoval(bool permanent);
    QStringList selectedPaths();
    void showContextMenu(QPoint pos);
    // force: run even when the parsed query equals the last applied one.
    void applyQuery(bool force);
    // Each applies at once, together with pending search text.
    void setTypeFilter(TypeFilter filter);
    void setModifiedFilter(ModifiedPreset preset, std::optional<ModifiedTimeRange> range);
    void buildTypeMenu();
    void buildModifiedMenu();
    // Before the Type menu opens: counts the files under the root on first use (as File Category Statistics).
    void prepareTypeMenu();
    void editModifiedRange();
    void updateFilterButtons();
    void startFilter();
    void startSort();
    // A request for the window's index, root and latest sort, cancelled by `ticket`.
    QueryRequest makeRequest(uint64_t ticket) const;
    void publish(std::shared_ptr<const FileListSnapshot> snapshot);
    void updateSectionSpans();
    void updateRootLabel();
    void resizeNameAndFolderColumns();
    void startBusy(const QString &text);
    void stopBusy();
    void showStatus(const QString &text);
    void updateCounts();
    void syncSortIndicator();

    FileListHub *hub_ = nullptr;
    EntryRef root_;
    QString rootPath_;
    QLabel *rootLabel_ = nullptr;
    FileListModel *model_ = nullptr;
    QLineEdit *searchEdit_ = nullptr;
    QCheckBox *filenameOnlyCheck_ = nullptr; // "Filename only": FileQuery::scope
    QToolButton *typeButton_ = nullptr;
    QMenu *typeMenu_ = nullptr;
    FileTypePicker *typePicker_ = nullptr;
    QToolButton *modifiedButton_ = nullptr;
    QMenu *modifiedMenu_ = nullptr;
    QCheckBox *rankCheck_ = nullptr; // "Best matches": QueryRequest::rankMatches
    QLabel *diagnosticLabel_ = nullptr;
    QTableView *table_ = nullptr;
    FileListSelection *selection_ = nullptr;
    QMenu *actionsMenu_ = nullptr;
    QAction *selectAllAction_ = nullptr;
    QAction *invertAction_ = nullptr;
    QAction *clearAction_ = nullptr;
    QAction *showAction_ = nullptr; // Show in Main Window for the current row: Enter
    QAction *showInFileManagerAction_ = nullptr;
    QAction *copyAction_ = nullptr;
    QAction *copyPathAction_ = nullptr;
    QAction *trashAction_ = nullptr;
    QAction *deleteAction_ = nullptr;
    QLabel *coverageLabel_ = nullptr;
    QLabel *selectionLabel_ = nullptr;
    QLabel *countsLabel_ = nullptr;
    QLabel *busyLabel_ = nullptr;
    QProgressBar *busyBar_ = nullptr;
    QTimer *debounceTimer_ = nullptr;
    QTimer *busyTimer_ = nullptr;

    std::shared_ptr<const FileIndex> index_;
    uint32_t rootDir_ = 0;
    bool ready_ = false;
    bool published_ = false; // false during filter/sort and after a failed job
    struct ScrollAnchor {
        EntryRef top;
        int vertical = 0;
        int horizontal = 0;
        bool inStrip = false;
    };
    std::optional<ScrollAnchor> refreshAnchor_;
    bool queryApplied_ = false;
    bool filterRunning_ = false; // until its rows are published, including a follow-up sort
    // A finished filter whose sort spec went stale while it ran: sorted again before it is published.
    std::shared_ptr<const FileListSnapshot> pendingSnapshot_;
    FileQuery query_; // the last applied query
    TypeFilter typeFilter_;
    ModifiedPreset modifiedPreset_ = ModifiedPreset::Any; // how modifiedTime_ was picked, for its label
    std::optional<ModifiedTimeRange> modifiedTime_;
    SortSpec sort_; // the latest requested order (Size descending); the header shows the published one
    uint32_t totalFiles_ = 0;

    // Bumped by every new filter or sort, by cancelJobs() and on close. Jobs hold a pointer to it, so the
    // window joins its jobs before it is destroyed.
    std::atomic<uint64_t> cancel_{0};
    int minNameWidth_ = 0;
    int minFolderWidth_ = 0;
    double nameShare_ = 0.0;
    bool resizingColumns_ = false;
};

} // namespace ldirstat
