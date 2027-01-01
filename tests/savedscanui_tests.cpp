#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "appsettings.h"
#include "dedup/duplicatesearch.h"
#include "dedup/duplicateswindow.h"
#include "dialogtesthelpers.h"
#include "dirlistview.h"
#include "entrytooltip.h"
#include "filecategorystatsdialog.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistmodel.h"
#include "filelist/modifiedrangedialog.h"
#include "fileremoval.h"
#include "fileurlrecorder.h"
#include "jobprogressdialog.h"
#include "mainwindow.h"
#include "modifiedtimehistogramdialog.h"
#include "mountinfo_p.h"
#include "mountspacebar.h"
#include "recentdirectories.h"
#include "savedscan/savedscan.h"
#include "scanfile.h"
#include "scaninfo.h"
#include "startuppath.h"
#include "welcomewidget.h"
#include "zfspools.h"

#include <QAccessible>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFontMetrics>
#include <QHeaderView>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPalette>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument>
#include <QTextEdit>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QToolTip>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <semaphore>
#include <sstream>
#include <stop_token>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace ldirstat;

namespace {

// Run before a system call of the same name and return 0, or an errno value to make the call fail.
struct SystemCallHooks {
    std::function<int()> fchmod, fsync, rename, renameat2;
};
SystemCallHooks hooks;

template<class... Args> int hooked(const std::function<int()> &hook, long number, Args... args) {
    if (const int error = hook ? hook() : 0; error != 0) {
        errno = error;
        return -1;
    }
    return static_cast<int>(::syscall(number, args...));
}

struct ScopedHooks {
    explicit ScopedHooks(SystemCallHooks next) { hooks = std::move(next); }
    ~ScopedHooks() { hooks = {}; }
    ScopedHooks(const ScopedHooks &) = delete;
    ScopedHooks &operator=(const ScopedHooks &) = delete;
};

} // namespace

// These replace the functions of the C library in this program.
extern "C" {
int fchmod(int fd, mode_t mode) noexcept {
    return hooked(hooks.fchmod, SYS_fchmod, fd, mode);
}
int fsync(int fd) {
    return hooked(hooks.fsync, SYS_fsync, fd);
}
int rename(const char *from, const char *to) noexcept {
    return hooked(hooks.rename, SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, 0U);
}
int renameat2(int fromDir, const char *from, int toDir, const char *to, unsigned flags) noexcept {
    return hooked(hooks.renameat2, SYS_renameat2, fromDir, from, toDir, to, flags);
}
}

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

