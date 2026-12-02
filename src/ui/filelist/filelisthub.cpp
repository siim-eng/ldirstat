#include "filelisthub.h"

#include "filelistwindow.h"

#include <QMetaObject>
#include <QThread>
#include <QWidget>

#include <algorithm>
#include <utility>

namespace ldirstat {

FileListHub::FileListHub(const DirEntryStore &entries, const NameStore &names, QWidget *mainWindow)
    : QObject(mainWindow),
      entries_(entries),
      names_(names),
      mainWindow_(mainWindow),
      // The scanner's rule (MainWindow::startScan).
      threadCount_(std::clamp(QThread::idealThreadCount() / 2, 1, 8)) {}

FileListHub::~FileListHub() {
    closeAll();
}

void FileListHub::openWindow(EntryRef scanRoot, EntryRef root) {
    if (!scanRoot.valid() || !root.valid()) return;
    if (!index_ && !indexBuilding_) {
        scanRoot_ = scanRoot;
        indexFailed_ = false;
    }

    auto *window = new FileListWindow(this, root, mainWindow_);
    windows_.push_back(window);
    window->show();
}

void FileListHub::ensureIndex() {
    if (index_ || indexBuilding_ || indexFailed_ || !scanRoot_.valid()) return;

    indexBuilding_ = true;
    const uint64_t ticket = indexCancel_.load();
    const uint64_t generation = generation_;
    const EntryRef scanRoot = scanRoot_;
    auto built = std::make_shared<std::unique_ptr<FileIndex>>();
    runJob(this, [this, built, scanRoot, generation, ticket]() {
        *built = FileIndex::build(entries_, scanRoot, generation, CancelTicket{&indexCancel_, ticket});
    }, [this, built, ticket]() {
        indexBuilding_ = false;
        if (indexCancel_.load() != ticket) return;
        index_ = std::shared_ptr<const FileIndex>(std::move(*built));
        indexFailed_ = !index_;
        emit indexReady();
    });
}

void FileListHub::closeAll() {
    // Cancel first so every job stops at its next check, then join them all.
    ++indexCancel_;
    for (FileListWindow *window : windows_)
        window->cancelJobs();
    for (Job &job : jobs_)
        job.thread.join();
    jobs_.clear();

    const std::vector<FileListWindow *> windows = std::exchange(windows_, {});
    for (FileListWindow *window : windows) {
        window->detachFromHub();
        window->close();
    }

    index_.reset();
    indexBuilding_ = false;
    indexFailed_ = false;
    scanRoot_ = kNoEntry;
    ++generation_;
}

void FileListHub::runJob(const QObject *owner, std::function<void()> work, std::function<void()> done) {
    const uint64_t id = ++nextJobId_;
    Job job;
    job.id = id;
    job.owner = owner;
    // The completion is posted to the GUI thread; finishJob() drops it when the job was joined before.
    job.thread = std::thread([this, id, work = std::move(work), done = std::move(done)]() {
        work();
        QMetaObject::invokeMethod(this, [this, id, done]() { finishJob(id, done); }, Qt::QueuedConnection);
    });
    jobs_.push_back(std::move(job));
}

void FileListHub::joinJobs(const QObject *owner) {
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        if (it->owner != owner) {
            ++it;
            continue;
        }
        it->thread.join();
        it = jobs_.erase(it);
    }
}

void FileListHub::finishJob(uint64_t id, const std::function<void()> &done) {
    const auto it = std::find_if(jobs_.begin(), jobs_.end(), [id](const Job &job) { return job.id == id; });
    if (it == jobs_.end()) return;
    it->thread.join();
    jobs_.erase(it);
    done();
}

void FileListHub::windowDestroyed(FileListWindow *window) {
    windows_.erase(std::remove(windows_.begin(), windows_.end(), window), windows_.end());
}

} // namespace ldirstat
