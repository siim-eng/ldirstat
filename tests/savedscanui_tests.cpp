#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "dedup/duplicatesearch.h"
#include "dedup/duplicateswindow.h"
#include "dialogtesthelpers.h"
#include "dirlistview.h"
#include "filecategorystatsdialog.h"
#include "filelist/filelisthub.h"
#include "fileremoval.h"
#include "fileurlrecorder.h"
#include "jobprogressdialog.h"
#include "mainwindow.h"
#include "modifiedtimehistogramdialog.h"
#include "scaninfo.h"
#include "welcomewidget.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <stop_token>
#include <utility>
#include <vector>

using namespace ldirstat;

namespace {

void waitUntil(auto ready) {
    REQUIRE(QTest::qWaitFor(ready, 5000));
}

QLabel *labelWith(const QWidget &dialog, const QString &text) {
    for (auto *label : dialog.findChildren<QLabel *>())
        if (label->text() == text) return label;
    return nullptr;
}

} // namespace

TEST_CASE("only a live scan is writable, and every new scan gets another generation") {
    ScanInfo info;
    CHECK(info.readOnly());
    const uint64_t first = info.documentGeneration;

    info.replace(ScanInfo::Origin::Saved, {.program = "ncdu", .exportedAt = 5}, "/tmp/scan.json.gz");
    CHECK(info.readOnly());
    CHECK(info.details.program == "ncdu");
    CHECK(info.sourceFile == "/tmp/scan.json.gz");
    CHECK(info.documentGeneration > first);

    const uint64_t second = info.documentGeneration;
    info.replace(ScanInfo::Origin::Live, {.scannedAt = 7});
    CHECK_FALSE(info.readOnly());
    CHECK(info.details.program.empty());
    CHECK(info.details.exportedAt == 0);
    CHECK(info.sourceFile.isEmpty());
    CHECK(info.documentGeneration > second);
}

TEST_CASE("job progress appears after a delay and follows the job from a measured to an unmeasured phase") {
    constexpr uint64_t kTotal = uint64_t{1} << 40; // more than the int range of the bar
    JobProgress phases[] = {
        {.status = "Reading…", .done = kTotal / 4, .total = kTotal},
        {.status = "Sorting…", .details = "Entries: 12 <b>"},
        {.status = "Processing…", .done = 3, .total = 10, .barFormat = "%v / %m"},
    };
    size_t phase = 0;
    QElapsedTimer timer;
    timer.start();
    JobProgressDialog dialog(nullptr, "Open Saved Scan", [&] { return phases[phase]; }, [] {});
    CHECK(dialog.windowTitle() == "Open Saved Scan");
    CHECK(dialog.windowModality() == Qt::ApplicationModal);
    CHECK_FALSE(dialog.isVisible());
    waitUntil([&] { return dialog.isVisible(); });
    CHECK(timer.elapsed() >= 280); // Qt timers can fire slightly early

    const auto *bar = dialog.findChild<QProgressBar *>();
    REQUIRE(bar);
    CHECK(bar->text() == "25%");
    REQUIRE(labelWith(dialog, "Reading…"));
    const auto *details = labelWith(dialog, {});
    REQUIRE(details);
    CHECK_FALSE(details->isVisible());

    phases[0].done = kTotal + 1; // a file can grow while it is read
    waitUntil([&] { return bar->value() == bar->maximum(); });

    ++phase;
    waitUntil([&] { return labelWith(dialog, "Sorting…") != nullptr; });
    CHECK(bar->minimum() == bar->maximum()); // indeterminate
    CHECK(details->isVisible());
    CHECK(details->text() == "Entries: 12 <b>");
    CHECK(details->textFormat() == Qt::PlainText);

    ++phase;
    waitUntil([&] { return bar->text() == "3 / 10"; });
    CHECK_FALSE(details->isVisible());
}

