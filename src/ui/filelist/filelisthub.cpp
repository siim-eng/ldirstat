#include "filelisthub.h"

#include "filelistwindow.h"

#include <QMetaObject>
#include <QThread>

#include <algorithm>
#include <utility>

namespace ldirstat {

FileListHub::FileListHub(const DirEntryStore &entries, const NameStore &names, QObject *parent)
    : QObject(parent),
      entries_(entries),
      names_(names),
      // The scanner's rule (MainWindow::startScan).
      threadCount_(std::clamp(QThread::idealThreadCount() / 2, 1, 8)) {}

FileListHub::~FileListHub() {
    closeAll();
    for (const QPointer<FileListWindow> &window : created_)
        delete window.data();
}

void FileListHub::openWindow(EntryRef scanRoot,
                             EntryRef root,
                             TypeFilter initialTypeFilter,
                             std::optional<ModifiedTimeRange> initialModifiedTime) {
    if (FileListWindow *window = createWindow(scanRoot, root, initialTypeFilter, initialModifiedTime)) window->show();
}

void FileListHub::showWindow(EntryRef scanRoot, EntryRef root) {
    const auto open = std::find_if(windows_.rbegin(), windows_.rend(), [root](const FileListWindow *window) {
        return window->root() == root && window->isVisible();
    });
    FileListWindow *window = open != windows_.rend() ? *open : createWindow(scanRoot, root);
    if (!window) return;

    if (window->isMinimized())
        window->showNormal();
    else
        window->show();
    window->raise();
    window->activateWindow();
    window->focusSearch();
}

FileListWindow *FileListHub::createWindow(EntryRef scanRoot,
                                          EntryRef root,
                                          TypeFilter initialTypeFilter,
                                          std::optional<ModifiedTimeRange> initialModifiedTime) {
    if (!scanRoot.valid() || !root.valid()) return nullptr;
    if (!index_ && !indexBuilding_) {
        scanRoot_ = scanRoot;
        indexFailed_ = false;
    }

    created_.erase(std::remove(created_.begin(), created_.end(), nullptr), created_.end());
    auto *window = new FileListWindow(this, root, initialTypeFilter, initialModifiedTime);
    windows_.push_back(window);
    created_.emplace_back(window);
    return window;
}

void FileListHub::ensureIndex() {
    if (index_ || indexBuilding_ || indexFailed_ || !scanRoot_.valid()) return;

    indexBuilding_ = true;
    const uint64_t ticket = indexCancel_.load();
    const uint64_t generation = generation_;
    const EntryRef scanRoot = scanRoot_;
    auto built = std::make_shared<std::unique_ptr<FileIndex>>();
    runJob(this, [this, built, scanRoot, generation, ticket]() {
        *built = FileIndex::build(entries_, names_, scanRoot, generation, CancelTicket{&indexCancel_, ticket});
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
