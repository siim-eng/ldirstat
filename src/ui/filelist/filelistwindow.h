#pragma once

#include <QWidget>

#include <atomic>
#include <cstdint>
#include <memory>

#include "direntry.h"
#include "filelist/fileindex.h"
#include "filelist/filequery.h"
#include "filelist/filequeryrunner.h"
#include "filelistsnapshot.h"

class QAction;
class QCheckBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QTableView;
class QTimer;

namespace ldirstat {

class FileListHub;
class FileListModel;

// Non-modal "File List" window: every file under one directory, with a search field and sortable columns.
// Filtering and sorting run on the hub's workers; only the result of the newest job is published, as one
// FileListSnapshot (rows, "Best name matches" strip, highlight query and sort indicator together).
// A top-level window without a parent; Ctrl+F focuses the search field, Escape closes the window.
class FileListWindow : public QWidget {
    Q_OBJECT

public:
    FileListWindow(FileListHub *hub, EntryRef root);
    ~FileListWindow() override;

    EntryRef root() const { return root_; }
    void focusSearch();

    // Called by the hub's fence: cancelJobs() before it joins the jobs, detachFromHub() after.
    void cancelJobs();
    void detachFromHub();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void onIndexReady();
    void onHeaderClicked(int section);
    // The file at a view row; kNoEntry for a section row or without an index.
    EntryRef fileAt(int viewRow) const;
    // Show in Main Window; ignored for kNoEntry or once detached from the hub.
    void showInMainWindow(EntryRef ref);
    void showContextMenu(QPoint pos);
    // force: run even when the parsed query equals the last applied one.
    void applyQuery(bool force);
    void startFilter();
    void startSort();
    // A request for the window's index, root and latest sort, cancelled by `ticket`.
    QueryRequest makeRequest(uint64_t ticket) const;
    void publish(std::shared_ptr<const FileListSnapshot> snapshot);
    void updateSectionSpans();
    void updateRootLabel();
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
    QCheckBox *rankCheck_ = nullptr; // "Best name matches": QueryRequest::rankMatches
    QLabel *diagnosticLabel_ = nullptr;
    QTableView *table_ = nullptr;
    QAction *showAction_ = nullptr; // Show in Main Window for the current row: Enter
    QLabel *countsLabel_ = nullptr;
    QLabel *busyLabel_ = nullptr;
    QProgressBar *busyBar_ = nullptr;
    QTimer *debounceTimer_ = nullptr;
    QTimer *busyTimer_ = nullptr;

    std::shared_ptr<const FileIndex> index_;
    uint32_t rootDir_ = 0;
    bool ready_ = false;
    bool queryApplied_ = false;
    bool filterRunning_ = false; // until its rows are published, including a follow-up sort
    // A finished filter whose sort spec went stale while it ran: sorted again before it is published.
    std::shared_ptr<const FileListSnapshot> pendingSnapshot_;
    FileQuery query_; // the last applied query
    SortSpec sort_;   // the latest requested order (Size descending); the header shows the published one
    uint32_t totalFiles_ = 0;

    // Bumped by every new filter or sort, by cancelJobs() and on close. Jobs hold a pointer to it, so the
    // window joins its jobs before it is destroyed.
    std::atomic<uint64_t> cancel_{0};
};

} // namespace ldirstat