TEST_CASE("job progress above the int range is complete only at the end and shows exact counts") {
    constexpr uint64_t kTotal = (uint64_t{1} << 31) + 1;
    JobProgress progress{.done = kTotal - 1, .total = kTotal};
    SUBCASE("percentage") {
        const JobProgressDialog dialog(nullptr, "Job", [&] { return progress; }, [] {});
        CHECK(dialog.findChild<QProgressBar *>()->text() == "99%");
    }
    SUBCASE("counts") {
        progress.barFormat = "%v / %m";
        const JobProgressDialog dialog(nullptr, "Job", [&] { return progress; }, [] {});
        CHECK(dialog.findChild<QProgressBar *>()->text() == "2147483648 / 2147483649");
    }
    SUBCASE("complete") {
        progress.done = kTotal;
        const JobProgressDialog dialog(nullptr, "Job", [&] { return progress; }, [] {});
        CHECK(dialog.findChild<QProgressBar *>()->text() == "100%");
    }
}

TEST_CASE("job progress requests a stop once and stays open until the job ends") {
    JobProgress progress{.status = "Working…", .total = 10};
    int stops = 0;
    JobProgressDialog dialog(nullptr, "Job", [&] { return progress; }, [&] { ++stops; });
    dialog.show();
    auto *stop = dialog.findChild<QPushButton *>();
    REQUIRE(stop);
    SUBCASE("Stop") {
        stop->click();
    }
    SUBCASE("Escape") {
        QKeyEvent key(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QApplication::sendEvent(&dialog, &key);
    }
    SUBCASE("window close") {
        dialog.close();
    }
    CHECK(stops == 1);
    CHECK_FALSE(stop->isEnabled());
    dialog.close();
    CHECK(stops == 1);
    CHECK(dialog.isVisible());

    // The job can go on for a moment. Its progress is shown, but not its status.
    progress.done = 4;
    waitUntil([&] { return dialog.findChild<QProgressBar *>()->value() == 4; });
    CHECK(labelWith(dialog, "Stopping…"));
    CHECK_FALSE(labelWith(dialog, "Working…"));
}

namespace {

void writeFile(const QString &path, const QByteArray &contents = "data") {
    QFile file(path);
    REQUIRE(file.open(QIODevice::WriteOnly));
    REQUIRE(file.write(contents) == contents.size());
}

void writeScript(const QString &path, const QByteArray &body) {
    writeFile(path, "#!/bin/sh\n" + body + "\n");
    REQUIRE(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
}

struct ScopedEnv {
    const char *name;
    QByteArray previous;
    ScopedEnv(const char *variable, const QByteArray &value)
        : name(variable),
          previous(qgetenv(variable)) {
        qputenv(name, value);
    }
    ~ScopedEnv() { qputenv(name, previous); }
    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;
};

template<class T> int openWindows() {
    int count = 0;
    for (const QWidget *widget : QApplication::topLevelWidgets())
        count += widget->isVisible() && dynamic_cast<const T *>(widget) ? 1 : 0;
    return count;
}

} // namespace

namespace ldirstat {

// A main window that shows a scan of a temporary directory with "dir/inner" and "file".
struct OperationTest {
    using Operation = MainWindow::Operation;
    using OperationTag = MainWindow::OperationTag;
    using Menu = std::map<QString, bool>; // text and enabled state

    QTemporaryDir dir;
    QTemporaryDir tools;
    MainWindow window{nullptr, false};
    FileListHub &hub = *window.fileListHub_;
    EntryRef file;
    EntryRef folder;

    OperationTest() {
        REQUIRE(QDir(dir.path()).mkdir("dir"));
        writeFile(dir.filePath("dir/inner"));
        writeFile(dir.filePath("file"));
        window.show();
        window.scanDirectory(dir.path());
        waitUntil([&] { return !window.operationActive(); });
        REQUIRE(window.scanInfo_.origin == ScanInfo::Origin::Live);
        file = child("file");
        folder = child("dir");
        window.navigateToEntry(file);
    }

    EntryRef child(std::string_view name) const {
        const auto &entries = window.entryStore_;
        for (auto ref = entries[window.currentRoot_].firstChild; ref.valid(); ref = entries[ref].nextSibling)
            if (window.nameStore_.get(entries[ref].name) == name) return ref;
        FAIL("Missing entry");
        return kNoEntry;
    }

    // Pretends that the shown tree was loaded from a file, although its paths exist.
    void makeSaved() {
        hub.closeAll();
        window.scanInfo_.replace(ScanInfo::Origin::Saved, {.program = "ldirstat"}, "/tmp/scan.json.gz");
        window.dirListView_->setRoot(window.entryStore_, window.nameStore_, window.currentRoot_);
        window.navigateToEntry(file);
        window.updateActions();
    }

    std::vector<QAction *> liveActions() const {
        return {window.openEntryAction_,
                window.showInFileManagerAction_,
                window.openEntryTerminalAction_,
                window.copyEntryAction_,
                window.trashEntryAction_,
                window.deleteEntryPermanentlyAction_,
                window.rescanAction_};
    }

    void checkLiveActions(bool enabled) const {
        for (const QAction *action : liveActions()) {
            CAPTURE(action->text().toStdString());
            CHECK(action->isEnabled() == enabled);
        }
    }

    // Calls every handler that opens, copies, reads or changes live files, as if its action were still enabled.
    // Returns the names of those that did something.
    QStringList callLiveHandlers() {
        QStringList effects;
        test::FileUrlRecorder opened;
        const auto openedUrl = [&opened] {
            QTest::qWait(20); // the file manager request can answer later
            return !std::exchange(opened.urls, {}).isEmpty();
        };
        auto *clipboard = QGuiApplication::clipboard();
        const QString marker = tools.filePath("terminal-started");
        writeScript(tools.filePath("terminal"), "touch '" + QFile::encodeName(marker) + "'");
        const ScopedEnv terminal("TERMINAL", QFile::encodeName(tools.filePath("terminal")));
        const int duplicates = openWindows<DuplicatesWindow>();
        const auto operation = window.opGeneration_;

        window.openEntry(file);
        if (openedUrl()) effects << "open";
        window.showEntriesInFileManager({file});
        window.showCurrentSelectionInFileManager();
        if (openedUrl()) effects << "show";
        window.openEntryTerminal(folder);
        if (QTest::qWaitFor([&] { return QFile::exists(marker); }, window.canModifyLiveFiles() ? 5000 : 100))
            effects << "terminal";
        clipboard->setText("sentinel");
        window.copyEntries({file});
        window.copyCurrentEntry();
        if (clipboard->mimeData()->hasUrls()) effects << "copy";
        window.openDuplicates(folder);
        if (openWindows<DuplicatesWindow>() != duplicates) effects << "duplicates";

        // These start an operation, so at most the first can run.
        const EntryType type = window.entryStore_[folder].type;
        window.entryStore_[folder].type = EntryType::MountPoint;
        if (!window.canModifyLiveFiles()) window.startContinueScan(folder);
        window.entryStore_[folder].type = type;
        if (!window.canModifyLiveFiles()) window.onRescan();
        window.trashCurrentEntry();
        window.deleteCurrentEntryPermanently();
        window.beginRemoval(nullptr, kNoEntry, {file}, true, false);
        if (auto *files = test::findOpenFileListWindow()) emit hub.removalRequested(files, {file}, true, false);
        if (window.opGeneration_ != operation) effects << "operation";
        return effects;
    }

    // The context menu runs an event loop until `inspect` returns.
    Menu contextMenu(EntryRef ref, const std::function<void(QMenu &)> &inspect = {}) {
        Menu result;
        bool shown = false;
        QTimer::singleShot(20, &window, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            shown = true;
            for (const QAction *action : menu->actions())
                if (!action->isSeparator()) result[action->text()] = action->isEnabled();
            if (inspect) inspect(*menu);
            menu->close();
        });
        window.showEntryContextMenu(ref, {});
        REQUIRE(shown);
        return result;
    }

    // The menu that a directory list keeps for as long as it shows the directory.
    Menu directoryMenu() const {
        QMenu menu;
        emit window.dirListView_->directoryMenuCreated(&menu, window.currentRoot_);
        Menu result;
        for (const QAction *action : menu.actions())
            if (!action->isSeparator()) result[action->text()] = action->isEnabled();
        return result;
    }

    FileListWindow *findFiles() {
        window.findFiles();
        auto *files = test::findOpenFileListWindow();
        REQUIRE(files);
        test::waitForPublishedResult(files);
        files->findChild<QTableView *>()->selectAll();
        return files;
    }

    QAction *fileListAction(FileListWindow *files, const QString &text) {
        for (auto *action : files->findChildren<QAction *>())
            if (action->text() == text) return action;
        FAIL("Missing action: " << text.toStdString());
        return nullptr;
    }

    QDialog *confirmRemoval() {
        window.beginRemoval(nullptr, kNoEntry, {file}, true, false);
        QDialog *dialog = nullptr;
        waitUntil([&] {
            dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            return dialog && dialog->findChild<QLineEdit *>();
        });
        dialog->findChild<QLineEdit *>()->setText("yes");
        return dialog;
    }

    // The test cases. They are members because MainWindow has only this struct as a friend.
    void liveScanAllowsActions();
    void savedScanRefusesActions();
    void savedScanContextMenus();
    void staleContextMenu();
    void savedScanFindFiles();
    void operationsExcludeEachOther();
    void operationTags();
    void staleScanResult();
    void staleMountResult();
    void failedMount();
    void removalOfReplacedScan();
    void staleRemovalResult();
    void closeDuringMount();
    void scanInfoFollowsScan();
};

} // namespace ldirstat

void OperationTest::liveScanAllowsActions() {
    checkLiveActions(true);
    CHECK(window.copyEntryPathAction_->isEnabled());
    CHECK(window.rescanAction_->isVisible());
    for (const auto &[text, enabled] : contextMenu(file)) {
        CAPTURE(text.toStdString());
        CHECK(enabled);
    }
    CHECK(directoryMenu().at("Find Duplicate Files…"));
    CHECK(callLiveHandlers() == QStringList{"open", "show", "terminal", "copy", "duplicates", "operation"});
}

void OperationTest::savedScanRefusesActions() {
    makeSaved();
    checkLiveActions(false);
    CHECK_FALSE(window.rescanAction_->isVisible());
    window.overviewAction_->trigger();
    CHECK_FALSE(window.rescanAction_->isVisible());
    window.overviewAction_->trigger(); // Back
    CHECK(window.isGraphPageVisible());
    CHECK_FALSE(window.rescanAction_->isVisible());

    window.navigateToEntry(file);
    checkLiveActions(false);
    CHECK(callLiveHandlers().isEmpty());
    CHECK_FALSE(window.operationActive());
    CHECK(QFile::exists(dir.filePath("file")));

    // Browsing stays available.
    CHECK(window.copyEntryPathAction_->isEnabled());
    window.copyEntryPaths({file});
    CHECK(QGuiApplication::clipboard()->text() == dir.filePath("file"));
    window.openCategoryStats(folder);
    CHECK(openWindows<FileCategoryStatsDialog>() == 1);
    window.openModifiedTimeHistogram(folder);
    CHECK(openWindows<ModifiedTimeHistogramDialog>() == 1);
}

void OperationTest::savedScanContextMenus() {
    makeSaved();
    window.entryStore_[folder].type = EntryType::MountPoint;
    const Menu mount = contextMenu(folder);
    CHECK_FALSE(mount.contains("Continue Scanning at Mount Point"));
    window.entryStore_[folder].type = EntryType::Directory;

    const Menu expected{{"Open", false},
                        {"Show in File Manager", false},
                        {"Open Terminal", false},
                        {"Copy", false},
                        {"Copy Path", true},
                        {"Find Files…", true},
                        {"Find Duplicate Files…", false},
                        {"File Category Statistics…", true},
                        {"Modified Time Histogram…", true},
                        {"Move to Trash", false},
                        {"Delete Permanently", false}};
    CHECK(contextMenu(folder) == expected);
    CHECK_FALSE(directoryMenu().at("Find Duplicate Files…"));
    CHECK(directoryMenu().at("Find Files…"));
}

void OperationTest::staleContextMenu() {
    auto *clipboard = QGuiApplication::clipboard();
    const auto copyPath = [](const QMenu &menu) {
        for (QAction *action : menu.actions())
            if (action->text() == "Copy Path") action->trigger();
    };
    clipboard->setText("sentinel");
    contextMenu(file, [&](QMenu &menu) { copyPath(menu); });
    CHECK(clipboard->text() == dir.filePath("file"));
    clipboard->setText("sentinel");
    contextMenu(file, [&](QMenu &menu) {
        window.scanInfo_.replace(ScanInfo::Origin::Live);
        copyPath(menu);
    });
    CHECK(clipboard->text() == "sentinel");
}

void OperationTest::savedScanFindFiles() {
    bool saved = false;
    SUBCASE("live") {}
    SUBCASE("saved") {
        saved = true;
        makeSaved();
    }
    auto *files = findFiles();
    const QStringList live{"Show in File Manager", "Copy", "Move to Trash…", "Delete Permanently…"};
    for (const QString &text : live) {
        CAPTURE(text.toStdString());
        CHECK(fileListAction(files, text)->isEnabled() != saved);
    }
    CHECK(fileListAction(files, "Copy Paths")->isEnabled());
    CHECK(fileListAction(files, "Clear Selection")->isEnabled());

    auto *clipboard = QGuiApplication::clipboard();
    clipboard->setText("sentinel");
    auto *table = files->findChild<QTableView *>();
    files->activateWindow();
    table->setFocus();
    waitUntil([&] { return table->hasFocus(); });
    QTest::keyClick(table, Qt::Key_C, Qt::ControlModifier);
    CHECK(clipboard->mimeData()->hasUrls() != saved);
    if (saved) CHECK(clipboard->text() == "sentinel"); // not the current cell either
    fileListAction(files, "Copy Paths")->trigger();
    CHECK(clipboard->text().contains(dir.filePath("dir/inner")));

    if (!saved) return;
    // The window can also change while an action is still enabled.
    const test::FileUrlRecorder opened;
    clipboard->setText("sentinel");
    for (const QString &text : live) {
        auto *action = fileListAction(files, text);
        action->setEnabled(true);
        action->trigger();
    }
    QTest::qWait(20);
    CHECK(opened.urls.isEmpty());
    CHECK(clipboard->text() == "sentinel");
    CHECK_FALSE(window.operationActive());
    CHECK(QFile::exists(dir.filePath("file")));
}

void OperationTest::operationsExcludeEachOther() {
    WelcomeWidget &welcome = *window.welcomeWidget_;
    auto *files = findFiles();
    // A directory list keeps its menu while operations come and go.
    QMenu menu;
    emit window.dirListView_->directoryMenuCreated(&menu, window.currentRoot_);
    const auto checkMenu = [&menu](bool enabled) {
        emit menu.aboutToShow();
        for (const QAction *action : menu.actions()) {
            if (action->isSeparator()) continue;
            CAPTURE(action->text().toStdString());
            CHECK(action->isEnabled() == enabled);
        }
    };
    checkMenu(true);
    for (const auto operation :
         {Operation::Scan, Operation::ContinueScan, Operation::Mount, Operation::Removal, Operation::Save, Operation::Load}) {
        CAPTURE(static_cast<int>(operation));
        window.beginOperation(operation);
        checkLiveActions(false);
        checkMenu(false);
        CHECK_FALSE(fileListAction(files, "Delete Permanently…")->isEnabled());
        for (const auto *button : welcome.findChildren<QPushButton *>())
            CHECK_FALSE(button->isEnabled());

        const auto generation = window.opGeneration_;
        const auto document = window.scanInfo_.documentGeneration;
        const int lists = openWindows<FileListWindow>();
        CHECK(callLiveHandlers().isEmpty());
        window.scanDirectory(dir.path());
        window.mountAndScan("/dev/null");
        window.openFileList(folder);
        window.openCategoryStats(folder);
        CHECK(window.activeOp_ == operation);
        CHECK(window.opGeneration_ == generation);
        CHECK(window.scanInfo_.documentGeneration == document);
        CHECK(window.scanThread_ == nullptr);
        CHECK(window.mountProcess_ == nullptr);
        CHECK(window.removal_ == nullptr);
        CHECK(openWindows<FileListWindow>() == lists);
        CHECK(openWindows<FileCategoryStatsDialog>() == 0);

        window.endOperation();
        checkLiveActions(true);
        checkMenu(true);
        CHECK(fileListAction(files, "Delete Permanently…")->isEnabled());
        for (const auto *button : welcome.findChildren<QPushButton *>())
            CHECK(button->isEnabled());
    }
    window.scanInfo_.replace(ScanInfo::Origin::Live);
    checkMenu(false); // it belongs to the previous scan
}

void OperationTest::operationTags() {
    window.beginOperation(Operation::Load);
    const OperationTag first = window.operationTag();
    CHECK(window.isCurrent(first));
    window.endOperation();
    CHECK_FALSE(window.isCurrent(first));
    window.beginOperation(Operation::Load);
    CHECK_FALSE(window.isCurrent(first));
    const OperationTag second = window.operationTag();
    CHECK(window.isCurrent(second));
    window.scanInfo_.replace(ScanInfo::Origin::Live);
    CHECK_FALSE(window.isCurrent(second));
    window.endOperation();
}

void OperationTest::staleScanResult() {
    const OperationTag previous = window.operationTag(); // of the scan in the fixture
    window.onScanFinished(previous, folder, {});
    CHECK(window.currentRoot_ != folder);

    window.scanDirectory(dir.path());
    const OperationTag running = window.operationTag();
    window.onScanFinished(previous, folder, {});
    window.onScanFinished({running.operation, previous.document}, folder, {});
    window.onScanFinished({previous.operation, running.document}, folder, {});
    CHECK(window.activeOp_ == Operation::Scan);
    CHECK(window.scanThread_ != nullptr);
    CHECK_FALSE(window.currentRoot_.valid());
    waitUntil([&] { return !window.operationActive(); });
    CHECK(window.currentRoot_.valid());
    CHECK(window.mountInfos_.size() == 1);
    CHECK(window.rescanAction_->isEnabled());
}

void OperationTest::staleMountResult() {
    writeScript(tools.filePath("udisksctl"), "exit 0");
    const ScopedEnv path("PATH", QFile::encodeName(tools.path()) + ':' + qgetenv("PATH"));
    const EntryRef root = window.currentRoot_;
    window.mountAndScan("/dev/no-such-device");
    REQUIRE(window.activeOp_ == Operation::Mount);
    REQUIRE(window.mountProcess_);
    window.scanInfo_.replace(ScanInfo::Origin::Live);
    waitUntil([&] { return window.mountProcess_->state() == QProcess::NotRunning; });
    QTest::qWait(20);
    CHECK(window.activeOp_ == Operation::Mount);
    CHECK(window.scanThread_ == nullptr);
    CHECK(window.currentRoot_ == root);
    CHECK_FALSE(QApplication::activeModalWidget()); // no message about the device
    window.setMountInProgress(false);
}

void OperationTest::failedMount() {
    writeScript(tools.filePath("udisksctl"), "echo 'no such device' >&2; exit 1");
    const ScopedEnv path("PATH", QFile::encodeName(tools.path()) + ':' + qgetenv("PATH"));
    bool reported = false;
    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, &window, [&] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box) return;
        reported = box->text() == "no such device" && !window.operationActive();
        box->close();
    });
    timer.start(10);
    window.mountAndScan("/dev/no-such-device");
    waitUntil([&] { return reported; });
    CHECK(window.mountProcess_ == nullptr);
    CHECK_FALSE(hub.operationActive());
}

