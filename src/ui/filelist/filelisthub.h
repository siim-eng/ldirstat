#pragma once

#include <QObject>
#include <QPointer>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "direntrystore.h"
#include "filelist/fileindex.h"
#include "filelist/filequery.h"
#include "namestore.h"

namespace ldirstat {

class FileListWindow;

// Owns the FileIndex shared by every File List window and runs their worker jobs (index build, filter,
// sort). Owned by MainWindow, GUI thread only. The windows are top-level windows without a parent, so the
// main window can be raised above them; the hub deletes those still alive when it is destroyed.
//
// Single-writer rule: no job may read the stores while they change. Before any store mutation MainWindow
// calls closeAll(), which cancels and joins every job, closes every window and drops the index.
class FileListHub : public QObject {
    Q_OBJECT

public:
    FileListHub(const DirEntryStore &entries, const NameStore &names, QObject *parent);
    ~FileListHub() override;

    // Opens a new File List window listing the files under `root`, a directory inside the scan at scanRoot.
    void openWindow(EntryRef scanRoot,
                    EntryRef root,
                    TypeFilter initialTypeFilter = TypeFilter::none(),
                    std::optional<ModifiedTimeRange> initialModifiedTime = std::nullopt);
    // Raises the newest open window listing `root`, or opens one, and focuses its search field.
    void showWindow(EntryRef scanRoot, EntryRef root);

    // Show in Main Window: emits showEntryRequested(ref) for a file of a window's result.
    void requestShowEntry(EntryRef ref) { emit showEntryRequested(ref); }

    // Mutation fence: cancel, then join, every job; close every window; drop the index.
    void closeAll();

    // Null until built (or when the build failed). Starts the build on a worker if needed.
    std::shared_ptr<const FileIndex> index() const { return index_; }
    bool indexFailed() const { return indexFailed_; }
    void ensureIndex();

    const DirEntryStore &entries() const { return entries_; }
    const NameStore &names() const { return names_; }
    int threadCount() const { return threadCount_; }

    // Runs `work` on a new worker thread, then `done` on the GUI thread. `done` is skipped when the job
    // was joined by joinJobs(owner) or closeAll() first. The owner must keep anything `work` references
    // alive until its jobs are joined.
    void runJob(const QObject *owner, std::function<void()> work, std::function<void()> done);

    // Joins the owner's jobs. The owner must have cancelled them first.
    void joinJobs(const QObject *owner);

    void windowDestroyed(FileListWindow *window);

signals:
    void indexReady();
    void showEntryRequested(EntryRef ref);

private:
    struct Job {
        uint64_t id = 0;
        const QObject *owner = nullptr;
        std::thread thread;
    };

    FileListWindow *createWindow(EntryRef scanRoot,
                                 EntryRef root,
                                 TypeFilter initialTypeFilter = TypeFilter::none(),
                                 std::optional<ModifiedTimeRange> initialModifiedTime = std::nullopt);
    void finishJob(uint64_t id, const std::function<void()> &done);

    const DirEntryStore &entries_;
    const NameStore &names_;
    int threadCount_ = 1;

    std::vector<Job> jobs_;
    uint64_t nextJobId_ = 0;
    std::vector<FileListWindow *> windows_; // open and attached, oldest first
    // Every window created and not yet deleted, closed ones included: a closed window is deleted later by
    // the event loop, which no longer runs when the hub is destroyed at exit.
    std::vector<QPointer<FileListWindow>> created_;

    EntryRef scanRoot_ = kNoEntry;
    std::shared_ptr<const FileIndex> index_;
    bool indexBuilding_ = false;
    bool indexFailed_ = false;
    uint64_t generation_ = 1;
    std::atomic<uint64_t> indexCancel_{0};
};

} // namespace ldirstat