TEST_CASE("job progress shows that the job finishes, also if the stop came too late") {
    JobProgress progress{.status = "Working…"};
    int stops = 0;
    JobProgressDialog dialog(nullptr, "Job", [&] { return progress; }, [&] { ++stops; });
    dialog.show();
    auto *stop = dialog.findChild<QPushButton *>();
    REQUIRE(stop);
    progress = {.status = "Finishing…", .canStop = false};
    SUBCASE("without a stop") {
        waitUntil([&] { return !stop->isEnabled(); });
        dialog.close();
        CHECK(stops == 0);
    }
    SUBCASE("before the dialog noticed it") {
        stop->click();
        CHECK(stops == 1);
        CHECK_FALSE(stop->isEnabled());
    }
    CHECK(dialog.isVisible());
    CHECK(labelWith(dialog, "Finishing…"));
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

bool histogramMentions(const QString &text) {
    for (const QWidget *widget : QApplication::topLevelWidgets()) {
        if (!widget->isVisible() || !qobject_cast<const ModifiedTimeHistogramDialog *>(widget)) continue;
        for (const auto *label : widget->findChildren<QLabel *>())
            if (label->text().contains(text)) return true;
    }
    return false;
}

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
        window.updateScanOrigin();
    }

    std::vector<QAction *> liveActions() const {
        return {window.openEntryAction_,
                window.showInFileManagerAction_,
                window.openEntryTerminalAction_,
                window.copyEntryAction_,
                window.trashEntryAction_,
                window.deleteEntryPermanentlyAction_,
                window.rescanAction_,
                window.saveScanAction_};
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
        if (!window.canModifyLiveFiles()) window.onSaveScan();
        if (!window.canModifyLiveFiles()) window.saveScanTo({.path = tools.filePath("refused.json.gz")});
        window.trashCurrentEntry();
        window.deleteCurrentEntryPermanently();
        window.beginRemoval(nullptr, kNoEntry, {file}, true, false);
        if (auto *files = test::findOpenFileListWindow()) emit hub.removalRequested(files, {file}, true, false);
        if (window.opGeneration_ != operation) effects << "operation";
        if (QFile::exists(tools.filePath("refused.json.gz"))) effects << "save";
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

    // Makes a save long enough to interrupt it.
    void addManyFiles() {
        auto &entries = window.entryStore_;
        auto entryCursor = entries.allocateAppendCursor();
        auto nameCursor = window.nameStore_.allocateAppendCursor();
        const NameRef name = window.nameStore_.add(nameCursor, "another file with a long name");
        for (int i = 0; i < 400'000; ++i) {
            const EntryRef ref = entries.add(entryCursor);
            if (!ref.valid()) FAIL("Out of memory");
            DirEntry &entry = entries[ref];
            entry.type = EntryType::File;
            entry.name = name;
            entry.parent = folder;
            entry.hardLinks = 1;
            entry.nextSibling = entries[folder].firstChild;
            entries[folder].firstChild = ref;
            ++entries[folder].childCount;
        }
    }

    // Answers the dialogs of a save, one after another, until none is left to answer.
    // Returns the text of every message box, and the names that the file dialogs suggested.
    QStringList save(std::vector<std::function<void(QWidget &)>> answers) {
        return answerDialogs(*window.saveScanAction_, std::move(answers));
    }

    QStringList answerDialogs(QAction &action, std::vector<std::function<void(QWidget &)>> answers) {
        QStringList texts;
        size_t next = 0;
        QPointer<QWidget> last;
        QTimer timer;
        QObject::connect(&timer, &QTimer::timeout, &window, [&] {
            QWidget *dialog = QApplication::activeModalWidget();
            if (!dialog || dialog == last || next == answers.size()) return;
            last = dialog;
            if (const auto *box = qobject_cast<QMessageBox *>(dialog)) texts << box->text();
            if (const auto *files = qobject_cast<QFileDialog *>(dialog)) texts << files->selectedFiles().value(0);
            answers[next++](*dialog);
        });
        timer.start(10);
        action.trigger();
        CHECK(next == answers.size());
        return texts;
    }

    JobProgressDialog *jobProgress() const {
        for (auto *dialog : window.findChildren<QDialog *>())
            if (auto *job = dynamic_cast<JobProgressDialog *>(dialog)) return job;
        return nullptr;
    }

    void finishOperation() {
        waitUntil([&] { return !window.operationActive(); });
    }

    // Also closes the message box that the operation ends with, and returns its title.
    QString finishWithMessage() {
        QString title;
        QTimer timer;
        QObject::connect(&timer, &QTimer::timeout, &window, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box) return;
            title = box->windowTitle();
            box->close();
        });
        timer.start(10);
        waitUntil([&] { return !window.operationActive() && !title.isEmpty(); });
        return title;
    }

    // Saves the shown scan and returns the path of the file.
    QString savedFile() {
        const QString path = tools.filePath("scan.json.gz");
        window.saveScanTo({.path = path});
        finishOperation();
        REQUIRE(QFile::exists(path));
        return path;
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
    void fileSystemsBelowTheirDrive();
    void encryptedLogicalVolume();
    void failedMount();
    void mountStartsOneScan();
    void failedMountReturnsToEntry();
    void endedScanReturnsToEntry();
    void entryMissingDuringScan();
    void scanAfterMountReturnsToEntry();
    void rescanForgetsEarlierEntry();
    void failedOpenReturnsToWelcome();
    void removalOfReplacedScan();
    void staleRemovalResult();
    void closeDuringMount();
    void scanInfoFollowsScan();
    void actionsMenu();
    void saveReplacesFile();
    void saveDialogs();
    void saveOfIncompleteScan();
    void saveAfterScanChanged();
    void failedSave();
    void stoppedSave();
    void stopWhileSaveEnds();
    void closeDuringSave();
    void openedScanReplacesLiveScan();
    void openedForeignScan();
    void openFromEmptyWindow();
    void failedOpen();
    void stoppedOpen();
    void staleOpenResult();
    void openExcludesOtherOperations();
    void openIsRefusedDuringOtherOperations();
    void openDialog();
    void openClosesMenus();
    void closeDuringOpen();
    void startupPaths();
    void openWaitsForDuplicateSearches();
    void importedPathsArePlainText();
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
        window.onOpenSavedScan();
        window.openSavedScan("/dev/null");
        CHECK_FALSE(window.openScanAction_->isEnabled());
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
            CHECK(button->isEnabled() == (!button->menu() || !button->menu()->isEmpty()));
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

namespace {

void press(QWidget &box, const QString &text) {
    for (auto *button : box.findChildren<QPushButton *>()) {
        if (button->text().remove('&') != text) continue;
        button->click();
        return;
    }
    FAIL("Missing button: " << text.toStdString());
}

std::function<void(QWidget &)> pressing(const QString &text) {
    return [text](QWidget &box) {
        press(box, text);
    };
}

std::function<void(QWidget &)> choosing(const QString &path) {
    return [path](QWidget &dialog) {
        auto *files = qobject_cast<QFileDialog *>(&dialog);
        REQUIRE(files);
        files->findChild<QLineEdit *>("fileNameEdit")->setText(path);
        QMetaObject::invokeMethod(files, "accept");
    };
}

unsigned fileMode(const QString &path) {
    struct stat st{};
    REQUIRE(::stat(QFile::encodeName(path).constData(), &st) == 0);
    return st.st_mode & 07777;
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    REQUIRE(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

QStringList filesIn(const QTemporaryDir &dir) {
    return QDir(dir.path()).entryList(QDir::Files | QDir::Hidden | QDir::System);
}

SavedScanError load(const QString &path, LoadedScan &scan) {
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    LoadProgress progress;
    const SavedScanError error = loadScan(fd, scan, 1, {}, progress);
    ::close(fd);
    return error;
}

} // namespace

void OperationTest::actionsMenu() {
    const auto *button = qobject_cast<QToolButton *>(window.toolbar_->widgetForAction(window.actionsMenuAction_));
    REQUIRE(button);
    CHECK(button->text() == "Actions");
    CHECK(button->menu()->actions() == QList<QAction *>{window.rescanAction_, window.saveScanAction_, window.openScanAction_});
    const auto checkVisible = [&](bool visible) {
        for (const QAction *action :
             {window.actionsMenuAction_, window.rescanAction_, window.saveScanAction_, window.openScanAction_})
            CHECK(action->isVisible() == visible);
    };
    checkVisible(true);
    window.overviewAction_->trigger();
    checkVisible(false);
    window.overviewAction_->trigger();
    checkVisible(true);

    window.activateWindow();
    waitUntil([&] { return window.isActiveWindow(); });
    bool asked = false;
    QTimer::singleShot(100, &window, [&] {
        auto *files = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
        asked = files != nullptr;
        if (files) files->reject();
    });
    QTest::keyClick(&window, Qt::Key_S, Qt::ControlModifier);
    CHECK(asked);
    window.activateWindow();
    waitUntil([&] { return window.isActiveWindow(); }); // again after the dialog
    QTest::keyClick(&window, Qt::Key_F5);
    CHECK(window.activeOp_ == Operation::Scan);
    waitUntil([&] { return !window.operationActive(); });

    file = child("file");
    makeSaved();
    CHECK(window.actionsMenuAction_->isVisible());
    CHECK(window.openScanAction_->isVisible());
    CHECK(window.openScanAction_->isEnabled());
    CHECK_FALSE(window.rescanAction_->isVisible());
    CHECK_FALSE(window.saveScanAction_->isVisible());
}

void OperationTest::saveReplacesFile() {
    const QString path = tools.filePath("scan.json.gz");
    SUBCASE("a new file") {}
    bool replace = false;
    SUBCASE("a file that others can read") {
        replace = true;
        writeFile(path);
        REQUIRE(::chmod(QFile::encodeName(path).constData(), 0644) == 0);
    }
    window.scanInfo_.details.modifiedAfterScan = true;
    window.saveScanTo({.path = path, .replace = replace});
    CHECK(window.activeOp_ == Operation::Save);
    CHECK_FALSE(window.saveScanAction_->isEnabled());
    waitUntil([&] { return !window.operationActive(); });
    CHECK(window.saveScanAction_->isEnabled());
    CHECK_FALSE(window.findChild<QMessageBox *>());
    CHECK(fileMode(path) == 0600);
    CHECK(filesIn(tools) == QStringList{"scan.json.gz"});

    LoadedScan scan;
    REQUIRE(load(path, scan).kind == SavedScanError::Kind::None);
    CHECK(scan.names.get(scan.entries[scan.root].name) == dir.path().toStdString());
    CHECK(scan.entries[scan.root].fileCount == 2);
    CHECK(scan.info.program == "ldirstat");
    CHECK(scan.info.version == QApplication::applicationVersion().toStdString());
    CHECK(scan.info.scannedAt == window.scanInfo_.details.scannedAt);
    CHECK(scan.info.exportedAt >= scan.info.scannedAt);
    CHECK(scan.info.modifiedAfterScan);
}

void OperationTest::saveDialogs() {
    const QString path = tools.filePath("my.scan");
    const QString saved = path + ".json.gz";
    SUBCASE("cancelled at the file dialog") {
        const QStringList texts = save({[](QWidget &files) { qobject_cast<QFileDialog *>(&files)->reject(); }});
        CHECK(texts.value(0) == QDir::home().filePath(suggestedScanFileName(dir.path(), window.scanInfo_.details.scannedAt)));
    }
    SUBCASE("the suffix is added") {
        save({choosing(path)});
        CHECK(window.activeOp_ == Operation::Save);
        waitUntil([&] { return !window.operationActive(); });
        CHECK(filesIn(tools) == QStringList{"my.scan.json.gz"});
        return;
    }
    SUBCASE("a file with the completed name is replaced only after a confirmation") {
        writeFile(saved);
        const QString other = tools.filePath("other");
        const QStringList texts = save({choosing(path), pressing("No"), choosing(other)});
        CHECK(texts.value(1).contains(saved));
        CHECK(texts.value(2) == saved); // the dialog opens again with the same name
        waitUntil([&] { return !window.operationActive(); });
        CHECK(readFile(saved) == "data");
        CHECK(QFile::exists(other + ".json.gz"));

        save({choosing(path), pressing("Yes")});
        waitUntil([&] { return !window.operationActive(); });
        CHECK(readFile(saved) != "data");
        return;
    }
    SUBCASE("a link without a file counts as an existing file") {
        REQUIRE(QFile::link(tools.filePath("missing"), saved));
        CHECK(save({choosing(path), pressing("No"), [](QWidget &files) { qobject_cast<QFileDialog *>(&files)->reject(); }})
                  .value(1)
                  .contains("already exists"));
        REQUIRE(QFile::remove(saved));
    }
    CHECK_FALSE(window.operationActive());
    CHECK(filesIn(tools).isEmpty());
}

void OperationTest::saveOfIncompleteScan() {
    REQUIRE(QFile::setPermissions(dir.filePath("dir"), {}));
    window.scanDirectory(dir.path());
    waitUntil([&] { return !window.operationActive(); });
    QFile::setPermissions(dir.filePath("dir"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    if (::geteuid() == 0) return; // root can read it
    CHECK(save({pressing("Cancel")}).value(0).contains("This scan is incomplete."));
    CHECK_FALSE(window.operationActive());
    save({pressing("Save Anyway…"), choosing(tools.filePath("scan"))});
    waitUntil([&] { return !window.operationActive(); });
    CHECK(filesIn(tools) == QStringList{"scan.json.gz"});
}

void OperationTest::saveAfterScanChanged() {
    const auto operation = window.opGeneration_;
    const auto chooseFile = choosing(tools.filePath("scan"));
    SUBCASE("another scan") {
        save({[&](QWidget &files) {
            window.scanInfo_.replace(ScanInfo::Origin::Live);
            chooseFile(files);
        }});
        CHECK(window.opGeneration_ == operation);
    }
    SUBCASE("another operation") {
        save({[&](QWidget &files) {
            window.beginOperation(Operation::Load);
            chooseFile(files);
        }});
        CHECK(window.activeOp_ == Operation::Load);
        CHECK(window.opGeneration_ == operation + 1);
        window.endOperation();
    }
    CHECK(filesIn(tools).isEmpty());
}

void OperationTest::failedSave() {
    QString path = tools.filePath("scan.json.gz");
    QString reason;
    writeFile(path);
    // The limit of the file size makes a write fail after the first bytes.
    rlimit previous{};
    REQUIRE(::getrlimit(RLIMIT_FSIZE, &previous) == 0);
    const auto previousHandler = std::signal(SIGXFSZ, SIG_IGN);
    SUBCASE("write error") {
        const rlimit limited{.rlim_cur = 64, .rlim_max = previous.rlim_max};
        REQUIRE(::setrlimit(RLIMIT_FSIZE, &limited) == 0);
        reason = "File too large";
    }
    SUBCASE("missing directory") {
        path = tools.filePath("missing/scan.json.gz");
        reason = "No such file or directory";
    }
    window.saveScanTo({.path = path, .replace = true});
    const bool finished = QTest::qWaitFor([&] { return !window.operationActive(); }, 5000);
    ::setrlimit(RLIMIT_FSIZE, &previous);
    std::signal(SIGXFSZ, previousHandler);
    REQUIRE(finished);

    const auto *box = window.findChild<QMessageBox *>();
    REQUIRE(box);
    CHECK(box->text() == "Could not save the scan to “" + path + "”. " + reason);
    CHECK(window.saveScanAction_->isEnabled());
    CHECK(filesIn(tools) == QStringList{"scan.json.gz"});
    CHECK(readFile(tools.filePath("scan.json.gz")) == "data");
}

void OperationTest::stoppedSave() {
    addManyFiles();
    const QString path = tools.filePath("scan.json.gz");
    writeFile(path);
    window.saveScanTo({.path = path, .replace = true});
    JobProgressDialog *progress = jobProgress();
    REQUIRE(progress);
    CHECK(progress->findChild<QProgressBar *>()->maximum() == 0); // indeterminate
    CHECK(labelWith(*progress, "Saving scan…"));
    press(*progress, "Stop");
    waitUntil([&] { return !window.operationActive(); });
    CHECK_FALSE(window.findChild<QMessageBox *>());
    CHECK(window.saveScanAction_->isEnabled());
    CHECK(filesIn(tools) == QStringList{"scan.json.gz"});
    CHECK(readFile(path) == "data");
}

void OperationTest::stopWhileSaveEnds() {
    const QString path = tools.filePath("scan.json.gz");
    writeFile(path);
    std::binary_semaphore reached{0}, pressed{0};
    const auto pause = [&] {
        reached.release();
        pressed.acquire();
        return 0;
    };
    bool saved = false;
    SystemCallHooks pauses;
    SUBCASE("before the file is replaced") {
        pauses.fsync = pause;
    }
    SUBCASE("too late") {
        saved = true;
        pauses.rename = pause;
    }
    const ScopedHooks scoped(pauses);
    window.saveScanTo({.path = path, .replace = true});
    const bool paused = reached.try_acquire_for(std::chrono::seconds(5));
    auto *progress = jobProgress();
    if (progress) {
        press(*progress, "Stop");
        CHECK(labelWith(*progress, saved ? "Finishing…" : "Stopping…"));
    }
    pressed.release();
    waitUntil([&] { return !window.operationActive(); });
    CHECK(paused);
    CHECK(progress);
    CHECK_FALSE(window.findChild<QMessageBox *>());
    CHECK(filesIn(tools) == QStringList{"scan.json.gz"});
    CHECK((readFile(path) != "data") == saved);
}

void OperationTest::closeDuringSave() {
    const QString path = tools.filePath("scan.json.gz");
    writeFile(path);
    {
        OperationTest closing;
        closing.addManyFiles();
        closing.window.saveScanTo({.path = path, .replace = true});
        CHECK(closing.window.activeOp_ == Operation::Save);
    }
    CHECK(filesIn(tools) == QStringList{"scan.json.gz"});
    CHECK(readFile(path) == "data");
}

void OperationTest::openedScanReplacesLiveScan() {
    const QString path = savedFile();
    AppSettings settings;
    clearRecentDirectories(settings);
    findFiles();
    window.openCategoryStats(folder);
    CHECK(window.windowTitle() == "LDirStat");
    CHECK(window.mountSpaceBar_->isVisible());
    CHECK_FALSE(window.savedScanBanner_->isVisible());
    const auto document = window.scanInfo_.documentGeneration;
    const int64_t scannedAt = window.scanInfo_.details.scannedAt;
    const uint64_t total = window.entryStore_[window.currentRoot_].allocatedSize;
    bool fromOverview = false;
    SUBCASE("from the analysis page") {}
    SUBCASE("from the welcome screen") {
        fromOverview = true;
        window.overviewAction_->trigger();
    }
    CAPTURE(fromOverview);

    window.openSavedScan(path);
    CHECK(window.activeOp_ == Operation::Load);
    finishOperation();
    CHECK_FALSE(window.findChild<QMessageBox *>());
    CHECK(openWindows<FileListWindow>() == 0);
    CHECK(openWindows<FileCategoryStatsDialog>() == 0);
    CHECK(window.scanInfo_.origin == ScanInfo::Origin::Saved);
    CHECK(window.scanInfo_.documentGeneration > document);
    CHECK(window.scanInfo_.sourceFile == path);
    CHECK(window.scanInfo_.details.scannedAt == scannedAt);
    REQUIRE(window.currentRoot_.valid());
    CHECK(window.entryStore_[window.currentRoot_].allocatedSize == total);
    CHECK(window.pathForEntry(window.currentRoot_) == dir.path());
    CHECK(window.isGraphPageVisible());
    CHECK(window.toolbar_->isVisible());
    CHECK(window.overviewAction_->text() == "Overview");
    CHECK(window.mountInfos_.empty());

    CHECK(window.windowTitle() == "scan.json.gz (saved scan) — LDirStat");
    CHECK_FALSE(window.mountSpaceBar_->isVisible());
    CHECK(window.savedScanBanner_->isVisible());
    CHECK(window.savedScanBanner_->text() == savedScanSummary(window.scanInfo_));
    CHECK(window.savedScanBanner_->toolTip().contains(path));
    CHECK(recentDirectories(settings).isEmpty());

    window.overviewAction_->trigger();
    CHECK_FALSE(window.savedScanBanner_->isVisible());
    window.overviewAction_->trigger(); // Back
    CHECK(window.savedScanBanner_->isVisible());
    CHECK_FALSE(window.mountSpaceBar_->isVisible());
    CHECK_FALSE(window.rescanAction_->isVisible());

    file = child("file");
    folder = child("dir");
    window.navigateToEntry(file);
    checkLiveActions(false);
    CHECK(callLiveHandlers().isEmpty());
    const QString tip = entryTooltip(window.entryStore_, window.nameStore_, file);
    CHECK(tip.contains("Permissions: "));
    CHECK_FALSE(tip.contains("Owner"));
    auto *files = findFiles();
    CHECK(files->windowTitle() == "Find Files — " + dir.path() + " (saved scan)");
    const auto *table = files->findChild<QTableView *>();
    // Screen readers read the model through this interface, also cells that the view hides.
    auto *accessible = QAccessible::queryAccessibleInterface(files->findChild<QTableView *>());
    REQUIRE(accessible);
    auto *cells = accessible->tableInterface();
    REQUIRE(cells);
    REQUIRE(cells->rowCount() > 0);
    QStringList headers;
    for (int column = 0; column < cells->columnCount(); ++column)
        headers << cells->columnDescription(column);
    CHECK(headers == QStringList{"Name", "Folder", "Size", "Modified", "Links", "Permissions"});
    CHECK(cells->cellAt(0, 5)->text(QAccessible::Name).startsWith("rw"));
    // Sorting by the last column uses permissions, not the owner that has this place in a live scan.
    emit table->horizontalHeader()->sectionClicked(5);
    const auto *model = files->findChild<FileListModel *>();
    waitUntil([&] { return model->snapshot()->sort.key == SortKey::Permissions; });
    CHECK(table->horizontalHeader()->sortIndicatorSection() == 5);
    window.openModifiedTimeHistogram(folder);
    CHECK(histogramMentions("creation time")); // LDirStat saves it
    window.openCategoryStats(folder);
    int marked = 0;
    for (const auto *widget : QApplication::topLevelWidgets())
        marked += widget != &window && widget->isVisible() && widget->windowTitle().endsWith(" (saved scan)") ? 1 : 0;
    CHECK(marked == 3);

    // A live scan takes over again.
    window.scanDirectory(dir.path());
    CHECK(window.windowTitle() == "LDirStat");
    finishOperation();
    CHECK(window.mountSpaceBar_->isVisible());
    CHECK_FALSE(window.savedScanBanner_->isVisible());
    CHECK(window.rescanAction_->isEnabled());
    CHECK(entryTooltip(window.entryStore_, window.nameStore_, child("file")).contains("Owner"));
    CHECK(findFiles()->findChild<QTableView *>()->model()->columnCount() == FileListModel::ColumnCount);
}

void OperationTest::openedForeignScan() {
    const QString path = tools.filePath("export");
    writeFile(path, R"([1,2,{"progname":"ncdu","progver":"1.22","timestamp":1798360596},
[{"name":"/other","asize":10,"dsize":4096},{"name":"a.txt","asize":5,"dsize":4096,"mtime":1798360596},
[{"name":"locked","read_error":true}]]])");
    window.openSavedScan(path);
    finishOperation();
    REQUIRE(window.scanInfo_.origin == ScanInfo::Origin::Saved);
    CHECK(window.savedScanBanner_->text().startsWith("Saved scan (exported "));
    CHECK(window.savedScanBanner_->toolTip().contains("Saved by: ncdu 1.22"));
    CHECK(window.scanner_.problems().refs.size() == 1);
    CHECK(window.pathForEntry(child("a.txt")) == "/other/a.txt");
    const auto *model = findFiles()->findChild<FileListModel *>();
    REQUIRE(model);
    CHECK_FALSE(
        model->headerData(FileListModel::ModifiedColumn, Qt::Horizontal, Qt::ToolTipRole).toString().contains("creation"));
    window.openModifiedTimeHistogram(window.currentRoot_);
    CHECK(histogramMentions("The histogram uses modification time, as saved in the file."));
    CHECK_FALSE(histogramMentions("creation time"));
}

void OperationTest::startupPaths() {
    const QString scan = savedFile();
    const QString link = tools.filePath("link");
    REQUIRE(QFile::link(dir.path(), link));
    const QString pipe = tools.filePath("pipe");
    REQUIRE(::mkfifo(QFile::encodeName(pipe).constData(), 0600) == 0);

    const StartupPath missing = checkStartupPath(tools.filePath("missing"));
    CHECK(missing.path.isEmpty());
    CHECK(missing.error == tools.filePath("missing") + ": no such file or directory");
    for (const QString &special : {pipe, QStringLiteral("/dev/null")}) {
        const StartupPath refused = checkStartupPath(special);
        CHECK(refused.path.isEmpty());
        CHECK(refused.error == special + ": not a directory or a saved scan");
    }

    const StartupPath directory = checkStartupPath(link);
    CHECK(directory.error.isEmpty());
    CHECK(directory.path == QFileInfo(dir.path()).canonicalFilePath());
    window.openStartupPath(directory);
    CHECK(window.activeOp_ == Operation::Scan);
    finishOperation();
    CHECK(window.scanInfo_.origin == ScanInfo::Origin::Live);

    const StartupPath saved = checkStartupPath(QDir::current().relativeFilePath(scan));
    CHECK(saved.error.isEmpty());
    CHECK(saved.path == QFileInfo(scan).canonicalFilePath());
    // ".." belongs to the target of the link before it, not to the directory that holds the link.
    REQUIRE(QDir(tools.path()).mkpath("a/b"));
    REQUIRE(QFile::link(tools.filePath("a/b"), tools.filePath("deep")));
    writeFile(tools.filePath("a/example.json"));
    REQUIRE(QDir(tools.path()).mkdir("example.json"));
    const StartupPath behindLink = checkStartupPath(tools.path() + "/deep/../example.json");
    CHECK_FALSE(behindLink.isDirectory);
    CHECK(behindLink.path == QFileInfo(tools.filePath("a/example.json")).canonicalFilePath());

    window.openStartupPath(saved);
    CHECK(window.activeOp_ == Operation::Load);
    finishOperation();
    CHECK(window.scanInfo_.origin == ScanInfo::Origin::Saved);
}

void OperationTest::openFromEmptyWindow() {
    const QString path = savedFile();
    MainWindow empty(nullptr, false);
    empty.show();
    bool valid = false;
    SUBCASE("a scan") {
        valid = true;
        empty.openSavedScan(path);
    }
    SUBCASE("something else") {
        empty.openSavedScan(dir.filePath("file"));
    }
    waitUntil([&] { return !empty.operationActive(); });
    CHECK(empty.toolbar_->isVisible() == valid);
    CHECK(empty.isGraphPageVisible() == valid);
    CHECK(empty.currentRoot_.valid() == valid);
    CHECK((empty.findChild<QMessageBox *>() == nullptr) == valid);
}

void OperationTest::failedOpen() {
    QString path = savedFile();
    QString message;
    SUBCASE("missing file") {
        path = tools.filePath("missing");
        message = "Could not open “" + path + "”. No such file or directory";
    }
    SUBCASE("cut off") {
        const QByteArray contents = readFile(path);
        writeFile(path, contents.first(contents.size() - 4));
        message = "“" + path + "” is incomplete. The file may have been cut off while it was saved or copied.";
    }
    SUBCASE("a directory") {
        path = dir.path();
        message = "“" + path + "” is not a saved scan. LDirStat opens scans saved by LDirStat, ncdu and gdu.";
    }
    SUBCASE("a pipe without a writer") {
        path = tools.filePath("pipe");
        REQUIRE(::mkfifo(QFile::encodeName(path).constData(), 0600) == 0);
        message = "“" + path + "” is not a saved scan. LDirStat opens scans saved by LDirStat, ncdu and gdu.";
    }
    const QPointer<FileListWindow> files = findFiles();
    const EntryRef root = window.currentRoot_;
    const auto document = window.scanInfo_.documentGeneration;
    window.openSavedScan(path);
    finishOperation();
    const auto *box = window.findChild<QMessageBox *>();
    REQUIRE(box);
    CHECK(box->text() == message);
    CHECK(box->textFormat() == Qt::PlainText);
    REQUIRE(files);
    CHECK(files->isVisible());
    CHECK(files->findChild<QTableView *>()->selectionModel()->hasSelection());
    CHECK(window.currentRoot_ == root);
    CHECK(window.currentEntry_ == file);
    CHECK(window.scanInfo_.documentGeneration == document);
    CHECK(window.scanInfo_.origin == ScanInfo::Origin::Live);
    CHECK(window.windowTitle() == "LDirStat");
    checkLiveActions(true);
}

void OperationTest::stoppedOpen() {
    bool complete = false;
    SUBCASE("while the file is read") {
        addManyFiles();
    }
    SUBCASE("after the file was read, before the scan is shown") {
        complete = true;
    }
    const QString path = savedFile();
    const EntryRef root = window.currentRoot_;
    const auto document = window.scanInfo_.documentGeneration;
    window.openSavedScan(path);
    auto *progress = jobProgress();
    REQUIRE(progress);
    if (complete) window.loadWorker_.join();
    press(*progress, "Stop");
    finishOperation();
    CHECK_FALSE(window.findChild<QMessageBox *>());
    CHECK(window.currentRoot_ == root);
    CHECK(window.currentEntry_ == file);
    CHECK(window.scanInfo_.documentGeneration == document);
    checkLiveActions(true);

    // The next one is not affected by the stop.
    window.openSavedScan(tools.filePath("missing"));
    finishOperation();
    CHECK(window.findChild<QMessageBox *>());
}

void OperationTest::staleOpenResult() {
    const QString path = savedFile();
    const EntryRef root = window.currentRoot_;
    window.openSavedScan(path);
    const QPointer<JobProgressDialog> progress = jobProgress();
    REQUIRE(progress);
    window.scanInfo_.replace(ScanInfo::Origin::Live);
    waitUntil([&] { return progress.isNull(); });
    CHECK(window.currentRoot_ == root);
    CHECK(window.scanInfo_.origin == ScanInfo::Origin::Live);
}

void OperationTest::openExcludesOtherOperations() {
    const QString path = savedFile();
    window.openSavedScan(path);
    const auto generation = window.opGeneration_;
    const auto *progress = jobProgress();
    REQUIRE(progress);
    CHECK_FALSE(progress->isVisible()); // so the windows still take input
    checkLiveActions(false);
    window.scanDirectory(dir.path());
    window.mountAndScan("/dev/null");
    window.onRescan();
    window.saveScanTo({.path = tools.filePath("refused.json.gz")});
    window.beginRemoval(nullptr, kNoEntry, {file}, true, false);
    window.entryStore_[folder].type = EntryType::MountPoint;
    window.startContinueScan(folder);
    window.openSavedScan(path);
    CHECK(window.activeOp_ == Operation::Load);
    CHECK(window.opGeneration_ == generation);
    CHECK(window.scanThread_ == nullptr);
    CHECK(window.mountProcess_ == nullptr);
    CHECK(window.removal_ == nullptr);
    finishOperation();
    CHECK(window.scanInfo_.origin == ScanInfo::Origin::Saved);
    CHECK(QFile::exists(dir.filePath("file")));
}

void OperationTest::openIsRefusedDuringOtherOperations() {
    const QString path = savedFile();
    const auto document = window.scanInfo_.documentGeneration;
    SUBCASE("removal confirmation") {
        auto *dialog = confirmRemoval();
        window.openSavedScan(path);
        CHECK(window.activeOp_ == Operation::Removal);
        CHECK_FALSE(window.loadWorker_.joinable());
        dialog->reject();
        finishOperation();
    }
    SUBCASE("pending mount") {
        writeScript(tools.filePath("udisksctl"), "sleep 0.2; exit 1");
        const ScopedEnv environment("PATH", QFile::encodeName(tools.path()) + ':' + qgetenv("PATH"));
        QTimer timer;
        QObject::connect(&timer, &QTimer::timeout, &window, [] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) box->close();
        });
        timer.start(10);
        window.mountAndScan("/dev/no-such-device");
        window.openSavedScan(path);
        CHECK(window.activeOp_ == Operation::Mount);
        CHECK_FALSE(window.loadWorker_.joinable());
        finishOperation();
    }
    CHECK(window.scanInfo_.documentGeneration == document);
    CHECK(QFile::exists(dir.filePath("file")));
}

void OperationTest::openDialog() {
    const QString path = savedFile();
    const auto operation = window.opGeneration_;
    SUBCASE("a chosen file is opened, starting at the home directory") {
        QString directory;
        const auto choose = choosing(path);
        answerDialogs(*window.openScanAction_, {[&](QWidget &files) {
            directory = qobject_cast<QFileDialog *>(&files)->directory().path();
            choose(files);
        }});
        CHECK(directory == QDir::homePath());
        CHECK(window.activeOp_ == Operation::Load);
        finishOperation();
        CHECK(window.scanInfo_.origin == ScanInfo::Origin::Saved);
        return;
    }
    SUBCASE("cancelled") {
        answerDialogs(*window.openScanAction_, {[](QWidget &files) { qobject_cast<QFileDialog *>(&files)->reject(); }});
    }
    SUBCASE("the scan changes during the dialog") {
        const auto choose = choosing(path);
        answerDialogs(*window.openScanAction_, {[&](QWidget &files) {
            window.scanInfo_.replace(ScanInfo::Origin::Live);
            choose(files);
        }});
    }
    CHECK(window.opGeneration_ == operation);
}

void OperationTest::openClosesMenus() {
    const QString path = savedFile();
    auto *clipboard = QGuiApplication::clipboard();
    clipboard->setText("sentinel");
    bool closed = false;
    contextMenu(file, [&](QMenu &menu) {
        window.openSavedScan(path);
        finishOperation();
        closed = !menu.isVisible();
        for (QAction *action : menu.actions())
            if (action->text() == "Copy Path") action->trigger();
    });
    CHECK(closed);
    CHECK(clipboard->text() == "sentinel");
    CHECK(window.scanInfo_.origin == ScanInfo::Origin::Saved);
}

void OperationTest::closeDuringOpen() {
    addManyFiles();
    const QString path = savedFile();
    auto closing = std::make_unique<MainWindow>(nullptr, false);
    closing->show();
    closing->openSavedScan(path);
    CHECK(closing->activeOp_ == Operation::Load);
    QElapsedTimer timer;
    timer.start();
    closing.reset();
    CHECK(timer.elapsed() < 5000);
}

TEST_CASE("the banner tells when a saved scan was made and that it is read-only") {
    const int64_t scanned = QDateTime(QDate(2026, 12, 23), QTime(14, 5)).toSecsSinceEpoch();
    const auto summary = [](SavedScanInfo details) {
        ScanInfo scan;
        scan.replace(ScanInfo::Origin::Saved, std::move(details), "/data/a<b>.json.gz");
        return savedScanSummary(scan);
    };
    CHECK(summary({.scannedAt = scanned, .exportedAt = 5}) == "Saved scan from 23 December 2026, 14:05 · Read-only");
    CHECK(summary({.scannedAt = scanned, .modifiedAfterScan = true})
          == "Saved scan from 23 December 2026, 14:05 · Read-only · Modified after scan");
    CHECK(summary({.exportedAt = scanned}) == "Saved scan (exported 23 December 2026, 14:05) · Read-only");
    CHECK(summary({}) == "Saved scan, date unknown · Read-only");
    CHECK(summary({.scannedAt = INT64_MAX, .exportedAt = int64_t{1} << 50}) == "Saved scan, date unknown · Read-only");
}

TEST_CASE("the details of a saved scan show the text in the file as plain text") {
    ScanInfo scan;
    scan.replace(ScanInfo::Origin::Saved,
                 {.program = "<img src=x>\n", .version = std::string(500, '1'), .hasForeignEstimates = true},
                 "/data/a<b>.json.gz");
    const QString details = savedScanDetails(scan);
    CHECK(details.contains("/data/a&lt;b&gt;.json.gz"));
    CHECK(details.contains("Saved by: &lt;img src=x&gt; 1111"));
    CHECK_FALSE(details.contains("<img"));
    CHECK(details.size() < 400);
    CHECK(details.contains("totals can differ"));

    scan.replace(ScanInfo::Origin::Saved);
    CHECK(savedScanDetails(scan).contains("unknown program"));
    CHECK_FALSE(savedScanDetails(scan).contains("totals can differ"));
}

TEST_CASE("every failed load has its own message") {
    using Kind = SavedScanError::Kind;
    const QString path = "/data/%2.json.gz";
    CHECK(loadErrorMessage(path, {}).isEmpty());
    CHECK(loadErrorMessage(path, {.kind = Kind::Cancelled}).isEmpty());
    CHECK(loadErrorMessage(path, {.kind = Kind::Io, .systemError = EACCES})
          == "Could not open “/data/%2.json.gz”. Permission denied");
    CHECK(loadErrorMessage(path, {.kind = Kind::Damaged, .offset = 5'000'000'000})
          == "“/data/%2.json.gz” is damaged or contains invalid data near byte 5000000000.");
    CHECK(loadErrorMessage(path, {.kind = Kind::Truncated}).contains("is incomplete"));
    CHECK(loadErrorMessage(path, {.kind = Kind::NotAScan}).contains("is not a saved scan"));
    CHECK(loadErrorMessage(path, {.kind = Kind::OtherVersion})
          == "“/data/%2.json.gz” uses a format that this version of LDirStat can't read.");
    CHECK(loadErrorMessage(path, {.kind = Kind::TooLarge}) == "“/data/%2.json.gz” is too large to open.");
}

namespace {

QPushButton *fileSystemButton(const QWidget &parent, const QString &device) {
    for (auto *button : parent.findChildren<QPushButton *>())
        if (button->text().split('\n').contains(device)) return button;
    return nullptr;
}

// Only searches the section below the heading.
QPushButton *buttonIn(const QLabel *heading, const QString &device) {
    return heading ? fileSystemButton(*heading->parentWidget(), device) : nullptr;
}

QToolButton *driveInfoButton(const QWidget &welcome, const QString &title) {
    auto *heading = labelWith(welcome, title);
    REQUIRE(heading);
    auto *button = heading->parentWidget()->findChild<QToolButton *>();
    REQUIRE(button);
    CHECK(button->accessibleName().contains(title));
    return button;
}

QTextEdit *openDriveInfo(QToolButton *button, Qt::Key key = Qt::Key_Return) {
    button->setFocus();
    QTest::keyClick(button, key);
    auto *menu = QApplication::activePopupWidget();
    REQUIRE(menu);
    auto *view = menu->findChild<QTextEdit *>();
    REQUIRE(view);
    CHECK(view->isReadOnly());
    CHECK(view->isVisible());
    return view;
}

VolumeInfo measuredVolume() {
    constexpr uint64_t gb = 1ULL << 30;
    return {.devicePath = "/dev/test",
            .mountPoint = "/data",
            .fsType = "ext4",
            .label = "Data",
            .kind = FileSystemType::Real,
            .sizeBytes = 120 * gb,
            .totalBytes = 100 * gb,
            .availBytes = 10 * gb,
            .mounted = true};
}

QPalette capacityPalette(bool dark = false) {
    // Breeze Dark's Mid is close to the button background, especially on an empty track.
    QPalette palette;
    palette.setColor(QPalette::Button, dark ? QColor("#292c30") : QColor("#efefef"));
    palette.setColor(QPalette::ButtonText, dark ? QColor("#fcfcfc") : Qt::black);
    palette.setColor(QPalette::Mid, dark ? QColor("#1c1f21") : QColor("#bcbccc"));
    palette.setColor(QPalette::Highlight, dark ? QColor("#3daee9") : QColor("#2372ad"));
    return palette;
}

struct PaintedBar {
    QRect track;
    int filled = 0;
};

// Find a continuous strip of the two palette colors, independent of style margins and font size.
PaintedBar paintedBar(QPushButton &button) {
    QImage image(button.size(), QImage::Format_RGB32);
    button.render(&image);
    const QColor fill = button.palette().highlight().color();
    // Expected 3:1 blends of Button and ButtonText in the two test palettes.
    const bool dark = button.palette().button().color().lightness() < 128;
    const QColor rest = dark ? QColor("#5d6063") : QColor("#b3b3b3");
    for (int y = 4; y < image.height() - 4; ++y) {
        int x = 0;
        while (x < image.width()) {
            const int start = x;
            while (x < image.width() && image.pixelColor(x, y) == fill)
                ++x;
            const int filled = x - start;
            while (x < image.width() && image.pixelColor(x, y) == rest)
                ++x;
            if (x - start > image.width() / 2) {
                int bottom = y + 1;
                while (bottom < image.height() && image.pixelColor(start, bottom) == image.pixelColor(start, y))
                    ++bottom;
                return {QRect(start, y, x - start, bottom - y), filled};
            }
            ++x;
        }
    }
    return {};
}

} // namespace

TEST_CASE("the welcome screen fills the unavailable fraction and labels the available fraction") {
    WelcomeWidget welcome;
    SUBCASE("light") {
        welcome.setPalette(capacityPalette());
    }
    SUBCASE("Breeze Dark") {
        welcome.setPalette(capacityPalette(true));
    }
    auto volume = measuredVolume();
    const auto check = [&](uint64_t available, double percent) {
        CAPTURE(available);
        volume.availBytes = available;
        welcome.populate({volume}, {});
        auto *button = fileSystemButton(welcome, "/dev/test");
        REQUIRE(button);
        button->resize(button->sizeHint());
        const auto bar = paintedBar(*button);
        REQUIRE_FALSE(bar.track.isEmpty());
        CHECK(bar.track.height() == 8);
        CHECK(bar.filled == qRound(bar.track.width() * (100 - percent) / 100.0));
        CHECK(button->text().endsWith(QString("(%1% available)").arg(qRound(percent))));
    };
    check(volume.totalBytes, 100);
    check(volume.totalBytes * 7 / 10, 70);
    check(volume.totalBytes / 10, 10);
    CHECK(fileSystemButton(welcome, "/dev/test")->text().contains("10.0 GB available of 100.0 GB"));
    check(volume.totalBytes * 104 / 1000, 10.4);
    check(volume.totalBytes / 100, 1);
    check(0, 0);
    volume.totalBytes = 1ULL << 63;
    check(volume.totalBytes / 4, 25);
}

TEST_CASE("the welcome screen drops stale bars and keeps only reliable capacity text") {
    WelcomeWidget welcome;
    welcome.setPalette(capacityPalette());
    auto volume = measuredVolume();
    welcome.populate({volume}, {});
    const auto check = [&](const QString &ending) {
        CAPTURE(ending);
        welcome.populate({volume}, {});
        auto *button = fileSystemButton(welcome, "/dev/test");
        REQUIRE(button);
        button->resize(button->sizeHint());
        CHECK(paintedBar(*button).track.isEmpty());
        CHECK(button->text().endsWith('\n' + ending));
        CHECK_FALSE(button->accessibleDescription().contains('%'));
    };
    volume.totalBytes = 0;
    check("Mounted");
    volume.availBytes = 0;
    check("Mounted");
    volume = measuredVolume();
    volume.availBytes = volume.totalBytes + 1;
    check("Mounted");
    volume = measuredVolume();
    volume.fsType = "zfs";
    check("10.0 GB available");
    volume.totalBytes = 0;
    check("10.0 GB available");
    volume.availBytes = 0;
    check("Mounted");
    volume = measuredVolume();
    volume.kind = FileSystemType::Network;
    check("Mounted");
    volume = measuredVolume();
    volume.mounted = false;
    volume.readOnly = true;
    check("Not mounted (read-only)\n120.0 GB\nMount and Scan");
    volume.sizeBytes = 0;
    check("Not mounted (read-only)\nSize unavailable\nMount and Scan");
    volume.readOnly = false;
    check("Not mounted\nSize unavailable\nMount and Scan");
}

TEST_CASE("the welcome screen keeps a capacity bar inside one accessible filesystem action") {
    WelcomeWidget welcome;
    welcome.setPalette(capacityPalette());
    auto volume = measuredVolume();
    volume.drivePath = "/dev/disk";
    volume.encrypted = true;
    auto other = volume;
    other.devicePath = "/dev/other";
    other.mounted = false;
    other.encrypted = false;
    other.mountPoint.clear();
    welcome.populate({volume, other}, {{.devicePath = "/dev/disk"}});
    welcome.show();
    QApplication::processEvents();
    auto *button = fileSystemButton(welcome, "/dev/test");
    auto *unmounted = fileSystemButton(welcome, "/dev/other");
    REQUIRE(button);
    REQUIRE(unmounted);
    QStringList scans, mounts;
    QObject::connect(&welcome, &WelcomeWidget::scanRequested, [&](const QString &path) { scans << path; });
    QObject::connect(&welcome, &WelcomeWidget::mountAndScanRequested, [&](const QString &device) { mounts << device; });

    button->setFocus();
    const auto bar = paintedBar(*button);
    REQUIRE_FALSE(bar.track.isEmpty());
    QTest::mouseClick(button, Qt::LeftButton, Qt::NoModifier, bar.track.center());
    CHECK(scans == QStringList{"/data"});
    QTest::keyClick(button, Qt::Key_Return);
    QTest::keyClick(button, Qt::Key_Space);
    CHECK(scans == QStringList{"/data", "/data", "/data"});
    CHECK(mounts.isEmpty());
    CHECK(button->accessibleDescription().contains("/data"));
    CHECK(button->accessibleDescription().contains("10% available"));
    CHECK(button->accessibleDescription().contains("Scan"));
    CHECK(button->text().contains("\nEncrypted\n"));
    CHECK(button->accessibleDescription().contains("Encrypted"));
    CHECK_FALSE(button->text().contains("LVM"));
    CHECK_FALSE(unmounted->text().contains("Encrypted"));
    QTest::keyClick(button, Qt::Key_Tab);
    CHECK(unmounted->hasFocus());
    CHECK(unmounted->accessibleDescription().contains("/dev/other"));
    QTest::keyClick(unmounted, Qt::Key_Enter);
    CHECK(mounts == QStringList{"/dev/other"});
    welcome.setBusy(true);
    CHECK_FALSE(button->isEnabled());
    CHECK_FALSE(unmounted->isEnabled());
    button->click();
    CHECK(scans.size() == 3);
    welcome.setBusy(false);
    CHECK(button->isEnabled());
}

TEST_CASE("the welcome screen keeps a filesystem header on three lines when there is room") {
    VolumeInfo volume;
    SUBCASE("network share") {
        volume.devicePath = "nas.local:/volume1/media-library";
        volume.mountPoint = "/media";
        volume.fsType = "nfs";
        volume.kind = FileSystemType::Network;
        volume.mounted = true;
    }
    SUBCASE("labeled USB drive") {
        volume.devicePath = "/dev/sdb1";
        volume.label = "Portable family archive";
        volume.fsType = "exfat";
        volume.kind = FileSystemType::Real;
        volume.removable = true;
    }
    WelcomeWidget welcome;
    welcome.populate({volume}, {});
    welcome.resize(1600, 800);
    welcome.show();
    QApplication::processEvents();
    auto *button = fileSystemButton(welcome, QString::fromStdString(volume.devicePath));
    REQUIRE(button);
    // At the full window width only the explicit line breaks remain.
    CHECK(button->height() == button->heightForWidth(welcome.width()));
}

TEST_CASE("the welcome screen wraps the label and read-only status at word boundaries") {
    auto volume = measuredVolume();
    volume.label = "External Backup Drive";
    volume.mounted = false;
    volume.readOnly = true;
    WelcomeWidget welcome;
    welcome.populate({volume}, {});
    auto *button = fileSystemButton(welcome, "/dev/test");
    REQUIRE(button);

    QFont font("monospace");
    font.setPixelSize(26);
    button->setFont(font);
    const auto metrics = button->fontMetrics();
    const int margin = button->style()->pixelMetric(QStyle::PM_ButtonMargin, nullptr, button) + 4;
    const auto check = [&](int columns, const QString &status) {
        CAPTURE(columns);
        const int labelWidth = metrics.horizontalAdvance(QString(columns, 'M')) + 1;
        const int width = 2 * margin + button->iconSize().width() + 6 + labelWidth;
        const QString lines = "External\nBackup\nDrive\n(ext4)\n/dev/test\n" + status;
        const int expected =
            2 * margin + metrics.size(0, lines).height() + 6 + metrics.size(0, "120.0 GB\nMount and\nScan").height();
        CHECK(button->heightForWidth(width) == expected);
    };
    check(10, "Not\nmounted\n(read-\nonly)");
    check(11, "Not mounted\n(read-only)");
}

TEST_CASE("the welcome screen resizes the bars and makes room for wrapped measurements") {
    WelcomeWidget welcome;
    welcome.setPalette(capacityPalette());
    auto volume = measuredVolume();
    volume.mountPoint += "/" + std::string(70, 'w');
    auto second = volume;
    second.devicePath = "/dev/second";
    auto third = volume;
    third.devicePath = "/dev/third";
    auto single = volume;
    single.devicePath = "/dev/single";
    single.drivePath = "/dev/disk";
    welcome.populate({single, volume, second, third}, {{.devicePath = "/dev/disk"}});
    welcome.resize(1200, 800);
    welcome.show();
    QApplication::processEvents();
    auto *button = fileSystemButton(welcome, "/dev/test");
    REQUIRE(button);
    auto *alone = fileSystemButton(welcome, "/dev/single");
    REQUIRE(alone);
    CHECK(alone->height() >= alone->heightForWidth(alone->width()));
    REQUIRE(button->hasHeightForWidth());
    const auto wide = paintedBar(*button);
    REQUIRE_FALSE(wide.track.isEmpty());
    const int wideHeight = button->height();

    welcome.setPalette(capacityPalette(true));
    welcome.resize(800, 600);
    QApplication::processEvents();
    const auto narrow = paintedBar(*button);
    REQUIRE_FALSE(narrow.track.isEmpty());
    CHECK(narrow.track.width() < wide.track.width());
    CHECK(narrow.filled == qRound(narrow.track.width() * 0.9));
    CHECK(button->height() > wideHeight);
    CHECK(button->height() >= button->heightForWidth(button->width()));
    auto font = button->font();
    font.setPointSize(font.pointSize() * 2);
    button->setFont(font);
    waitUntil([&] { return button->height() >= button->heightForWidth(button->width()); });
    CHECK_FALSE(paintedBar(*button).track.isEmpty());
}

TEST_CASE("the welcome screen groups filesystems even if details are missing, and lists them alone without drives") {
    const auto volume = [](const char *device, const char *drive, FileSystemType kind = FileSystemType::Real) {
        VolumeInfo info;
        info.devicePath = device;
        info.mountPoint = "/mnt";
        info.fsType = "test";
        info.kind = kind;
        info.mounted = true;
        info.drivePath = drive;
        return info;
    };
    std::vector<VolumeInfo> volumes = {volume("server:/share", "", FileSystemType::Network),
                                       volume("/dev/sda1", "/dev/sda"),
                                       volume("/dev/sdb1", "/dev/sdb"),
                                       volume("tank/data", "")};
    const std::vector<DriveInfo> drives = {
        {.devicePath = "/dev/sda", .model = "", .sizeBytes = 1024},
        {.devicePath = "/dev/sdb", .model = "No size", .sizeBytes = 0},
        {.devicePath = "/dev/sdc", .model = "No filesystem", .sizeBytes = 1024},
    };
    WelcomeWidget welcome;
    welcome.populate(volumes, drives);
    CHECK(buttonIn(labelWith(welcome, "/dev/sda · 1.0 KB"), "/dev/sda1"));
    CHECK(buttonIn(labelWith(welcome, "No size"), "/dev/sdb1"));
    CHECK(buttonIn(labelWith(welcome, "Other File Systems"), "tank/data"));
    CHECK(buttonIn(labelWith(welcome, "Network Locations"), "server:/share"));
    CHECK_FALSE(buttonIn(labelWith(welcome, "Other File Systems"), "server:/share"));
    auto *details = driveInfoButton(welcome, "No filesystem · 1.0 KB");
    CHECK(labelWith(*details->parentWidget(), "No recognized filesystem"));
    CHECK_FALSE(details->parentWidget()->findChild<QPushButton *>());
    CHECK_FALSE(labelWith(welcome, "No file systems found"));

    for (auto &info : volumes)
        info.drivePath.clear();
    welcome.populate(volumes, drives);
    CHECK(buttonIn(labelWith(welcome, "Other File Systems"), "/dev/sda1"));
    CHECK(buttonIn(labelWith(welcome, "Network Locations"), "server:/share"));
    CHECK(welcome.findChildren<QToolButton *>().size() == 3);

    welcome.populate(volumes, {});
    for (const auto &info : volumes) {
        CAPTURE(info.devicePath);
        CHECK(fileSystemButton(welcome, QString::fromStdString(info.devicePath)));
    }
    for (const char *heading : {"/dev/sda · 1.0 KB", "No size", "Other File Systems", "Network Locations"})
        CHECK_FALSE(labelWith(welcome, heading));
    CHECK(welcome.findChildren<QToolButton *>().isEmpty());
}

TEST_CASE("ZFS datasets keep one scan action per source without hardware discovery") {
    const std::vector<MountInfo> mounts = {
        {.device = "tank", .mountPoint = "/tank", .fsType = "zfs", .kind = FileSystemType::Real},
        {.device = "tank/data", .mountPoint = "/srv/data", .fsType = "zfs", .kind = FileSystemType::Real},
        {.device = "tank/data",
         .mountPoint = "/data",
         .fsType = "zfs",
         .kind = FileSystemType::Real,
         .totalBytes = 8192,
         .availBytes = 1024},
        {.device = "tank/data@daily", .mountPoint = "/data/.zfs/snapshot/daily", .fsType = "zfs", .kind = FileSystemType::Real},
        {.device = "tank@weekly", .mountPoint = "/restore", .fsType = "zfs", .kind = FileSystemType::Real},
        {.device = "tank2/data", .mountPoint = "/backup", .fsType = "zfs", .kind = FileSystemType::Real},
    };
    std::istringstream rows;
    std::vector<DriveInfo> drives;
    const auto volumes = mountdetail::mergeVolumes(mounts, rows, drives, {});
    WelcomeWidget welcome;
    welcome.setPalette(capacityPalette());
    welcome.populate(volumes, drives);
    welcome.show();
    QApplication::processEvents();
    QStringList scans, requests;
    QObject::connect(&welcome, &WelcomeWidget::scanRequested, [&](const QString &path) { scans << path; });
    QObject::connect(&welcome, &WelcomeWidget::mountAndScanRequested, [&](const QString &device) { requests << device; });

    auto *tank = labelWith(welcome, "ZFS pool · tank");
    auto *second = labelWith(welcome, "ZFS pool · tank2");
    REQUIRE(tank);
    REQUIRE(second);
    CHECK_FALSE(labelWith(welcome, "Other File Systems"));
    CHECK_FALSE(fileSystemButton(welcome, "tank/data@daily"));
    CHECK(tank->parentWidget()->findChildren<QPushButton *>().size() == 3);
    CHECK(second->parentWidget()->findChildren<QPushButton *>().size() == 1);
    const auto checkScan = [&](QLabel *heading, const QString &dataset, const QString &path) {
        auto *button = buttonIn(heading, dataset);
        REQUIRE(button);
        CHECK(button->accessibleDescription().contains(path));
        CHECK_FALSE(button->accessibleDescription().contains('%'));
        CHECK(paintedBar(*button).track.isEmpty());
        scans.clear();
        QTest::mouseClick(button, Qt::LeftButton);
        CHECK(scans == QStringList{path});
        QTest::keyClick(button, Qt::Key_Return);
        QTest::keyClick(button, Qt::Key_Space);
        CHECK(scans == QStringList{path, path, path});
        CHECK(requests.isEmpty());
    };
    checkScan(tank, "tank", "/tank");
    checkScan(tank, "tank/data", "/data");
    checkScan(tank, "tank@weekly", "/restore");
    checkScan(second, "tank2/data", "/backup");
    CHECK(buttonIn(tank, "tank/data")->text().endsWith("\n1.0 KB available"));
    CHECK(buttonIn(tank, "tank")->text().endsWith("\nMounted"));
}

TEST_CASE("the welcome screen keeps a drive with unknown contents and the quick actions when there are no targets") {
    WelcomeWidget welcome;
    welcome.show();
    welcome.populate({}, {{.devicePath = "/dev/sda", .sizeBytes = 1024}});
    QApplication::processEvents();
    REQUIRE(labelWith(welcome, "No file systems found"));
    REQUIRE(labelWith(welcome, "No recognized filesystem"));
    CHECK_FALSE(labelWith(welcome, "Other File Systems"));
    CHECK_FALSE(labelWith(welcome, "Network Locations"));
    CHECK(welcome.findChildren<QPushButton *>().size() == 5);
    auto *info = driveInfoButton(welcome, "/dev/sda · 1.0 KB");
    auto *view = openDriveInfo(info);
    const auto text = view->toPlainText();
    CHECK(text.contains("/dev/sda"));
    CHECK(text.contains("1.0 KB"));
    for (const char *absent : {"Removable", "Transport", "Media type", "rotational", "Filesystems", "Empty"})
        CHECK_FALSE(text.contains(absent));

    welcome.populate({}, {});
    CHECK_FALSE(QApplication::activePopupWidget());
    CHECK_FALSE(labelWith(welcome, "No recognized filesystem"));
    CHECK(labelWith(welcome, "No file systems found"));
    CHECK(welcome.findChildren<QPushButton *>().size() == 5);
}

TEST_CASE("the welcome screen distinguishes identical drives and inspects their mounts without scanning") {
    auto mounted = measuredVolume();
    mounted.devicePath = "/dev/sda1";
    mounted.drivePath = "/dev/sda";
    mounted.mountPoint = "/a & <b>literal</b>\npath";
    auto unmounted = mounted;
    unmounted.devicePath = "/dev/sda2";
    unmounted.mountPoint.clear();
    unmounted.mounted = false;
    auto other = mounted;
    other.drivePath = "/dev/sdb";
    other.devicePath = "/dev/sdb1";
    other.mountPoint = "/other";
    const DriveInfo first{.devicePath = "/dev/sda",
                          .model = "Acme Twin",
                          .sizeBytes = 1024,
                          .vendor = "ACME",
                          .transport = "sata",
                          .rotational = true,
                          .removable = false};
    auto second = first;
    second.devicePath = "/dev/sdb";
    second.transport = "usb";
    second.removable = true;

    WelcomeWidget welcome;
    welcome.resize(900, 260);
    welcome.populate({mounted, unmounted, other}, {first, second});
    int actions = 0;
    QObject::connect(&welcome, &WelcomeWidget::scanRequested, [&] { ++actions; });
    QObject::connect(&welcome, &WelcomeWidget::mountAndScanRequested, [&] { ++actions; });
    welcome.show();
    QApplication::processEvents();
    auto *a = driveInfoButton(welcome, "Acme Twin · /dev/sda · 1.0 KB · SATA · HDD");
    auto *b = driveInfoButton(welcome, "Acme Twin · /dev/sdb · 1.0 KB · USB");
    auto *scroll = welcome.findChild<QScrollArea *>()->verticalScrollBar();
    a->setFocus();
    QTest::keyClick(a, Qt::Key_Tab);
    CHECK(welcome.focusWidget() == fileSystemButton(welcome, "/dev/sda1"));
    QTest::keyClick(welcome.focusWidget(), Qt::Key_Tab);
    CHECK(welcome.focusWidget() == fileSystemButton(welcome, "/dev/sda2"));
    QTest::keyClick(welcome.focusWidget(), Qt::Key_Tab);
    REQUIRE(b->hasFocus());
    const int position = scroll->value();
    REQUIRE(position > 0);
    auto *view = openDriveInfo(b, Qt::Key_Space);
    const auto usb = view->toPlainText();
    CHECK(view->verticalScrollBar()->maximum() == 0);
    CHECK(view->horizontalScrollBar()->maximum() == 0);
    for (const char *part : {"Acme Twin", "USB", "Removable", "Yes", "/dev/sdb1", "/other"})
        CHECK(usb.contains(part));
    CHECK_FALSE(usb.contains("HDD"));
    CHECK_FALSE(usb.contains("/dev/sda"));
    QTest::keyClick(view, Qt::Key_Escape);
    waitUntil([&] { return !QApplication::activePopupWidget() && b->hasFocus(); });
    CHECK(scroll->value() == position);

    view = openDriveInfo(a, Qt::Key_Enter);
    const auto sata = view->toPlainText();
    for (const char *part : {"Acme Twin",
                             "SATA",
                             "HDD",
                             "1.0 KB",
                             "Removable",
                             "No",
                             "/dev/sda1",
                             "/a & <b>literal</b>\\npath",
                             "/dev/sda2",
                             "Not mounted"})
        CHECK(sata.contains(part));
    CHECK_FALSE(sata.contains("/dev/sdb"));
    const auto beforeClick = scroll->value();
    QTest::mouseClick(QApplication::activePopupWidget(), Qt::LeftButton, Qt::NoModifier, QPoint(-10, -10));
    waitUntil([&] { return !QApplication::activePopupWidget() && a->hasFocus(); });
    CHECK(scroll->value() == beforeClick);

    openDriveInfo(a);
    welcome.setBusy(true);
    CHECK_FALSE(QApplication::activePopupWidget());
    CHECK_FALSE(a->isEnabled());
    CHECK_FALSE(b->isEnabled());
    welcome.setBusy(false);
    CHECK(a->isEnabled());
    CHECK(b->isEnabled());
    CHECK(actions == 0);
}

TEST_CASE("the welcome screen fits a drive heading and wraps a long mount path in its details") {
    auto volume = measuredVolume();
    volume.drivePath = "/dev/nvme0n1";
    volume.mountPoint = "/files with  spaces/" + std::string(320, 'x');
    const DriveInfo drive{.devicePath = volume.drivePath,
                          .model = "Fast 1000",
                          .sizeBytes = 1000204886016,
                          .vendor = "Example",
                          .transport = "nvme",
                          .rotational = false,
                          .removable = false};
    WelcomeWidget welcome;
    welcome.resize(1200, 800);
    std::vector<VolumeInfo> volumes;
    for (int partition = 1; partition <= 24; ++partition) {
        volume.devicePath = drive.devicePath + "p" + std::to_string(partition);
        volumes.push_back(volume);
    }
    welcome.populate(volumes, {drive});
    welcome.show();
    QApplication::processEvents();
    const auto title = QStringLiteral("Example Fast 1000 · 931.5 GB · NVMe · SSD");
    auto *button = driveInfoButton(welcome, title);
    auto *heading = labelWith(welcome, title);
    CHECK(heading->height() >= heading->heightForWidth(heading->width()));
    auto *view = openDriveInfo(button);
    CHECK(view->toPlainText().contains(QString::fromStdString(volume.mountPoint)));
    CHECK(view->width() <= view->screen()->availableGeometry().width());
    CHECK(view->horizontalScrollBar()->maximum() == 0);
    REQUIRE(view->hasFocus());
    QTest::keyClick(view, Qt::Key_PageDown);
    CHECK(view->verticalScrollBar()->value() > 0);
    QTest::keyClick(view, Qt::Key_Escape);
}

void OperationTest::fileSystemsBelowTheirDrive() {
    const QString mounted = tools.filePath("mounted");
    writeScript(tools.filePath("udisksctl"), "touch '" + QFile::encodeName(mounted) + "'");
    for (const char *name : {"first", "second", "moved"})
        REQUIRE(QDir(dir.path()).mkdir(name));
    // A drive with two mounted partitions and a formatted zram device. `end` is the last command.
    const auto writeLsblk = [this](const QByteArray &model, const char *secondMount, const QByteArray &end = {}) {
        const auto partition = [this](const QByteArray &name, const char *mount) {
            return "PATH=\"/dev/" + name + "\" KNAME=\"" + name
                   + "\" PKNAME=\"fake\" TYPE=\"part\" FSTYPE=\"ext4\" MOUNTPOINTS=\"" + QFile::encodeName(dir.filePath(mount))
                   + "\"\n";
        };
        writeScript(tools.filePath("lsblk"),
                    "cat <<'END'\n"
                    "PATH=\"/dev/fake\" KNAME=\"fake\" TYPE=\"disk\" SUBSYSTEMS=\"block:nvme:pci\" SIZE=\"1000204886016\" MODEL=\""
                        + model + "\"\n" + partition("fake1", "first") + partition("fake2", secondMount)
                        + "PATH=\"/dev/zram9\" KNAME=\"zram9\" TYPE=\"disk\" SUBSYSTEMS=\"block\" FSTYPE=\"ext4\" SIZE=\"1024\"\n"
                          "END\n" + end);
    };
    writeLsblk("R&D <b>SSD</b>", "second");
    const ScopedEnv path("PATH", QFile::encodeName(tools.path()) + ':' + qgetenv("PATH"));

    MainWindow opened;
    opened.show();
    const WelcomeWidget &welcome = *opened.welcomeWidget_;
    const auto checkDrive = [&](const QString &title, const QString &secondMount) {
        auto *heading = labelWith(welcome, title);
        REQUIRE(heading);
        CHECK(heading->textFormat() == Qt::PlainText);
        CHECK(heading->focusPolicy() == Qt::NoFocus);
        CHECK(buttonIn(heading, "/dev/fake1"));
        CHECK(buttonIn(heading, "/dev/fake2"));
        CHECK_FALSE(buttonIn(heading, "/dev/zram9"));
        CHECK(buttonIn(labelWith(welcome, "Other File Systems"), "/dev/zram9"));
        CHECK_FALSE(labelWith(welcome, "/dev/zram9 · 1.0 KB"));
        QTest::mouseClick(heading, Qt::LeftButton);
        auto *view = openDriveInfo(driveInfoButton(welcome, title));
        CHECK(view->toPlainText().contains(dir.filePath(secondMount)));
        CHECK(view->toPlainText().contains(title.section(" · ", 0, 0)));
        QTest::keyClick(view, Qt::Key_Escape);
        CHECK_FALSE(QApplication::activePopupWidget());
        CHECK(opened.isVisible());
        CHECK_FALSE(opened.operationActive());
    };
    const auto checkScan = [&](const QString &device, const QString &directory) {
        auto *button = fileSystemButton(welcome, device);
        REQUIRE(button);
        button->click();
        CHECK(opened.lastScanPath_ == dir.filePath(directory));
        waitUntil([&] { return !opened.operationActive(); });
        CHECK(opened.currentRoot_.valid());
    };
    checkDrive("R&D <b>SSD</b> · 931.5 GB", "second");
    checkScan("/dev/fake1", "first");

    // Overview reads the drives and mount points again.
    writeLsblk("Replaced", "moved");
    opened.onOverview();
    checkDrive("Replaced · 931.5 GB", "moved");
    CHECK_FALSE(labelWith(welcome, "R&D <b>SSD</b> · 931.5 GB"));
    checkScan("/dev/fake2", "moved");
    CHECK_FALSE(QFile::exists(mounted));

    // The mounted filesystems keep their scan targets, although the fake lsblk does not report them.
    QObject::disconnect(&welcome, &WelcomeWidget::scanRequested, &opened, nullptr); // these are real, large filesystems
    QString requested;
    QObject::connect(&welcome, &WelcomeWidget::scanRequested, &welcome, [&](const QString &target) { requested = target; });
    const auto checkMounted = [&] {
        for (const auto &mount : opened.fileSystems_.mounts()) {
            if (mount.kind != FileSystemType::Real || mount.mountPoint.find("/.zfs/snapshot/") != std::string::npos) continue;
            CAPTURE(mount.device);
            const VolumeInfo *volume = opened.fileSystems_.findVolumeByDevice(mount.device);
            REQUIRE(volume);
            auto *button = fileSystemButton(welcome, QString::fromStdString(mount.device));
            REQUIRE(button);
            CHECK(button->isEnabled());
            requested.clear();
            button->click();
            CHECK_FALSE(requested.isEmpty());
            CHECK(requested == QString::fromStdString(volume->mountPoint));
        }
    };
    opened.onOverview();
    checkDrive("Replaced · 931.5 GB", "moved");
    checkMounted();

    // Without hardware information they are listed alone.
    writeLsblk("Replaced", "moved", "exit 1");
    opened.onOverview(); // back to the results
    opened.onOverview();
    CHECK_FALSE(labelWith(welcome, "Replaced · 931.5 GB"));
    CHECK_FALSE(labelWith(welcome, "Other File Systems"));
    CHECK_FALSE(QApplication::activeModalWidget());
    checkMounted();
}

TEST_CASE("the welcome screen lists filesystems below their drive and scans the selected one") {
    OperationTest().fileSystemsBelowTheirDrive();
}

namespace {

// Replaces lsblk. The fake udisksctl can change what it reports. No other program is found, so nothing is ever mounted.
struct FakeStorage {
    const QTemporaryDir &tools;
    ScopedEnv path{"PATH", QFile::encodeName(tools.path())};

    FakeStorage(const QTemporaryDir &directory, const QByteArray &devices)
        : tools(directory) {
        writeFile(tools.filePath("devices"), devices);
        writeScript(tools.filePath("lsblk"), "PATH=/usr/bin:/bin\ncat " + quoted("devices"));
    }

    QByteArray quoted(const QString &name) const { return "'" + QFile::encodeName(tools.filePath(name)) + "'"; }

    // Mounted unless `mountPoint` is empty.
    static QByteArray device(const QString &mountPoint = {}) {
        return "PATH=\"/dev/fake2\" KNAME=\"fake2\" PKNAME=\"fake\" TYPE=\"part\" FSTYPE=\"ext4\" MOUNTPOINTS=\""
               + QFile::encodeName(mountPoint) + "\"\n";
    }

    void onMount(const QByteArray &devices, const QByteArray &end) const {
        writeFile(tools.filePath("changed"), devices);
        writeScript(tools.filePath("udisksctl"),
                    "PATH=/usr/bin:/bin\necho \"$*\" >> " + quoted("calls") + "\ncp " + quoted("changed") + ' '
                        + quoted("devices") + '\n' + end);
    }
};

QPushButton *buttonWithText(const QWidget &parent, const QString &text) {
    for (auto *button : parent.findChildren<QPushButton *>())
        if (button->text() == text) return button;
    return nullptr;
}

} // namespace

TEST_CASE("ZFS discovery lists backing drives together and forgets them on a failed refresh") {
    QTemporaryDir tools;
    REQUIRE(tools.isValid());
    const ScopedEnv path("PATH", QFile::encodeName(tools.path()));
    const auto calls = tools.filePath("calls");
    const auto status = tools.filePath("status");
    writeScript(tools.filePath("zpool"),
                "echo \"$*\" >> '" + QFile::encodeName(calls) + "'\n/bin/cat '" + QFile::encodeName(status) + "'");
    // With -LP OpenZFS can omit type and state on a leaf when its resolved name differs from the stored path.
    writeFile(status, R"({
        "pools":{"tank":{"name":"tank","state":"ONLINE",
          "vdevs":{"tank":{"vdev_type":"root","state":"ONLINE","vdevs":{
            "mirror-0":{"vdev_type":"mirror","state":"ONLINE","vdevs":{
              "/dev/a1":{"name":"/dev/a1"},
              "/dev/b":{"name":"/dev/b","vdev_type":"disk","state":"ONLINE","path":"/dev/disk/by-id/other"}
            }}
          }}},
          "spares":{"/dev/c":{"name":"/dev/c","state":"AVAIL"}},
          "l2cache":{"/dev/d":{"name":"/dev/d","state":"ONLINE"}}
        }}
    })");
    const std::string devices =
        "PATH=\"/dev/a1\" TYPE=\"part\" PKNAME=\"a\" FSTYPE=\"zfs_member\" LABEL=\"tank\"\n"
        "PATH=\"/dev/a2\" TYPE=\"part\" PKNAME=\"a\" FSTYPE=\"ext4\" MOUNTPOINTS=\"/ordinary\"\n"
        "PATH=\"/dev/a\" TYPE=\"disk\" KNAME=\"a\" SUBSYSTEMS=\"block:scsi:pci\" MODEL=\"Twin\"\n"
        "PATH=\"/dev/b\" TYPE=\"disk\" KNAME=\"b\" SUBSYSTEMS=\"block:scsi:pci\" MODEL=\"Twin\" FSTYPE=\"zfs_member\"\n"
        "PATH=\"/dev/c\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n"
        "PATH=\"/dev/d\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n";
    std::vector<MountInfo> mounts = {
        {.device = "tank@auto", .mountPoint = "/tank/.zfs/snapshot/auto", .fsType = "zfs", .kind = FileSystemType::Real},
        {.device = "server:/share", .mountPoint = "/share", .fsType = "nfs", .kind = FileSystemType::Network}};
    WelcomeWidget welcome;
    welcome.resize(800, 280);
    std::vector<DriveInfo> drives;
    const auto refresh = [&] {
        std::istringstream rows(devices);
        const auto volumes = mountdetail::mergeVolumes(mounts, rows, drives, {}, readZfsPools);
        welcome.populate(volumes, drives);
        QApplication::processEvents();
    };
    refresh();
    CHECK_FALSE(QFile::exists(calls));
    mounts.push_back({.device = "tank/data", .mountPoint = "/data", .fsType = "zfs", .kind = FileSystemType::Real});
    mounts.push_back({.device = "tank/home", .mountPoint = "/home", .fsType = "zfs", .kind = FileSystemType::Real});
    int actions = 0;
    QObject::connect(&welcome, &WelcomeWidget::scanRequested, [&] { ++actions; });
    QObject::connect(&welcome, &WelcomeWidget::mountAndScanRequested, [&] { ++actions; });
    welcome.show();
    refresh();
    CHECK(readFile(calls) == "status -j -P -L\n");
    const auto title = QStringLiteral("ZFS pool · tank · 2 drives");
    auto *heading = labelWith(welcome, title);
    REQUIRE(heading);
    CHECK(heading->focusPolicy() == Qt::NoFocus);
    QTest::mouseClick(heading, Qt::LeftButton);
    CHECK(buttonIn(heading, "tank/home"));
    CHECK(buttonIn(heading, "tank/data"));
    CHECK_FALSE(buttonIn(heading, "/dev/a2"));
    CHECK(buttonIn(labelWith(welcome, "Twin · /dev/a"), "/dev/a2"));
    CHECK(buttonIn(labelWith(welcome, "Network Locations"), "server:/share"));
    CHECK_FALSE(fileSystemButton(welcome, "/dev/a1"));
    const auto *member = driveInfoButton(welcome, "Twin · /dev/b")->parentWidget();
    CHECK(labelWith(*member, "Member of ZFS pool tank"));
    CHECK_FALSE(labelWith(*member, "No recognized filesystem"));
    CHECK_FALSE(member->findChild<QPushButton *>());

    auto *info = driveInfoButton(welcome, title);
    CHECK(info->accessibleName().contains("Pool information"));
    auto *scroll = welcome.findChild<QScrollArea *>()->verticalScrollBar();
    info->setFocus();
    const auto position = scroll->value();
    auto *view = openDriveInfo(info);
    const auto details = view->toPlainText();
    for (const auto *part : {"/dev/a", "/dev/b", "Twin", "tank/home", "/home", "tank/data", "/data"})
        CHECK(details.contains(part));
    for (const auto *absent : {"/dev/c", "/dev/d", "/ordinary"})
        CHECK_FALSE(details.contains(absent));
    QTest::keyClick(view, Qt::Key_Escape);
    waitUntil([&] { return !QApplication::activePopupWidget() && info->hasFocus(); });
    CHECK(scroll->value() == position);
    openDriveInfo(info, Qt::Key_Space);
    QTest::mouseClick(QApplication::activePopupWidget(), Qt::LeftButton, Qt::NoModifier, QPoint(-10, -10));
    waitUntil([&] { return !QApplication::activePopupWidget() && info->hasFocus(); });
    CHECK(scroll->value() == position);
    CHECK(actions == 0);

    writeFile(status, R"({"pools":{"tank":{"name":"tank","state":"DEGRADED","vdevs":{
        "raidz1-0":{"vdevs":{"a":{"name":"/dev/a1","state":"ONLINE"},
                             "b":{"name":"/dev/b","state":"UNAVAIL"},
                             "c":{"name":"/dev/c","vdev_type":"file","state":"ONLINE"}}}
    }}}})");
    refresh();
    CHECK_FALSE(labelWith(welcome, title));
    info = driveInfoButton(welcome, "ZFS pool · tank");
    view = openDriveInfo(info);
    CHECK(view->toPlainText().contains("Known backing drives"));
    CHECK(view->toPlainText().contains("/dev/a"));
    CHECK_FALSE(view->toPlainText().contains("/dev/b"));
    CHECK_FALSE(view->toPlainText().contains("/dev/c"));
    writeFile(status, "truncated {");
    refresh();
    CHECK_FALSE(QApplication::activePopupWidget());
    CHECK_FALSE(labelWith(welcome, "Member of ZFS pool tank"));
    info = driveInfoButton(welcome, "ZFS pool · tank");
    CHECK(openDriveInfo(info)->toPlainText().contains("Backing drives unknown"));
    QTest::keyClick(QApplication::activePopupWidget(), Qt::Key_Escape);
    CHECK(actions == 0);
    auto *entry = buttonIn(labelWith(welcome, "ZFS pool · tank"), "tank/data");
    REQUIRE(entry);
    entry->click();
    CHECK(actions == 1);
}