void OperationTest::removalOfReplacedScan() {
    auto *dialog = confirmRemoval();
    CHECK(window.activeOp_ == Operation::Removal);
    SUBCASE("by another live scan") {
        window.scanInfo_.replace(ScanInfo::Origin::Live);
    }
    SUBCASE("by a saved scan") {
        window.scanInfo_.replace(ScanInfo::Origin::Saved);
    }
    dialog->accept();
    waitUntil([&] { return !window.operationActive(); });
    CHECK(QFile::exists(dir.filePath("file")));
    CHECK_FALSE(window.scanInfo_.details.modifiedAfterScan);
    auto *box = window.findChild<QMessageBox *>();
    REQUIRE(box);
    CHECK(box->text().contains("Nothing was removed"));
}

void OperationTest::staleRemovalResult() {
    window.beginRemoval(nullptr, kNoEntry, {file}, true, false);
    const QPointer<JobProgressDialog> progress = [&]() -> JobProgressDialog * {
        for (auto *dialog : window.findChildren<QDialog *>())
            if (auto *job = dynamic_cast<JobProgressDialog *>(dialog)) return job;
        return nullptr;
    }();
    REQUIRE(progress);
    // The worker reads the scan info. Its result stays queued until events are processed.
    REQUIRE(window.removalWorker_.joinable());
    window.removalWorker_.join();
    window.scanInfo_.replace(ScanInfo::Origin::Live);
    waitUntil([&] { return progress.isNull(); });
    CHECK_FALSE(QApplication::activeModalWidget()); // no confirmation either
    CHECK(QFile::exists(dir.filePath("file")));
}

