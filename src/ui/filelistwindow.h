#pragma once

#include <QWidget>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "direntry.h"
#include "fileindex.h"
#include "filequery.h"
#include "filequeryrunner.h"

class QLabel;
class QLineEdit;
class QProgressBar;
class QTableView;
class QTimer;

namespace ldirstat {

class FileListHub;
class FileListModel;

// Non-modal "File List" window: every file under one directory, with a search field and sortable columns.
// Filtering and sorting run on the hub's workers; only the result of the newest job is published.
class FileListWindow : public QWidget {
    Q_OBJECT

public:
    FileListWindow(FileListHub *hub, EntryRef root, QWidget *parent);
    ~FileListWindow() override;

    // Called by the hub's fence: cancelJobs() before it joins the jobs, detachFromHub() after.
    void cancelJobs();
    void detachFromHub();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void onIndexReady();
    void onHeaderClicked(int section);
    // force: run even when the parsed query equals the last applied one.
    void applyQuery(bool force);
    void startFilter();
    void startSort();
    void publish(std::shared_ptr<const std::vector<uint32_t>> rows, uint64_t bytes);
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
    QLabel *diagnosticLabel_ = nullptr;
    QTableView *table_ = nullptr;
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
    std::shared_ptr<const std::vector<uint32_t>> pendingRows_;
    uint64_t pendingBytes_ = 0;
    FileQuery query_;
    SortSpec sort_; // Size descending
    uint32_t totalFiles_ = 0;
    uint64_t shownBytes_ = 0;

    // Bumped by every new filter or sort, by cancelJobs() and on close. Jobs hold a pointer to it, so the
    // window joins its jobs before it is destroyed.
    std::atomic<uint64_t> cancel_{0};
};

} // namespace ldirstat