TEST_CASE("ZFS discovery discards failed, oversized and stalled command output") {
    QTemporaryDir tools;
    REQUIRE(tools.isValid());
    const ScopedEnv path("PATH", QFile::encodeName(tools.path()));
    const QByteArray output = R"(echo '{"pools":{"tank":{"name":"tank","state":"ONLINE","vdevs":{"a":{"name":"/dev/a"}}}}}')";
    QByteArray end;
    SUBCASE("nonzero exit") {
        end = "exit 1";
    }
    SUBCASE("oversized JSON with trailing whitespace") {
        end = "printf '%2097152s' ' '";
    }
    SUBCASE("timeout") {
        end = "exec /bin/sleep 5";
    }
    writeScript(tools.filePath("zpool"), output + '\n' + end);
    QElapsedTimer timer;
    timer.start();
    CHECK(readZfsPools().empty());
    CHECK(timer.elapsed() < 2000);
}

TEST_CASE("the welcome screen points both drives of a shared Btrfs filesystem to Other File Systems") {
    QTemporaryDir tools;
    REQUIRE(tools.isValid());
    const FakeStorage storage(
        tools,
        "PATH=\"/dev/fakeA1\" PKNAME=\"fakeA\" TYPE=\"part\" FSTYPE=\"btrfs\" UUID=\"pool\" MOUNTPOINTS=\"/data\"\n"
        "PATH=\"/dev/fakeA\" KNAME=\"fakeA\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n"
        "PATH=\"/dev/fakeB\" KNAME=\"fakeB\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"btrfs\" UUID=\"pool\"\n"
        "PATH=\"/dev/fakeC\" KNAME=\"fakeC\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n");
    FileSystems fs;
    fs.refresh();
    WelcomeWidget welcome;
    welcome.populate(fs.volumes(), fs.drives());
    for (const char *name : {"/dev/fakeA", "/dev/fakeB"}) {
        CAPTURE(name);
        const auto *section = driveInfoButton(welcome, name)->parentWidget();
        CHECK(labelWith(*section, "Filesystem listed under Other File Systems"));
        CHECK_FALSE(labelWith(*section, "No recognized filesystem"));
        CHECK_FALSE(section->findChild<QPushButton *>());
    }
    CHECK(labelWith(*driveInfoButton(welcome, "/dev/fakeC")->parentWidget(), "No recognized filesystem"));
    auto *entry = buttonIn(labelWith(welcome, "Other File Systems"), "/dev/fakeA1");
    REQUIRE(entry);
    QStringList scans;
    QObject::connect(&welcome, &WelcomeWidget::scanRequested, [&](const QString &path) { scans << path; });
    entry->click();
    CHECK(scans == QStringList{"/data"});
}