void OperationTest::closeDuringMount() {
    writeScript(tools.filePath("udisksctl"), "exec sleep 30");
    const ScopedEnv path("PATH", QFile::encodeName(tools.path()) + ':' + qgetenv("PATH"));
    auto closing = std::make_unique<MainWindow>(nullptr, false);
    closing->show();
    closing->mountAndScan("/dev/no-such-device");
    REQUIRE(closing->mountProcess_->waitForStarted(5000));
    REQUIRE(QApplication::overrideCursor());

    bool reported = false;
    QTimer timer; // a message box would block the destructor
    QObject::connect(&timer, &QTimer::timeout, &timer, [&] {
        if (auto *box = QApplication::activeModalWidget()) {
            reported = true;
            box->close();
        }
    });
    timer.start(10);
    closing.reset();
    CHECK_FALSE(reported);
    CHECK_FALSE(QApplication::overrideCursor());
    while (QApplication::overrideCursor())
        QApplication::restoreOverrideCursor();
}

void OperationTest::scanInfoFollowsScan() {
    const uint64_t first = window.scanInfo_.documentGeneration;
    CHECK(window.scanInfo_.details.scannedAt == window.scanner_.startedAt());
    CHECK(window.scanInfo_.details.scannedAt > 0);
    CHECK_FALSE(window.scanInfo_.details.modifiedAfterScan);
    SUBCASE("a removal modifies it") {
        confirmRemoval()->accept();
        waitUntil([&] { return !window.operationActive(); });
        CHECK_FALSE(QFile::exists(dir.filePath("file")));
        CHECK(window.scanInfo_.details.modifiedAfterScan);
        CHECK(window.scanInfo_.documentGeneration == first);
    }
    SUBCASE("only a finished continuation modifies it") {
        for (const bool stop : {true, false}) {
            window.entryStore_[folder].type = EntryType::MountPoint;
            window.startContinueScan(folder);
            REQUIRE(window.activeOp_ == Operation::ContinueScan);
            REQUIRE(window.scanThread_->wait(5000));
            if (stop) window.onStopScan();
            waitUntil([&] { return !window.operationActive(); });
            CHECK(window.scanInfo_.details.modifiedAfterScan != stop);
            CHECK(window.scanInfo_.documentGeneration == first);
        }
    }
    SUBCASE("a stopped scan leaves none") {
        window.scanDirectory(dir.path());
        CHECK(window.scanInfo_.origin == ScanInfo::Origin::None);
        REQUIRE(window.scanThread_->wait(5000));
        window.onStopScan();
        waitUntil([&] { return !window.operationActive(); });
        CHECK(window.scanInfo_.origin == ScanInfo::Origin::None);
        CHECK(window.scanInfo_.documentGeneration > first);
        CHECK_FALSE(window.canModifyLiveFiles());
    }
}

