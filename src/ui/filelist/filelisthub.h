#pragma once

#include <QObject>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "direntrystore.h"
#include "filelist/fileindex.h"
#include "namestore.h"

class QWidget;

namespace ldirstat {

class FileListWindow;

// Owns the FileIndex shared by every File List window and runs their worker jobs (index build, filter,
// sort). Owned by MainWindow, GUI thread only.
//
// Single-writer rule: no job may read the stores while they change. Before any store mutation MainWindow
// calls closeAll(), which cancels and joins every job, closes every window and drops the index.
class FileListHub : public QObject {
    Q_OBJECT

public:
    FileListHub(const DirEntryStore &entries, const NameStore &names, QWidget *mainWindow);
    ~FileListHub() override;

    // Opens a new File List window listing the files under `root`, a directory inside the scan at scanRoot.
    void openWindow(EntryRef scanRoot, EntryRef root);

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

private:
    struct Job {
        uint64_t id = 0;
        const QObject *owner = nullptr;
        std::thread thread;
    };

    void finishJob(uint64_t id, const std::function<void()> &done);

    const DirEntryStore &entries_;
    const NameStore &names_;
    QWidget *mainWindow_ = nullptr;
    int threadCount_ = 1;

    std::vector<Job> jobs_;
    uint64_t nextJobId_ = 0;
    std::vector<FileListWindow *> windows_;

    EntryRef scanRoot_ = kNoEntry;
    std::shared_ptr<const FileIndex> index_;
    bool indexBuilding_ = false;
    bool indexFailed_ = false;
    uint64_t generation_ = 1;
    std::atomic<uint64_t> indexCancel_{0};
};

} // namespace ldirstat