TEST_CASE("welcome discovery retries with the old columns only when lsblk fails") {
    QTemporaryDir tools;
    REQUIRE(tools.isValid());
    const FakeStorage storage(tools, "PATH=\"/dev/fake\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" MODEL=\"Backup\"\n");
    bool retry = false;
    QByteArray onExtended;
    SUBCASE("a successful result with missing attributes") {}
    SUBCASE("an unsupported column") {
        retry = true;
        onExtended = "echo 'PATH=\"/dev/discard\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"'; exit 1";
    }
    writeScript(tools.filePath("lsblk"),
                "echo \"$*\" >> " + storage.quoted("args") + "\n"
                "case \"$*\" in *VENDOR*TRAN*ROTA*) " + onExtended + " ;; esac\n"
                "PATH=/usr/bin:/bin\ncat " + storage.quoted("devices"));
    FileSystems fs;
    fs.refresh();
    const auto args = readFile(tools.filePath("args")).trimmed().split('\n');
    REQUIRE(args.size() == (retry ? 2 : 1));
    CHECK(args.first().contains("VENDOR,TRAN,ROTA"));
    if (retry) CHECK(args.first() == args.last() + ",VENDOR,TRAN,ROTA");
    REQUIRE(fs.drives().size() == 1);
    CHECK(fs.drives().front().devicePath == "/dev/fake");
    CHECK(fs.drives().front().model == "Backup");
    CHECK_FALSE(fs.drives().front().rotational.has_value());
}