TEST_CASE("a live scan allows every action on its files") {
    OperationTest().liveScanAllowsActions();
}

TEST_CASE("a saved scan refuses every action on live files in the main window") {
    OperationTest().savedScanRefusesActions();
}

TEST_CASE("the context menus of a saved scan offer only browsing and Copy Path") {
    OperationTest().savedScanContextMenus();
}

TEST_CASE("an open context menu does nothing after its scan was replaced") {
    OperationTest().staleContextMenu();
}

TEST_CASE("Find Files in a saved scan searches and copies paths only") {
    OperationTest().savedScanFindFiles();
}

TEST_CASE("every operation holds the slot against all others") {
    OperationTest().operationsExcludeEachOther();
}

TEST_CASE("a callback is current only during its own operation on its own scan") {
    OperationTest().operationTags();
}

TEST_CASE("a stale scan result is dropped and the running scan still finishes") {
    OperationTest().staleScanResult();
}

TEST_CASE("a stale mount result does not start a scan") {
    OperationTest().staleMountResult();
}

TEST_CASE("a failed mount releases the slot before it reports the error") {
    OperationTest().failedMount();
}

TEST_CASE("removal is refused if the scan is replaced while it is being confirmed") {
    OperationTest().removalOfReplacedScan();
}

TEST_CASE("a stale removal result still takes down its progress dialog") {
    OperationTest().staleRemovalResult();
}

