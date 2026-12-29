#pragma once

#include <QObject>
#include <QPointer>
#include <QWidget>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_set>
#include <vector>

#include "direntrystore.h"
#include "filelist/fileindex.h"
#include "filelist/filequery.h"
#include "namestore.h"
#include "scaninfo.h"

namespace ldirstat {

class FileListWindow;
Q_MOC_INCLUDE("filelist/filelistwindow.h")

// Owns the FileIndex shared by every File List window and runs their worker jobs (index build, filter,
// sort). Owned by MainWindow, GUI thread only. File List and tracked scan windows (statistics, histogram)
// are top-level windows without a parent, so the main window can be raised above them; the hub deletes
// those still alive when it is destroyed.
//
// Single-writer rule: no job or window may read the stores while they change. Before any store mutation
// MainWindow calls closeAll(), which cancels and joins every job, detaches every window and drops the index.
class FileListHub : public QObject {
    Q_OBJECT

public:
    // `scan` describes the scan in the stores. It must stay current, and outlive the windows.
    FileListHub(const DirEntryStore &entries, const NameStore &names, const ScanInfo &scan, QObject *parent);
    ~FileListHub() override;

    // Opens a new File List window listing the files under `root`, a directory inside the scan at scanRoot.
    // When `returnTo` is set and still open when the window closes, it is raised back to the front.
    void openWindow(EntryRef scanRoot,
                    EntryRef root,
                    TypeFilter initialTypeFilter = TypeFilter::none(),
                    std::optional<ModifiedTimeRange> initialModifiedTime = std::nullopt,
                    QWidget *returnTo = nullptr);
    // Raises the newest open window listing `root`, or opens one, and focuses its search field.
    void showWindow(EntryRef scanRoot, EntryRef root);

    // Takes ownership of a parentless scan-bound window (statistics, histogram): configures delete/quit
    // attributes, closes it in closeAll(), and deletes it in ~FileListHub() if still alive at exit.
    // Set its title first: for a saved scan, the hub adds a note to it.
    void trackWindow(QWidget *window);

    // Show in Main Window: emits showEntryRequested(ref) for a file of a window's result.
    void requestShowEntry(EntryRef ref) { emit showEntryRequested(ref); }

    // Whether MainWindow scans, mounts, removes, saves or loads.
    bool operationActive() const { return operationActive_; }
    void setOperationActive(bool active);
    // Whether a window may open, copy, read or remove the files behind the entries.
    bool canModifyLiveFiles() const { return !scan_.readOnly() && !operationActive_; }

    // Duplicate searches of all windows. A search counts until it has finished or was abandoned.
    void setDuplicateSearchRunning(const QWidget *window, bool running);
    bool duplicateSearchRunning() const { return !duplicateSearches_.empty(); }

    // Cancel and join all jobs before mutation. Only a file-only removal can keep its
    // initiating window. A File List window is detached until the store update is complete. A tracked
    // window must be idle and updated before it is painted again.
    void closeAll(const QWidget *keep = nullptr);
    // Whether closeAll() would still close this window.
    bool holdsWindow(const QWidget *window) const;
    void reattach(FileListWindow *window, EntryRef scanRoot);

    // Null until built (or when the build failed). Starts the build on a worker if needed.
    std::shared_ptr<const FileIndex> index() const { return index_; }
    bool indexFailed() const { return indexFailed_; }
    void ensureIndex();

    const DirEntryStore &entries() const { return entries_; }
    const NameStore &names() const { return names_; }
    const ScanInfo &scan() const { return scan_; }
    int threadCount() const { return threadCount_; }

    // Runs `work` on a new worker thread, then `done` on the GUI thread, also when `work` throws, so
    // `work` must publish its result last. `done` is skipped when the job was joined by joinJobs(owner) or
    // closeAll() first. The owner must keep anything `work` references alive until its jobs are joined.
    void runJob(const QObject *owner, std::function<void()> work, std::function<void()> done);

    // Joins the owner's jobs. The owner must have cancelled them first.
    void joinJobs(const QObject *owner);

    void windowDestroyed(FileListWindow *window);

signals:
    void indexReady();
    void operationActiveChanged();
    void duplicateSearchRunningChanged();
    void removalRequested(FileListWindow *origin, std::vector<EntryRef> refs, bool permanent, bool all);
    void showEntryRequested(EntryRef ref);

private:
    struct Job {
        uint64_t id = 0;
        const QObject *owner = nullptr;
        std::thread thread;
    };

    struct OpenWindow {
        FileListWindow *window = nullptr;
        QPointer<QWidget> returnTo;
    };

    FileListWindow *createWindow(EntryRef scanRoot,
                                 EntryRef root,
                                 TypeFilter initialTypeFilter = TypeFilter::none(),
                                 std::optional<ModifiedTimeRange> initialModifiedTime = std::nullopt,
                                 QWidget *returnTo = nullptr);
    void markSavedScan(QWidget *window) const;
    void finishJob(uint64_t id, const std::function<void()> &done);

    const DirEntryStore &entries_;
    const NameStore &names_;
    const ScanInfo &scan_;
    int threadCount_ = 1;

    std::vector<Job> jobs_;
    uint64_t nextJobId_ = 0;
    std::vector<OpenWindow> windows_;           // open and attached File List windows, oldest first
    std::vector<QPointer<QWidget>> auxWindows_; // open scan-bound windows closed by closeAll()
    // Every window owned by the hub and not yet deleted, closed ones included: a closed window is deleted
    // later by the event loop, which no longer runs when the hub is destroyed at exit.
    std::vector<QPointer<QWidget>> created_;

    EntryRef scanRoot_ = kNoEntry;
    std::shared_ptr<const FileIndex> index_;
    std::unordered_set<const QWidget *> duplicateSearches_; // windows with a running search
    bool operationActive_ = false;
    bool indexBuilding_ = false;
    bool indexFailed_ = false;
    std::atomic<uint64_t> indexCancel_{0};
};

} // namespace ldirstat