void OperationTest::encryptedLogicalVolume() {
    const QByteArray disk =
        "PATH=\"/dev/fake\" KNAME=\"fake\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" MODEL=\"Disk\"\n"
        "PATH=\"/dev/fake1\" KNAME=\"fake1\" PKNAME=\"fake\" TYPE=\"part\" FSTYPE=\"crypto_LUKS\"\n";
    const QByteArray mapping = "PATH=\"/dev/mapper/pv\" KNAME=\"dm-0\" PKNAME=\"fake1\" TYPE=\"crypt\" FSTYPE=\"LVM2_member\"\n";
    const QByteArray volume = "PATH=\"/dev/mapper/test-data\" KNAME=\"dm-1\" PKNAME=\"dm-0\" TYPE=\"lvm\" FSTYPE=\"ext4\"";
    const auto mountPoint = dir.filePath("dir");
    const QByteArray mounted = volume + " MOUNTPOINTS=\"" + QFile::encodeName(mountPoint) + "\"\n";
    const FakeStorage storage(tools, disk + volume + '\n');
    storage.onMount(disk + mounted, "exit 0");
    // Supply the mapper UUID from the fixture, independent of the host's dm-0.
    REQUIRE(QDir(tools.path()).mkpath("dm-0/dm"));
    writeFile(tools.filePath("dm-0/dm/uuid"), "CRYPT-LUKS2-test-pv\n");
    std::istringstream rows((disk + mapping + volume).toStdString());
    std::vector<DriveInfo> drives;
    const auto volumes = mountdetail::mergeVolumes({}, rows, drives, tools.path().toStdString());
    MainWindow opened(nullptr, false);
    opened.welcomeWidget_->populate(volumes, drives);
    opened.show();
    const auto &welcome = *opened.welcomeWidget_;
    const auto device = QStringLiteral("/dev/mapper/test-data");
    auto *entry = buttonIn(labelWith(welcome, "Disk"), device);
    REQUIRE(entry);
    CHECK(entry->text().contains("\nEncrypted · LVM\n"));
    CHECK(entry->accessibleDescription().contains("Encrypted · LVM"));
    CHECK(entry->accessibleDescription().contains("Mount and scan"));
    CHECK_FALSE(fileSystemButton(welcome, "/dev/fake1"));
    CHECK_FALSE(fileSystemButton(welcome, "/dev/mapper/pv"));
    CHECK_FALSE(QFile::exists(tools.filePath("calls")));
    QTest::keyClick(entry, Qt::Key_Return);
    waitUntil([&] { return !opened.operationActive(); });
    CHECK(opened.lastScanPath_ == mountPoint);
    REQUIRE(opened.currentRoot_.valid());

    // The next refresh cannot see the encrypted parent. The logical volume is still usable.
    opened.onOverview();
    entry = buttonIn(labelWith(welcome, "Other File Systems"), device);
    REQUIRE(entry);
    CHECK(entry->text().contains("\nLVM\n"));
    CHECK_FALSE(entry->text().contains("Encrypted"));
    CHECK(entry->accessibleDescription().contains("LVM"));
    CHECK_FALSE(entry->accessibleDescription().contains("Encrypted"));
    CHECK(entry->accessibleDescription().contains(mountPoint));
    QTest::keyClick(entry, Qt::Key_Space);
    waitUntil([&] { return !opened.operationActive(); });
    CHECK(opened.lastScanPath_ == mountPoint);
    CHECK(opened.isGraphPageVisible());
    CHECK(readFile(tools.filePath("calls")) == "mount -b /dev/mapper/test-data\n");
}