TEST_CASE("closing the window during a mount reports nothing and restores the cursor") {
    OperationTest().closeDuringMount();
}

TEST_CASE("the scan info follows the shown scan and its changes") {
    OperationTest().scanInfoFollowsScan();
}

TEST_CASE("a removal batch runs only for the live scan that it was prepared for") {
    const QTemporaryDir dir;
    writeFile(dir.filePath("file"));
    test::DialogTestTree tree(dir.path().toStdString());
    const EntryRef file = tree.file(tree.root, "file", 4);
    RemovalBatch batch{tree.entries, tree.names, tree.scan, tree.root, kNoEntry, true, false, {file}};
    bool refused = true;
    SUBCASE("unchanged") {
        batch.prepare({});
        refused = false;
    }
    SUBCASE("not prepared") {}
    SUBCASE("not prepared, and a scan info without a generation") {
        tree.scan.documentGeneration = 0;
    }
    SUBCASE("a stopped preparation") {
        std::stop_source stop;
        stop.request_stop();
        batch.prepare(stop.get_token());
    }
    SUBCASE("a preparation that was stopped after its last target") {
        batch.targets.clear();
        std::stop_source stop;
        stop.request_stop();
        batch.prepare(stop.get_token());
        batch.targets = {file};
    }
    SUBCASE("a failed preparation") {
        batch.targets.push_back(tree.root); // never removable
        batch.prepare({});
        CHECK(batch.error == "The selection is outside the current folder.");
        batch.targets = {file};
    }
    SUBCASE("another live scan") {
        batch.prepare({});
        tree.scan.replace(ScanInfo::Origin::Live);
    }
    SUBCASE("a saved scan") {
        batch.prepare({});
        tree.scan.replace(ScanInfo::Origin::Saved);
    }
    SUBCASE("a saved scan from the start") {
        tree.scan.replace(ScanInfo::Origin::Saved);
        batch.prepare({});
        CHECK_FALSE(batch.error.isEmpty());
        CHECK(batch.prompt.isEmpty());
    }
    batch.run({}, {});
    CHECK(QFile::exists(dir.filePath("file")) == refused);
    CHECK(batch.removed.empty() == refused);
    CHECK(batch.error.isEmpty() != refused);
    CHECK(batch.report().contains("0 completed") == refused);
}

