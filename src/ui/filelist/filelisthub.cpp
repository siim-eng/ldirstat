#include "filelisthub.h"

#include "filelistwindow.h"

#include <QMetaObject>
#include <QThread>

#include <algorithm>
#include <exception>
#include <utility>

namespace ldirstat {

FileListHub::FileListHub(const DirEntryStore &entries, const NameStore &names, const ScanInfo &scan, QObject *parent)
    : QObject(parent),
      entries_(entries),
      names_(names),
      scan_(scan),
      // The scanner's rule (MainWindow::startScan).
      threadCount_(std::clamp(QThread::idealThreadCount() / 2, 1, 8)) {}

FileListHub::~FileListHub() {
    closeAll();
    for (const QPointer<QWidget> &window : created_)
        delete window.data();
}

void FileListHub::openWindow(EntryRef scanRoot,
                             EntryRef root,
                             TypeFilter initialTypeFilter,
                             std::optional<ModifiedTimeRange> initialModifiedTime,
                             QWidget *returnTo) {
    if (FileListWindow *window = createWindow(scanRoot, root, initialTypeFilter, initialModifiedTime, returnTo)) {
        window->show();
        window->raise();
        window->activateWindow();
    }
}

void FileListHub::showWindow(EntryRef scanRoot, EntryRef root) {
    const auto open = std::find_if(windows_.rbegin(), windows_.rend(), [root](const OpenWindow &entry) {
        return entry.window->root() == root && entry.window->isVisible();
    });
    FileListWindow *window = open != windows_.rend() ? open->window : createWindow(scanRoot, root);
    if (!window) return;

    if (window->isMinimized())
        window->showNormal();
    else
        window->show();
    window->raise();
    window->activateWindow();
    window->focusSearch();
}

void FileListHub::trackWindow(QWidget *window) {
    if (!window) return;
    markSavedScan(window);
    window->setAttribute(Qt::WA_DeleteOnClose);
    // Closing the main window quits the application even while these windows are open.
    window->setAttribute(Qt::WA_QuitOnClose, false);

    auxWindows_.erase(std::remove(auxWindows_.begin(), auxWindows_.end(), nullptr), auxWindows_.end());
    created_.erase(std::remove(created_.begin(), created_.end(), nullptr), created_.end());
    auxWindows_.emplace_back(window);
    created_.emplace_back(window);
}

void FileListHub::markSavedScan(QWidget *window) const {
    if (scan_.origin == ScanInfo::Origin::Saved) window->setWindowTitle(tr("%1 (saved scan)").arg(window->windowTitle()));
}

FileListWindow *FileListHub::createWindow(EntryRef scanRoot,
                                          EntryRef root,
                                          TypeFilter initialTypeFilter,
                                          std::optional<ModifiedTimeRange> initialModifiedTime,
                                          QWidget *returnTo) {
    if (!scanRoot.valid() || !root.valid()) return nullptr;
    if (!index_ && !indexBuilding_) {
        scanRoot_ = scanRoot;
        indexFailed_ = false;
    }

    created_.erase(std::remove(created_.begin(), created_.end(), nullptr), created_.end());
    auto *window = new FileListWindow(this, root, initialTypeFilter, initialModifiedTime);
    markSavedScan(window);
    windows_.push_back({window, returnTo});
    created_.emplace_back(window);
    return window;
}

void FileListHub::ensureIndex() {
    if (index_ || indexBuilding_ || indexFailed_ || !scanRoot_.valid()) return;

    indexBuilding_ = true;
    const uint64_t ticket = indexCancel_.load();
    const EntryRef scanRoot = scanRoot_;
    auto built = std::make_shared<std::unique_ptr<FileIndex>>();
    runJob(this, [this, built, scanRoot, ticket]() {
        *built = FileIndex::build(entries_, names_, scanRoot, CancelTicket{&indexCancel_, ticket});
    }, [this, built, ticket]() {
        indexBuilding_ = false;
        if (indexCancel_.load() != ticket) return;
        index_ = std::shared_ptr<const FileIndex>(std::move(*built));
        indexFailed_ = !index_;
        emit indexReady();
    });
}

void FileListHub::setOperationActive(bool active) {
    operationActive_ = active;
    emit operationActiveChanged();
}

void FileListHub::setDuplicateSearchRunning(const QWidget *window, bool running) {
    const bool before = duplicateSearchRunning();
    if (running)
        duplicateSearches_.insert(window);
    else
        duplicateSearches_.erase(window);
    if (duplicateSearchRunning() != before) emit duplicateSearchRunningChanged();
}

void FileListHub::reattach(FileListWindow *window, EntryRef scanRoot) {
    if (!window || !window->isVisible()) return;
    scanRoot_ = scanRoot;
    windows_.push_back({window, nullptr});
    window->attachToHub(this);
}

bool FileListHub::holdsWindow(const QWidget *window) const {
    return std::ranges::any_of(windows_, [window](const OpenWindow &entry) { return entry.window == window; })
           || std::ranges::find(auxWindows_, window, &QPointer<QWidget>::data) != auxWindows_.end();
}

void FileListHub::closeAll(const QWidget *keep) {
    // Cancel first so every job stops at its next check, then join them all.
    ++indexCancel_;
    for (const OpenWindow &entry : windows_)
        entry.window->cancelJobs();
    for (Job &job : jobs_)
        job.thread.join();
    jobs_.clear();

    const std::vector<OpenWindow> windows = std::exchange(windows_, {});
    for (const OpenWindow &entry : windows) {
        const bool refreshing = keep && entry.window == keep;
        entry.window->detachFromHub(refreshing);
        if (!refreshing) entry.window->close();
    }

    const std::vector<QPointer<QWidget>> auxWindows = std::exchange(auxWindows_, {});
    for (const QPointer<QWidget> &window : auxWindows) {
        if (!window) continue;
        if (window == keep)
            auxWindows_.push_back(window);
        else
            window->close();
    }

    index_.reset();
    indexBuilding_ = false;
    indexFailed_ = false;
    scanRoot_ = kNoEntry;
}

void FileListHub::runJob(const QObject *owner, std::function<void()> work, std::function<void()> done) {
    const uint64_t id = ++nextJobId_;
    Job job;
    job.id = id;
    job.owner = owner;
    // The completion is posted to the GUI thread; finishJob() drops it when the job was joined before.
    job.thread = std::thread([this, id, work = std::move(work), done = std::move(done)]() {
        try {
            work();
        } catch (const std::exception &e) {
            // Out of memory or threads. The job published nothing, which `done` reports as a failure.
            qWarning("File list job failed: %s", e.what());
        }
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
    const auto it =
        std::find_if(windows_.begin(), windows_.end(), [window](const OpenWindow &entry) { return entry.window == window; });
    if (it == windows_.end()) return;
    const QPointer<QWidget> returnTo = it->returnTo;
    windows_.erase(it);

    if (returnTo && returnTo->isVisible()) {
        if (returnTo->isMinimized()) returnTo->setWindowState(returnTo->windowState() & ~Qt::WindowMinimized);
        returnTo->raise();
        returnTo->activateWindow();
    }
}

} // namespace ldirstat