TEST_CASE("the welcome screen identifies encrypted LVM storage and keeps the scan target after partial discovery") {
    OperationTest().encryptedLogicalVolume();
}

void OperationTest::mountStartsOneScan() {
    const QString mountPoint = dir.filePath("dir");
    const auto devices = [](const QString &point) {
        return "PATH=\"/dev/fake\" KNAME=\"fake\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:usb\" MODEL=\"Disk\" TRAN=\"usb\"\n"
               + FakeStorage::device(point);
    };
    const FakeStorage storage(tools, devices({}));
    storage.onMount(devices(mountPoint), "exit 0");
    AppSettings settings;
    clearRecentDirectories(settings);
    window.onOverview();
    const WelcomeWidget &welcome = *window.welcomeWidget_;
    auto *entry = fileSystemButton(welcome, "/dev/fake2");
    REQUIRE(entry);
    const auto operation = window.opGeneration_;
    QTest::keyClick(entry, Qt::Key_Return);

    CHECK(window.activeOp_ == Operation::Mount);
    const auto *status = labelWith(welcome, "Mounting /dev/fake2...");
    REQUIRE(status);
    CHECK(status->isVisible());
    CHECK_FALSE(welcome.findChild<QScrollArea *>()->isAncestorOf(status)); // it can't be scrolled away
    CHECK_FALSE(window.toolbar_->isEnabled());
    for (const auto *button : welcome.findChildren<QPushButton *>())
        CHECK_FALSE(button->isEnabled());
    CHECK_FALSE(driveInfoButton(welcome, "Disk · USB")->isEnabled());

    finishOperation();
    CHECK(readFile(tools.filePath("calls")) == "mount -b /dev/fake2\n");
    CHECK(window.opGeneration_ == operation + 2); // the mount and one scan
    CHECK(window.lastScanPath_ == mountPoint);
    REQUIRE(window.currentRoot_.valid());
    CHECK(window.pathForEntry(window.currentRoot_) == mountPoint);
    CHECK(window.isGraphPageVisible());
    CHECK(window.toolbar_->isEnabled());
    CHECK_FALSE(status->isVisible());
    CHECK_FALSE(window.findChild<QMessageBox *>());
    CHECK(recentDirectories(settings) == QStringList{mountPoint});
    window.onOverview();
    auto *view = openDriveInfo(driveInfoButton(welcome, "Disk · USB"));
    CHECK(view->toPlainText().contains(mountPoint));
    CHECK_FALSE(view->toPlainText().contains("Not mounted"));
    QTest::keyClick(view, Qt::Key_Escape);
    CHECK(readFile(tools.filePath("calls")) == "mount -b /dev/fake2\n");
}

void OperationTest::failedMountReturnsToEntry() {
    const FakeStorage storage(tools, FakeStorage::device());
    QString message;
    bool gone = false;
    SUBCASE("mount error") {
        message = "wrong <b>fs</b> type";
        storage.onMount(FakeStorage::device(), "echo '" + message.toUtf8() + "' >&2; exit 1");
    }
    SUBCASE("dismissed authorization") {
        message =
            "Error mounting /dev/fake2: GDBus.Error:org.freedesktop.UDisks2.Error.NotAuthorizedDismissed: "
            "Not authorized to perform operation";
        storage.onMount(FakeStorage::device(), "echo '" + message.toUtf8() + "' >&2; exit 1");
    }
    SUBCASE("udisksctl is missing") {}
    SUBCASE("unresolved mount point") {
        message = "Mounted /dev/fake2, but no mount point could be resolved.";
        storage.onMount(FakeStorage::device(), "exit 0");
    }
    SUBCASE("the device disappears before it is mounted") {
        gone = true;
        message = "no such device";
        storage.onMount("\n", "echo '" + message.toUtf8() + "' >&2; exit 1");
    }
    SUBCASE("the device disappears after it was mounted") {
        gone = true;
        message = "Mounted /dev/fake2, but no mount point could be resolved.";
        storage.onMount("\n", "exit 0");
    }
    AppSettings settings;
    const QStringList history = recentDirectories(settings);
    const EntryRef root = window.currentRoot_;
    const auto document = window.scanInfo_.documentGeneration;
    const auto operation = window.opGeneration_;
    window.onOverview();
    const WelcomeWidget &welcome = *window.welcomeWidget_;
    const QPointer<QPushButton> entry = fileSystemButton(welcome, "/dev/fake2");
    REQUIRE(entry);
    entry->setFocus();
    entry->click();
    finishOperation();

    const QPointer<QMessageBox> box = window.findChild<QMessageBox *>();
    REQUIRE(box);
    CHECK(box->windowTitle() == "Mount Failed");
    CHECK(box->textFormat() == Qt::PlainText);
    if (message.isEmpty())
        CHECK_FALSE(box->text().isEmpty()); // Qt words it
    else
        CHECK(box->text() == message);
    QTest::keyClick(box, Qt::Key_Escape);
    waitUntil([&] { return box.isNull(); });
    CHECK(entry.isNull()); // the list was refreshed
    auto *target = gone ? buttonWithText(welcome, "Home") : fileSystemButton(welcome, "/dev/fake2");
    REQUIRE(target);
    CHECK(target->isEnabled());
    CHECK(window.focusWidget() == target);

    CHECK(window.opGeneration_ == operation + 1); // no scan
    CHECK(window.scanThread_ == nullptr);
    CHECK(window.currentRoot_ == root);
    CHECK(window.scanInfo_.documentGeneration == document);
    CHECK(recentDirectories(settings) == history);
    CHECK(window.overviewAction_->text() == "Back");
    window.onOverview();
    CHECK(window.isGraphPageVisible());
}