TEST_CASE("a duplicate search reads no files of a saved scan") {
    test::DialogTestTree tree("/tree");
    DuplicateSearch search(tree.entries, tree.names, tree.scan);
    tree.scan.replace(ScanInfo::Origin::Saved);
    search.start({.root = tree.root, .minSize = 1, .verifyBytes = false, .devices = {}});
    CHECK_FALSE(search.running());
    tree.scan.replace(ScanInfo::Origin::Live);
    search.start({.root = tree.root, .minSize = 1, .verifyBytes = false, .devices = {}});
    CHECK(search.running());

    // The window refuses it too, instead of showing progress that never ends.
    tree.scan.replace(ScanInfo::Origin::Saved);
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    const DuplicatesWindow window(hub, tree.root, {});
    for (auto *button : window.findChildren<QPushButton *>()) {
        if (button->text() != "Start") continue;
        CHECK_FALSE(button->isEnabled());
        button->setEnabled(true);
        button->click();
        CHECK(button->text() == "Start");
    }
    CHECK_FALSE(window.findChild<DuplicateSearch *>()->running());
}

int main(int argc, char **argv) {
    const QTemporaryDir config;
    if (!config.isValid()) return 1;
    qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + config.filePath("no-bus").toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");
    // The input method plugin of the desktop can leak memory, which fails the test in a sanitizer build.
    qunsetenv("QT_IM_MODULES");
    qunsetenv("QT_IM_MODULE");
    QLocale::setDefault(QLocale::c()); // the progress bar formats its numbers
    QApplication app(argc, argv);
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