void OperationTest::endedScanReturnsToEntry() {
    const QString target = dir.filePath("dir");
    const FakeStorage storage(tools, FakeStorage::device(target));
    const ScopedEnv home("HOME", QFile::encodeName(target)); // Home scans it
    AppSettings settings;
    clearRecentDirectories(settings);
    std::function<QPushButton *()> find;
    const WelcomeWidget &welcome = *window.welcomeWidget_;
    SUBCASE("filesystem") {
        find = [&] {
            return fileSystemButton(welcome, "/dev/fake2");
        };
    }
    SUBCASE("quick action") {
        find = [&] {
            return buttonWithText(welcome, "Home");
        };
    }
    SUBCASE("recent directory") {
        qputenv("HOME", QFile::encodeName(tools.path())); // the home directory is not listed
        addRecentDirectory(settings, target);
        find = [&] {
            return buttonWithText(welcome, "Recents");
        };
    }
    const QStringList history = recentDirectories(settings);
    window.onOverview();
    for (const bool stop : {true, false}) {
        CAPTURE(stop);
        if (!stop && ::geteuid() == 0) break; // root can read it
        if (!stop) REQUIRE(QFile::setPermissions(target, {}));
        auto *entry = find();
        REQUIRE(entry);
        bool failed = false;
        QTimer timer;
        QObject::connect(&timer, &QTimer::timeout, &window, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box) return;
            failed = box->windowTitle() == "Scan Failed";
            box->close();
        });
        timer.start(10);
        window.activateWindow();
        buttonWithText(welcome, "Root")->setFocus(); // an assistive tool activates an entry without focusing it
        if (auto *menu = entry->menu()) {
            REQUIRE(menu->actions().size() == 1);
            menu->actions().first()->trigger();
        } else {
            entry->click();
        }
        REQUIRE(window.activeOp_ == Operation::Scan);
        CHECK(window.lastScanPath_ == target);
        REQUIRE(window.scanThread_->wait(5000));
        if (stop) window.onStopScan();
        waitUntil([&] { return !window.operationActive() && (stop || failed); });
        CHECK(failed != stop);
        CHECK_FALSE(window.currentRoot_.valid());
        CHECK_FALSE(window.isGraphPageVisible());
        CHECK(find()->isEnabled());
        CHECK(window.focusWidget() == find());
        CHECK(recentDirectories(settings) == history);
    }
    QFile::setPermissions(target, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

void OperationTest::entryMissingDuringScan() {
    const QString target = dir.filePath("missing"); // so the scan fails
    const FakeStorage storage(tools, FakeStorage::device(target));
    const WelcomeWidget &welcome = *window.welcomeWidget_;
    window.onOverview();
    fileSystemButton(welcome, "/dev/fake2")->click();
    REQUIRE(window.activeOp_ == Operation::Scan);

    // Overview can refresh the list while the scan runs.
    writeFile(tools.filePath("devices"), "\n");
    window.onOverview();
    CHECK_FALSE(fileSystemButton(welcome, "/dev/fake2"));
    writeFile(tools.filePath("devices"), FakeStorage::device(target));

    CHECK(finishWithMessage() == "Scan Failed");
    auto *entry = fileSystemButton(welcome, "/dev/fake2");
    REQUIRE(entry);
    CHECK(window.focusWidget() == entry);
}

void OperationTest::scanAfterMountReturnsToEntry() {
    const QString target = dir.filePath("missing"); // so the scan fails
    const FakeStorage storage(tools, FakeStorage::device());
    storage.onMount(FakeStorage::device(target), "exit 0");
    const WelcomeWidget &welcome = *window.welcomeWidget_;
    window.onOverview();
    fileSystemButton(welcome, "/dev/fake2")->click();
    CHECK(finishWithMessage() == "Scan Failed");
    CHECK(window.lastScanPath_ == target);
    auto *entry = fileSystemButton(welcome, "/dev/fake2");
    REQUIRE(entry);
    CHECK(window.focusWidget() == entry);
}

void OperationTest::rescanForgetsEarlierEntry() {
    const FakeStorage storage(tools, FakeStorage::device());
    storage.onMount(FakeStorage::device(), "exit 1");
    const WelcomeWidget &welcome = *window.welcomeWidget_;
    window.onOverview();
    fileSystemButton(welcome, "/dev/fake2")->click();
    CHECK(finishWithMessage() == "Mount Failed");
    window.onOverview(); // Back
    window.rescanAction_->trigger();
    REQUIRE(window.activeOp_ == Operation::Scan);
    REQUIRE(window.scanThread_->wait(5000));
    window.onStopScan();
    finishOperation();
    CHECK(window.focusWidget() == buttonWithText(welcome, "Home"));
}

void OperationTest::failedOpenReturnsToWelcome() {
    const QString path = savedFile();
    window.onOverview();
    const WelcomeWidget &welcome = *window.welcomeWidget_;
    const auto operation = window.opGeneration_;
    for (const char *text : {"Other Directory...", "Saved Scan…"}) {
        CAPTURE(text);
        auto *button = buttonWithText(welcome, text);
        REQUIRE(button);
        bool shown = false;
        QTimer timer;
        QObject::connect(&timer, &QTimer::timeout, &window, [&] {
            auto *files = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
            if (!files) return;
            shown = true;
            files->reject();
        });
        timer.start(10);
        button->setFocus();
        button->click();
        CHECK(shown);
        CHECK(window.focusWidget() == button);
        CHECK(window.opGeneration_ == operation);
    }

    // The last one stays the initiator.
    const auto *button = buttonWithText(welcome, "Saved Scan…");
    window.openSavedScan(path);
    window.loadWorker_.join();
    press(*jobProgress(), "Stop");
    finishOperation();
    CHECK_FALSE(window.findChild<QMessageBox *>());
    CHECK(button->isEnabled());
    CHECK(window.focusWidget() == button);

    window.openSavedScan(dir.filePath("file"));
    finishOperation();
    const QPointer<QMessageBox> box = window.findChild<QMessageBox *>();
    REQUIRE(box);
    QTest::keyClick(box, Qt::Key_Escape);
    waitUntil([&] { return box.isNull(); });
    CHECK(window.focusWidget() == button);
    window.onOverview();
    CHECK(window.isGraphPageVisible());
}

TEST_CASE("selecting an unmounted filesystem mounts it and scans its mount point once") {
    OperationTest().mountStartsOneScan();
}

TEST_CASE("a failed mount scans nothing and returns to the refreshed entry") {
    OperationTest().failedMountReturnsToEntry();
}

TEST_CASE("a stopped or failed scan returns to the entry that started it and leaves the history unchanged") {
    OperationTest().endedScanReturnsToEntry();
}

TEST_CASE("a failed scan returns to its entry although a refresh missed the device meanwhile") {
    OperationTest().entryMissingDuringScan();
}

TEST_CASE("a failed scan after a mount returns to the entry that was mounted") {
    OperationTest().scanAfterMountReturnsToEntry();
}

TEST_CASE("a stopped rescan does not return to the entry of an earlier action") {
    OperationTest().rescanForgetsEarlierEntry();
}

TEST_CASE("the welcome screen keeps the focus when a dialog is cancelled or a saved scan is not opened") {
    OperationTest().failedOpenReturnsToWelcome();
}

TEST_CASE("the welcome screen finds the entry that started an action after a refresh") {
    std::vector<VolumeInfo> volumes(30, measuredVolume());
    for (size_t i = 0; i < volumes.size(); ++i)
        volumes[i].devicePath = "/dev/test" + std::to_string(i);
    for (const char *mountPoint : {"/first", "/second"}) {
        volumes.push_back({.devicePath = "server:/share",
                           .mountPoint = mountPoint,
                           .fsType = "nfs",
                           .kind = FileSystemType::Network,
                           .mounted = true});
    }
    WelcomeWidget welcome;
    welcome.resize(800, 400);
    welcome.show();
    const auto entryAt = [&](const QString &mountPoint) -> QPushButton * {
        for (auto *button : welcome.findChildren<QPushButton *>())
            if (button->text().split('\n').contains(mountPoint)) return button;
        return nullptr;
    };
    for (const char *mountPoint : {"/first", "/second"}) {
        CAPTURE(mountPoint);
        welcome.populate(volumes, {});
        entryAt(mountPoint)->click();
        welcome.populate(volumes, {});
        welcome.focusInitiator();
        auto *entry = entryAt(mountPoint);
        CHECK(welcome.focusWidget() == entry);
        QTest::qWait(50);
        CHECK(entry->visibleRegion().boundingRect() == entry->rect());
    }

    // It is remounted elsewhere, and then gone.
    volumes.pop_back();
    welcome.populate(volumes, {});
    welcome.focusInitiator();
    CHECK(welcome.focusWidget() == entryAt("/first"));
    volumes.pop_back();
    welcome.populate(volumes, {});
    welcome.focusInitiator();
    CHECK(welcome.focusWidget() == buttonWithText(welcome, "Home"));
}

#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
TEST_CASE("the welcome screen announces each status once, when it is shown") {
    static QStringList announced;
    announced.clear();
    WelcomeWidget welcome;
    welcome.show();
    const bool active = QAccessible::isActive();
    QAccessible::setActive(true);
    const auto previous = QAccessible::installUpdateHandler([](QAccessibleEvent *event) {
        if (event->type() != QAccessible::Announcement) return;
        const auto message = static_cast<QAccessibleAnnouncementEvent *>(event)->message();
        const auto *label = qobject_cast<QLabel *>(event->object());
        announced << (label && label->isVisible() && label->text() == message ? message : "not shown: " + message);
    });
    welcome.setBusy(true);
    welcome.setBusy(true, "Mounting /dev/test...");
    welcome.populate({}, {});
    welcome.refreshRecentDirectories();
    welcome.setBusy(false);
    CHECK(announced == QStringList{"Mounting /dev/test..."});
    welcome.setBusy(true, "Mounting /dev/test...");
    CHECK(announced.size() == 2);
    welcome.setBusy(false, "Ignored");
    CHECK(announced.size() == 2);
    QAccessible::installUpdateHandler(previous);
    QAccessible::setActive(active);
}
#endif

TEST_CASE("the welcome screen offers to open a saved scan") {
    WelcomeWidget welcome;
    int requests = 0;
    QObject::connect(&welcome, &WelcomeWidget::openSavedScanRequested, &welcome, [&] { ++requests; });
    press(welcome, "Saved Scan…");
    CHECK(requests == 1);
}

namespace {

struct RecentHistory {
    QTemporaryDir root;
    AppSettings settings;
    WelcomeWidget welcome;
    QStringList scans;
    QStringList paths;

    QPushButton *recents = buttonWithText(welcome, "Recents");

    RecentHistory() {
        REQUIRE(root.isValid());
        REQUIRE(recents);
        REQUIRE(recents->menu());
        clearRecentDirectories(settings);
        QObject::connect(&welcome, &WelcomeWidget::scanRequested, &welcome, [this](const QString &path) { scans << path; });
        welcome.resize(1600, 600);
        welcome.show();
        welcome.refreshRecentDirectories();
        QApplication::processEvents();
    }

    ~RecentHistory() { clearRecentDirectories(settings); }

    void add(const QString &name, bool exists = true) {
        const QString path = root.filePath(name);
        if (exists) REQUIRE(QDir().mkpath(path));
        paths.prepend(path);
        addRecentDirectory(settings, path);
        welcome.refreshRecentDirectories();
        QApplication::processEvents();
    }

    void open(auto inspect, Qt::Key key = Qt::Key_Return) {
        recents->setFocus();
        bool shown = false;
        QTimer timer;
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, [&] {
            auto *menu = recents->menu();
            shown = menu->isVisible();
            if (shown) inspect(*menu);
            menu->close();
        });
        timer.start(10);
        QTest::keyClick(recents, key);
        waitUntil([&] { return !timer.isActive(); });
        REQUIRE(shown);
    }
};

void chooseHistoryAction(const QString &text, auto open) {
    bool chosen = false;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, [&] {
        auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
        if (!menu) return;
        for (auto *action : menu->actions()) {
            if (action->text() == text) {
                chosen = true;
                menu->setActiveAction(action);
                QTest::keyClick(menu, Qt::Key_Return);
                return;
            }
        }
        menu->close();
    });
    timer.start(10);
    open();
    REQUIRE(chosen);
}

} // namespace

TEST_CASE("recent directories share one compact top row with the other quick actions") {
    for (const int width : {600, 1600}) {
        CAPTURE(width);
        RecentHistory history;
        auto &welcome = history.welcome;
        welcome.resize(width, 600);
        QApplication::processEvents();
        const auto *heading = labelWith(welcome, "Open a File System");
        REQUIRE(heading);
        const auto storagePosition = heading->pos();
        const QStringList captions{"Root", "Home", "Other Directory...", "Saved Scan…", "Recents"};
        QList<QRect> initial;
        for (const auto &caption : captions) {
            const auto *button = buttonWithText(welcome, caption);
            REQUIRE(button);
            CHECK(button->isVisible());
            CHECK(button->width() >= button->sizeHint().width());
            if (caption == "Other Directory...")
                CHECK(button->width() == button->sizeHint().width());
            else
                CHECK(button->size() == history.recents->size());
            if (!initial.isEmpty()) {
                CHECK(button->y() == initial.first().y());
                CHECK(button->x() > initial.last().right());
            }
            initial.append(button->geometry());
        }
        CHECK_FALSE(history.recents->isEnabled());
        CHECK(history.recents->menu()->isEmpty());
        for (int i = 1; i <= 8; ++i) {
            history.add(QStringLiteral("Directory %1").arg(i));
            CHECK(history.recents->isEnabled());
            CHECK(welcome.findChildren<QPushButton *>().size() == captions.size());
            CHECK(heading->pos() == storagePosition);
            QList<QRect> current;
            for (const auto &caption : captions)
                current.append(buttonWithText(welcome, caption)->geometry());
            CHECK(current == initial);
            QStringList displayed;
            for (const auto *action : history.recents->menu()->actions())
                displayed << action->data().toString();
            CHECK(displayed == history.paths);
        }

        auto *root = buttonWithText(welcome, "Root");
        root->setFocus();
        QTest::keyClick(root, Qt::Key_Return);
        for (const auto &caption : captions.mid(1)) {
            QTest::keyClick(welcome.focusWidget(), Qt::Key_Tab);
            CHECK(welcome.focusWidget() == buttonWithText(welcome, caption));
        }
        history.open([](QMenu &menu) {
            QTest::keyClick(&menu, Qt::Key_Escape);
            CHECK_FALSE(menu.isVisible());
        });
        CHECK(history.recents->hasFocus());
        QTest::mouseClick(buttonWithText(welcome, "Home"), Qt::LeftButton);
        CHECK(history.scans == QStringList{"/", QDir::homePath()});
    }
}

TEST_CASE("recent directories show absolute paths and scan the original path once") {
    RecentHistory history;
    history.add("backup/photos");
    history.add("R&D\tline\nbreak");
    history.add("work/photos");
    history.open([&](QMenu &menu) {
        const auto actions = menu.actions();
        REQUIRE(actions.size() == 3);
        CHECK(actions.first()->text().endsWith("/work/photos"));
        CHECK(actions.last()->text().endsWith("/backup/photos"));
        CHECK(actions.first()->toolTip() == history.paths.first());
        CHECK(actions.last()->toolTip() == history.paths.last());
        const auto label = history.root.filePath("R&D\\tline\\nbreak");
        CHECK(actions.at(1)->toolTip() == label);
        auto *accessible = QAccessible::queryAccessibleInterface(&menu);
        REQUIRE(accessible);
        REQUIRE(accessible->child(1));
        CHECK(accessible->child(1)->text(QAccessible::Name) == label);
        menu.setActiveAction(actions.first());
        QTest::keyClick(&menu, Qt::Key_Down);
        CHECK(menu.activeAction() == actions.at(1));
        QTest::keyClick(&menu, Qt::Key_Return);
    }, Qt::Key_Space);
    history.open([](QMenu &menu) {
        QTest::mouseClick(&menu, Qt::LeftButton, Qt::NoModifier, menu.actionGeometry(menu.actions().last()).center());
    });
    CHECK(history.scans == QStringList{history.paths.at(1), history.paths.last()});
    CHECK(recentDirectories(history.settings) == history.paths);
}

TEST_CASE("recent directories keep long paths available on keyboard focus and hover") {
    RecentHistory history;
    history.add(QString(180, 'w') + "/photos");
    history.add("another/photos");
    history.open([&](QMenu &menu) {
        CHECK(menu.width() <= menu.screen()->availableGeometry().width());
        menu.setActiveAction(menu.actions().first());
        QTest::keyClick(&menu, Qt::Key_Down);
        CHECK(menu.activeAction() == menu.actions().last());
        CHECK(menu.activeAction()->toolTip() == history.paths.last());
        CHECK(QToolTip::isVisible());
        CHECK(QToolTip::text() == history.paths.last());
        QTest::keyClick(&menu, Qt::Key_Return);
    });
    CHECK(history.scans == QStringList{history.paths.last()});
}

TEST_CASE("recent directories support remove and clear without starting scans or deleting files") {
    RecentHistory history;
    history.add("last");
    history.add("middle");
    history.add("first");
    const QString file = history.root.filePath("middle/keep.txt");
    REQUIRE(QFile(file).open(QIODevice::WriteOnly));
    history.open([&](QMenu &menu) {
        menu.setActiveAction(menu.actions().first());
        const auto pos = menu.actionGeometry(menu.actions().at(1)).center();
        chooseHistoryAction("Remove from Recent Directories",
                            [&] { QTest::mouseClick(&menu, Qt::RightButton, Qt::NoModifier, pos); });
    });
    waitUntil([&] { return history.recents->menu()->actions().size() == 2; });
    CHECK(history.recents->hasFocus());
    CHECK(recentDirectories(history.settings) == QStringList{history.paths.first(), history.paths.last()});
    history.open([](QMenu &menu) {
        menu.setActiveAction(menu.actions().last());
        chooseHistoryAction("Remove from Recent Directories", [&] { QTest::keyClick(&menu, Qt::Key_Menu); });
    });
    waitUntil([&] { return history.recents->menu()->actions().size() == 1; });
    CHECK(recentDirectories(history.settings) == QStringList{history.paths.first()});
    history.open([](QMenu &menu) {
        menu.setActiveAction(menu.actions().first());
        chooseHistoryAction("Clear Recent Directories", [&] { QTest::keyClick(&menu, Qt::Key_F10, Qt::ShiftModifier); });
    });
    waitUntil([&] { return buttonWithText(history.welcome, "Home")->hasFocus(); });
    CHECK_FALSE(history.recents->isEnabled());
    CHECK(history.recents->menu()->isEmpty());
    CHECK(recentDirectories(history.settings).isEmpty());
    CHECK(history.scans.isEmpty());
    CHECK(QFile::exists(file));
    for (const auto &path : history.paths)
        CHECK(QFileInfo(path).isDir());
}

TEST_CASE("recent directories keep a missing path until explicitly removed") {
    RecentHistory history;
    history.add("missing directory on external drive", false);
    SUBCASE("only entry") {}
    SUBCASE("one remaining entry") {
        history.add("still here");
    }
    const auto respond = [&](const QString &choice) {
        bool shown = false;
        history.open([&](QMenu &menu) {
            menu.setActiveAction(menu.actions().last());
            QTimer::singleShot(10, &history.welcome, [&] {
                auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                if (!box) return;
                shown = true;
                CHECK(box->windowTitle() == "Directory Not Found");
                if (choice.isEmpty())
                    QTest::keyClick(box, Qt::Key_Escape);
                else
                    press(*box, choice);
            });
            QTest::keyClick(&menu, Qt::Key_Return);
        });
        REQUIRE(shown);
    };
    respond({});
    CHECK(recentDirectories(history.settings) == history.paths);
    respond("Keep");
    CHECK(recentDirectories(history.settings) == history.paths);
    respond("Remove from List");
    waitUntil([&] { return history.recents->menu()->actions().size() == history.paths.size() - 1; });
    const auto *target = history.paths.size() == 1 ? buttonWithText(history.welcome, "Home") : history.recents;
    CHECK(history.welcome.focusWidget() == target);
    CHECK(recentDirectories(history.settings) == history.paths.mid(0, history.paths.size() - 1));
    CHECK(history.scans.isEmpty());
}

TEST_CASE("recent directories close on refresh and remain disabled while busy") {
    RecentHistory history;
    history.add("old");
    history.open([&](QMenu &menu) {
        history.welcome.refreshRecentDirectories();
        CHECK_FALSE(menu.isVisible());
    });
    history.open([&](QMenu &menu) {
        history.welcome.setBusy(true);
        CHECK_FALSE(menu.isVisible());
    });
    history.welcome.setOpenSavedScanBlocked("busy");
    history.add("new");
    CHECK_FALSE(history.recents->isEnabled());
    history.recents->menu()->actions().first()->trigger();
    CHECK(history.scans.isEmpty());
    history.welcome.setBusy(false);
    CHECK(history.recents->isEnabled());
    CHECK_FALSE(buttonWithText(history.welcome, "Saved Scan…")->isEnabled());
}

TEST_CASE("an opened scan replaces the live scan and is read-only until the next live scan") {
    OperationTest().openedScanReplacesLiveScan();
}

TEST_CASE("a file of another program is opened with what it contains") {
    OperationTest().openedForeignScan();
}

TEST_CASE("the first scan of a window can come from a file") {
    OperationTest().openFromEmptyWindow();
}

TEST_CASE("a failed load reports the reason and keeps the scan, its windows and the selection") {
    OperationTest().failedOpen();
}

TEST_CASE("a stopped load reports nothing and keeps the scan") {
    OperationTest().stoppedOpen();
}

TEST_CASE("a stale load result is dropped") {
    OperationTest().staleOpenResult();
}

TEST_CASE("nothing else can start during a load, also before its progress is visible") {
    OperationTest().openExcludesOtherOperations();
}

TEST_CASE("a load is refused during a removal and a mount") {
    OperationTest().openIsRefusedDuringOtherOperations();
}

TEST_CASE("the open dialog starts at home and opens only for the same scan") {
    OperationTest().openDialog();
}

TEST_CASE("an opened scan closes the menus of the previous one") {
    OperationTest().openClosesMenus();
}

void OperationTest::openWaitsForDuplicateSearches() {
    const QString path = savedFile();
    const auto operation = window.opGeneration_;
    const auto searchWindow = [&] {
        window.openDuplicates(folder);
        DuplicatesWindow *newest = nullptr;
        for (QWidget *widget : QApplication::topLevelWidgets())
            if (auto *found = qobject_cast<DuplicatesWindow *>(widget);
                found && found->isVisible() && !found->findChild<DuplicateSearch *>()->running())
                newest = found;
        REQUIRE(newest);
        press(*newest, "Start");
        REQUIRE(newest->findChild<DuplicateSearch *>()->running());
        return QPointer(newest);
    };
    const auto welcomeButton = [&] {
        for (const auto *button : window.welcomeWidget_->findChildren<QPushButton *>())
            if (button->text() == "Saved Scan…") return button;
        FAIL("Missing button");
        return static_cast<const QPushButton *>(nullptr);
    };

    // The searches count as running until their results are delivered by the event loop.
    const auto first = searchWindow();
    const auto second = searchWindow();
    CHECK_FALSE(window.openScanAction_->isEnabled());
    CHECK_FALSE(window.openScanAction_->toolTip().isEmpty());
    CHECK_FALSE(welcomeButton()->isEnabled());
    window.welcomeWidget_->refreshRecentDirectories();
    CHECK_FALSE(welcomeButton()->isEnabled());
    window.onOpenSavedScan();
    window.openSavedScan(path);
    CHECK(window.opGeneration_ == operation);
    CHECK(first->isVisible());

    first->close(); // abandons the search
    CHECK_FALSE(window.openScanAction_->isEnabled());
    window.openSavedScan(path);
    CHECK(window.opGeneration_ == operation);
    SUBCASE("until the last one has finished") {
        waitUntil([&] { return !second->findChild<DuplicateSearch *>()->running(); });
    }
    SUBCASE("until the last one was abandoned") {
        second->close();
    }
    CHECK(window.openScanAction_->isEnabled());
    CHECK(welcomeButton()->isEnabled());
    CHECK(welcomeButton()->toolTip().isEmpty());

    // And no search can start during a load.
    window.openDuplicates(folder);
    DuplicatesWindow *idle = nullptr;
    for (QWidget *widget : QApplication::topLevelWidgets())
        if (auto *found = qobject_cast<DuplicatesWindow *>(widget); found && found->isVisible()) idle = found;
    REQUIRE(idle);
    window.openSavedScan(path);
    CHECK(window.activeOp_ == Operation::Load);
    for (auto *button : idle->findChildren<QPushButton *>()) {
        if (button->text() != "Start") continue;
        CHECK_FALSE(button->isEnabled());
        button->setEnabled(true);
        button->click();
    }
    CHECK_FALSE(idle->findChild<DuplicateSearch *>()->running());
    finishOperation();
    CHECK(window.scanInfo_.origin == ScanInfo::Origin::Saved);
}

void OperationTest::importedPathsArePlainText() {
    const QString path = tools.filePath("export");
    writeFile(path, R"([1,2,{"progname":"ncdu"},[{"name":"/x/<b>photos</b>"},{"name":"<i>a  b\nc","dsize":4096}]])");
    window.openSavedScan(path);
    finishOperation();
    REQUIRE(window.scanInfo_.origin == ScanInfo::Origin::Saved);
    const QString root = "/x/<b>photos</b>";
    const auto shown = [](const QString &tip) {
        REQUIRE(Qt::mightBeRichText(tip));
        QTextDocument text;
        text.setHtml(tip);
        return text.toPlainText();
    };

    window.openCategoryStats(window.currentRoot_);
    window.openModifiedTimeHistogram(window.currentRoot_);
    int labels = 0;
    for (const QWidget *widget : QApplication::topLevelWidgets()) {
        if (!widget->isVisible() || widget == &window) continue;
        for (const auto *label : widget->findChildren<QLabel *>()) {
            if (label->text() != root) continue;
            CHECK(label->textFormat() == Qt::PlainText);
            ++labels;
        }
    }
    CHECK(labels == 2);
    CHECK(shown(window.breadcrumbPathWidget_->toolTip()) == root);
    const EntryRef entry = window.entryStore_[window.currentRoot_].firstChild;
    const QString tip = shown(entryTooltip(window.entryStore_, window.nameStore_, entry, "note <1>"));
    CHECK(tip.startsWith(root + "/<i>a  b\nc\nSize on disk: 4.0 KB\n"));
    CHECK(tip.endsWith("\nnote <1>"));
}

TEST_CASE("a scan can be opened only when no duplicate search is running, and the other way round") {
    OperationTest().openWaitsForDuplicateSearches();
}

TEST_CASE("paths from a file are never shown as markup") {
    OperationTest().importedPathsArePlainText();
}

TEST_CASE("the date filter explains the times that the scan has") {
    const auto mentionsCreation = [](bool hasCreationTimes) {
        const ModifiedRangeDialog dialog(std::nullopt, hasCreationTimes, nullptr);
        for (const auto *label : dialog.findChildren<QLabel *>())
            if (label->text().contains("creation")) return true;
        return false;
    };
    CHECK(mentionsCreation(true));
    CHECK_FALSE(mentionsCreation(false));
}

TEST_CASE("load progress names each phase and counts entries") {
    using Phase = LoadProgress::Phase;
    ScanFileProgress progress;
    progress.fileSize = 4096;
    progress.load.bytesRead = 1024;
    progress.load.entries = 12;
    JobProgress shown = describeLoad(progress);
    CHECK(shown.status == "Reading file…");
    CHECK(shown.details == "Read: 1.0 KB of 4.0 KB · Entries: 12");
    CHECK(shown.done == 1024);
    CHECK(shown.total == 4096);

    progress.load.begin(Phase::Links, 8);
    progress.load.done = 2;
    shown = describeLoad(progress);
    CHECK(shown.status == "Resolving hard links…");
    CHECK(shown.details == "Entries: 12 · Links: 2 of 8");
    CHECK(shown.done == 2);
    CHECK(shown.total == 8);

    progress.load.begin(Phase::Totals, 0);
    shown = describeLoad(progress);
    CHECK(shown.status == "Updating totals…");
    CHECK(shown.details == "Entries: 12");
    CHECK(shown.total == 0);

    progress.load.begin(Phase::Sorting, 3);
    progress.load.done = 3;
    shown = describeLoad(progress);
    CHECK(shown.status == "Sorting…");
    CHECK(shown.details == "Entries: 12 · Directories: 3 of 3");
    CHECK(shown.done == shown.total);
}

TEST_CASE("the command line accepts a directory to scan or a saved scan to open") {
    OperationTest().startupPaths();
}

TEST_CASE("closing the window during a load stops it") {
    OperationTest().closeDuringOpen();
}

TEST_CASE("a saved file gets a name from the scan and always the same suffix") {
    const int64_t time = QDateTime(QDate(2026, 12, 23), QTime(14, 5)).toSecsSinceEpoch();
    CHECK(suggestedScanFileName("/home/user", time) == "ldirstat-user-2026-12-23.json.gz");
    CHECK(suggestedScanFileName("/home/node.js/", time) == "ldirstat-node.js-2026-12-23.json.gz");
    CHECK(suggestedScanFileName("/tmp/%2", time) == "ldirstat-%2-2026-12-23.json.gz");
    CHECK(suggestedScanFileName("/", time) == "ldirstat-root-2026-12-23.json.gz");

    CHECK(withScanFileSuffix("/tmp/a.json.gz") == "/tmp/a.json.gz");
    CHECK(withScanFileSuffix("/tmp/a.JSON.GZ") == "/tmp/a.JSON.GZ");
    CHECK(withScanFileSuffix("/tmp/a.json") == "/tmp/a.json.gz");
    CHECK(withScanFileSuffix("/tmp/node.js") == "/tmp/node.js.json.gz");
}

TEST_CASE("a failed save names the file, or the directory that is full") {
    using Kind = SavedScanError::Kind;
    CHECK(saveErrorMessage("/data/a.json.gz", {}).isEmpty());
    CHECK(saveErrorMessage("/data/a.json.gz", {.kind = Kind::Cancelled}).isEmpty());
    CHECK(saveErrorMessage("/data/a.json.gz", {.kind = Kind::Io, .systemError = ENOSPC})
          == "Could not save the scan. There is not enough space in “/data”.");
    CHECK(saveErrorMessage("/data/%2.json.gz", {.kind = Kind::Io, .systemError = EIO})
          == "Could not save the scan to “/data/%2.json.gz”. Input/output error");
    CHECK(saveErrorMessage("/data/a.json.gz", {.kind = Kind::Damaged}).contains("contradictory data"));
}

TEST_CASE("a scan file is private while it is written and replaces the previous one only when it is complete") {
    const QTemporaryDir dir;
    const QString path = dir.filePath("scan.json.gz");
    writeFile(path, "previous");
    REQUIRE(::chmod(QFile::encodeName(path).constData(), 0644) == 0);
    SavedScanError result;
    SystemCallHooks failures;
    bool stopped = false;
    QString expected;
    const QString full = "Could not save the scan. There is not enough space in “" + dir.path() + "”.";
    SUBCASE("complete") {}
    SUBCASE("stopped after the last write") {
        stopped = true;
    }
    SUBCASE("full disk during a write") {
        result = {.kind = SavedScanError::Kind::Io, .systemError = ENOSPC};
        expected = full;
    }
    SUBCASE("full disk during the sync") {
        failures.fsync = [] {
            return ENOSPC;
        };
        expected = full;
    }
    SUBCASE("full disk during the replacement") {
        failures.rename = [] {
            return ENOSPC;
        };
        expected = full;
    }
    SUBCASE("a filesystem that cannot sync") {
        failures.fsync = [] {
            return EINVAL;
        };
    }
    const bool complete = !stopped && expected.isEmpty();
    const ScopedHooks scoped(failures);
    const QString message = writeScanFile({.path = path, .replace = true}, [&](int fd) {
        struct stat st{};
        CHECK(::fstat(fd, &st) == 0);
        CHECK((st.st_mode & 07777) == 0600);
        CHECK(::write(fd, "new", 3) == 3);
        CHECK(readFile(path) == "previous");
        return result;
    }, [&] { return !stopped; });
    CHECK(message == expected);
    CHECK(readFile(path) == (complete ? "new" : "previous"));
    CHECK(fileMode(path) == (complete ? 0600 : 0644));
    CHECK(filesIn(dir) == QStringList{"scan.json.gz"});
}

TEST_CASE("a file that appears during the save is not replaced") {
    const QTemporaryDir dir;
    const QString path = dir.filePath("scan.json.gz");
    SystemCallHooks failures;
    SUBCASE("in one step") {}
    SUBCASE("on a filesystem that cannot refuse a replacement") {
        failures.renameat2 = [] {
            return EINVAL;
        };
    }
    const ScopedHooks scoped(failures);
    const auto save = [&](bool createOther) {
        return writeScanFile({.path = path}, [](int fd) {
            CHECK(::write(fd, "new", 3) == 3);
            return SavedScanError{};
        }, [&] {
            if (createOther) writeFile(path, "other");
            return true;
        });
    };
    CHECK(save(true) == "Could not save the scan to “" + path + "”. Another program created this file in the meantime.");
    CHECK(readFile(path) == "other");
    CHECK(filesIn(dir) == QStringList{"scan.json.gz"});

    REQUIRE(QFile::remove(path));
    CHECK(save(false).isEmpty());
    CHECK(readFile(path) == "new");
    CHECK(filesIn(dir) == QStringList{"scan.json.gz"});

    // A failure must not leave the empty file that reserved the name.
    REQUIRE(QFile::remove(path));
    if (!hooks.renameat2)
        hooks.renameat2 = [] {
            return ENOSPC;
        };
    hooks.rename = [] {
        return ENOSPC;
    };
    CHECK(save(false).contains("not enough space"));
    CHECK(filesIn(dir).isEmpty());
}

TEST_CASE("a scan is saved only if the file can be made private") {
    const QTemporaryDir dir;
    const QString path = dir.filePath("scan.json.gz");
    SystemCallHooks failures;
    mode_t mask = 0777; // creates files that not even the owner can read
    bool allowed = false;
    SUBCASE("under any creation mask") {
        allowed = true;
    }
    SUBCASE("the change fails") {
        failures.fchmod = [] {
            return EPERM;
        };
        mask = 0277;
    }
    const ScopedHooks scoped(failures);
    const mode_t previous = ::umask(mask);
    bool written = false;
    const QString message = writeScanFile({.path = path}, [&](int) {
        written = true;
        return SavedScanError{};
    }, [] { return true; });
    ::umask(previous);
    CHECK(written == allowed);
    CHECK(message.isEmpty() == allowed);
    CHECK(message.contains("readable only by you") != allowed);
    CHECK(filesIn(dir).size() == (allowed ? 1 : 0));
    if (allowed) CHECK(fileMode(path) == 0600);
}

TEST_CASE("saving over a link replaces its file, and a write-protected file stays") {
    const QTemporaryDir dir;
    const QString path = dir.filePath("scan.json.gz");
    const QString link = dir.filePath("link.json.gz");
    writeFile(path, "previous");
    REQUIRE(QFile::link(path, link));
    const auto save = [&] {
        return writeScanFile({.path = link, .replace = true}, [](int fd) {
            CHECK(::write(fd, "new", 3) == 3);
            return SavedScanError{};
        }, [] { return true; });
    };
    if (::geteuid() != 0) { // root can write it
        REQUIRE(::chmod(QFile::encodeName(path).constData(), 0400) == 0);
        CHECK(save() == "Could not save the scan to “" + link + "”. Permission denied");
        CHECK(readFile(path) == "previous");
        REQUIRE(::chmod(QFile::encodeName(path).constData(), 0600) == 0);
    }
    CHECK(save().isEmpty());
    CHECK(readFile(path) == "new");
    CHECK(QFileInfo(link).isSymbolicLink());
}

TEST_CASE("the Actions menu rescans and saves, only where a live scan is shown") {
    OperationTest().actionsMenu();
}

TEST_CASE("a save writes a private file that can be loaded") {
    OperationTest().saveReplacesFile();
}

TEST_CASE("the save dialogs complete the name and protect other files") {
    OperationTest().saveDialogs();
}

TEST_CASE("saving an incomplete scan shows a warning") {
    OperationTest().saveOfIncompleteScan();
}

TEST_CASE("nothing is saved if the scan or the operation changes during the file dialog") {
    OperationTest().saveAfterScanChanged();
}

TEST_CASE("a failed save reports the reason and keeps the previous file") {
    OperationTest().failedSave();
}

TEST_CASE("a stopped save reports nothing and keeps the previous file") {
    OperationTest().stoppedSave();
}

TEST_CASE("Stop keeps the previous file until the save can only finish") {
    OperationTest().stopWhileSaveEnds();
}

TEST_CASE("closing the window during a save keeps the previous file") {
    OperationTest().closeDuringSave();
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
