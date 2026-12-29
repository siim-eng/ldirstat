#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "appsettings.h"
#include "dedup/duplicatesearch.h"
#include "dedup/duplicatesmodel.h"
#include "dedup/duplicateswindow.h"
#include "dedup/sizelimitedit.h"
#include "dialogtesthelpers.h"
#include "dirlistview.h"
#include "filelist/filelisthub.h"
#include "fileremoval.h"
#include "mainwindow.h"

#include <QAction>
#include <QCheckBox>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHeaderView>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QSlider>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeView>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace ldirstat;

namespace {

void waitUntil(auto ready) {
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < 5000) {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(ready());
}

void writeFile(const QString &path, const QByteArray &contents) {
    QFile file(path);
    REQUIRE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    REQUIRE(file.write(contents) == contents.size());
}

void setModified(const QString &path, time_t seconds) {
    const timespec times[2] = {{seconds, 0}, {seconds, 0}};
    REQUIRE(::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, 0) == 0);
}

struct stat statOf(const QString &path) {
    struct stat st{};
    REQUIRE(::lstat(QFile::encodeName(path).constData(), &st) == 0);
    return st;
}

// A directory on disk with a matching tree.
struct Disk {
    QTemporaryDir dir;
    test::DialogTestTree tree{dir.path().toStdString()};

    QString path(const QString &name) const { return dir.filePath(name); }
    EntryRef file(EntryRef parent, const QString &path, const QByteArray &contents = "same") {
        writeFile(this->path(path), contents);
        return entry(parent, path);
    }
    EntryRef link(EntryRef parent, const QString &from, const QString &to) {
        REQUIRE(::link(QFile::encodeName(path(from)).constData(), QFile::encodeName(path(to)).constData()) == 0);
        return entry(parent, to);
    }
    EntryRef entry(EntryRef parent, const QString &path) {
        return tree.file(parent, path.section('/', -1).toStdString(), static_cast<uint64_t>(QFile(this->path(path)).size()));
    }
    DuplicateCheck check(EntryRef ref, const QString &path, uint32_t copy, bool keep, uint32_t group = 0) const {
        const struct stat st = statOf(this->path(path));
        return {.ref = ref,
                .group = group,
                .copy = copy,
                .linkCount = static_cast<uint32_t>(st.st_nlink),
                .keep = keep,
                .allocatedBytes = static_cast<uint64_t>(st.st_blocks) * 512,
                .identity = fileIdentity(st)};
    }
    RemovalBatch batch(std::vector<EntryRef> targets, std::vector<DuplicateCheck> checks, bool permanent = true) const {
        return {tree.entries,
                tree.names,
                tree.scan,
                tree.root,
                tree.root,
                permanent,
                false,
                std::move(targets),
                std::move(checks)};
    }
};

template<class T> T *control(const QWidget *window, const QString &text) {
    for (auto *candidate : window->findChildren<T *>())
        if (candidate->text() == text) return candidate;
    FAIL("Missing control: " << text.toStdString());
    return nullptr;
}

DuplicatesWindow *openDuplicatesWindow() {
    for (QWidget *widget : QApplication::topLevelWidgets())
        if (auto *window = qobject_cast<DuplicatesWindow *>(widget); window && window->isVisible()) return window;
    return nullptr;
}

DuplicatesWindow *scanAndOpen(MainWindow &main, const QTemporaryDir &dir) {
    main.show();
    main.scanDirectory(dir.path());
    waitUntil([&] { return main.findChild<DirListView *>()->isEnabled(); });
    const auto *hub = main.findChild<FileListHub *>();
    const EntryRef root = EntryRef::make(0, 0); // the scanner adds the scan root first
    REQUIRE(hub->entries()[root].isDir());
    QMenu menu;
    emit main.findChild<DirListView *>()->directoryMenuCreated(&menu, root);
    for (QAction *action : menu.actions())
        if (action->text() == "Find Duplicate Files…") action->trigger();
    auto *window = openDuplicatesWindow();
    REQUIRE(window);
    return window;
}

void runSearch(DuplicatesWindow *window) {
    control<QPushButton>(window, "Start")->click();
    waitUntil([&] { return !window->findChild<DuplicateSearch *>()->running(); });
}

void confirmDelete(const QWidget *parent) {
    QDialog *dialog = nullptr;
    waitUntil([&] {
        dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        return dialog && dialog->parentWidget() == parent && dialog->findChild<QLineEdit *>();
    });
    dialog->findChild<QLineEdit *>()->setText("yes");
    control<QPushButton>(dialog, "Delete Permanently")->click();
}

bool setTicked(DuplicatesModel &model, int group, int file, bool ticked) {
    return model.setData(model.index(file, 0, model.index(group, 0)), ticked ? Qt::Checked : Qt::Unchecked, Qt::CheckStateRole);
}

} // namespace

TEST_CASE("size limits parse units, clamp and keep typed values exactly") {
    CHECK(parseSizeLimit("1.5 MB") == uint64_t{1536} << 10);
    CHECK(parseSizeLimit("1,5mib") == uint64_t{1536} << 10);
    CHECK(parseSizeLimit("700k") == uint64_t{700} << 10);
    CHECK(parseSizeLimit(" 2 G ") == uint64_t{2} << 30);
    CHECK(parseSizeLimit("20") == uint64_t{20} << 20);
    CHECK(parseSizeLimit("1234567 B") == 1234567);
    CHECK(parseSizeLimit("0") == kSmallestSizeLimit);
    CHECK(parseSizeLimit("1 TB") == kLargestSizeLimit);
    CHECK(parseSizeLimit("99999999999999999999999 TB") == kLargestSizeLimit);
    for (const auto *text : {"", "MB", "-1 MB", "1 XB", "1 MB 2", "."})
        CHECK_FALSE(parseSizeLimit(text).has_value());
    CHECK(formatSizeLimit(kDefaultSizeLimit) == "1 MB");
    CHECK(formatSizeLimit(uint64_t{1536} << 10) == "1.5 MB");
    CHECK(formatSizeLimit(uint64_t{100} << 10) == "100 KB");
    CHECK(formatSizeLimit(kLargestSizeLimit) == "10 GB");

    SizeLimitEdit widget(1234567);
    auto *slider = widget.findChild<QSlider *>();
    auto *edit = widget.findChild<QLineEdit *>();
    CHECK(widget.value() == 1234567);
    widget.commitText();
    CHECK(widget.value() == 1234567); // not the rounded text
    const auto type = [&](const QString &text) {
        edit->setText(text);
        edit->setModified(true);
        emit edit->editingFinished();
    };
    type("3 MB");
    CHECK(widget.value() == uint64_t{3} << 20);
    type("5000000 B");
    CHECK(widget.value() == 5000000);
    CHECK(slider->value() == 10); // 4 MB
    type("nonsense");
    CHECK(widget.value() == 5000000);
    CHECK(edit->text() == formatSizeLimit(5000000));
    slider->setValue(slider->minimum());
    CHECK(widget.value() == kSmallestSizeLimit);
    slider->setValue(slider->maximum() - 1);
    CHECK(edit->text() == "8 GB");
    slider->setValue(slider->maximum());
    CHECK(edit->text() == "10 GB");
}

TEST_CASE("the saved minimum size is clamped") {
    AppSettings settings;
    settings.remove(settingskeys::kDuplicatesMinimumSize);
    CHECK(loadDuplicatesMinimumSize(settings) == kDefaultSizeLimit);
    for (const auto &[saved, loaded] : {std::pair<QVariant, uint64_t>{qulonglong{1}, kSmallestSizeLimit},
                                        {qulonglong{6} << 30, uint64_t{6} << 30},
                                        {qulonglong{1} << 40, kLargestSizeLimit},
                                        {QStringLiteral("junk"), kDefaultSizeLimit}}) {
        settings.setValue(settingskeys::kDuplicatesMinimumSize, saved);
        CHECK(loadDuplicatesMinimumSize(settings) == loaded);
    }
    settings.remove(settingskeys::kDuplicatesMinimumSize);
}

TEST_CASE("the model ticks files, keeps one per group and counts complete copies") {
    test::DialogTestTree tree("/tree");
    const EntryRef sub = tree.dir(tree.root, "sub");
    const EntryRef deep = tree.dir(sub, "deep");
    // Group 0: copy 0 = long name + link in sub, copy 1 = in sub, copy 2 = linked elsewhere.
    // Group 1: both copies below sub.
    const std::vector<EntryRef> files{tree.file(tree.root, "a-long-file-name-at-the-root-of-the-tree", 10),
                                      tree.file(sub, "link", 10),
                                      tree.file(sub, "b", 10),
                                      tree.file(tree.root, "c", 10),
                                      tree.file(deep, "d", 5),
                                      tree.file(sub, "e", 5)};
    DedupResult result;
    result.complete = true;
    const auto add = [&](size_t file, uint32_t copy, uint32_t links, int64_t minutes) {
        FileIdentity identity;
        identity.mtime.seconds = minutes * 60;
        result.files.push_back(
            {.ref = files[file], .copy = copy, .linkCount = links, .allocatedBytes = 100, .identity = identity});
    };
    add(0, 0, 2, 20);
    add(1, 0, 2, 20);
    add(2, 1, 1, 30);
    add(3, 2, 2, 10);
    add(4, 0, 1, 10);
    add(5, 1, 1, 20);
    result.groups = {{.size = 10, .reclaimableBytes = 200, .firstFile = 0, .fileCount = 4, .copyCount = 3},
                     {.size = 5, .reclaimableBytes = 100, .firstFile = 4, .fileCount = 2, .copyCount = 2}};

    DuplicatesModel model(tree.entries, tree.names, sub);
    model.setResult(result);
    int refused = 0;
    QObject::connect(&model, &DuplicatesModel::lastFileKept, [&] { ++refused; });
    CHECK(model.rowCount() == 2);
    CHECK(model.rowCount(model.index(0, 0)) == 4);
    CHECK(model.parent(model.index(1, 0, model.index(1, 0))) == model.index(1, 0));
    CHECK(model.reclaimableBytes() == 300);
    CHECK(model.index(1, DuplicatesModel::FolderColumn, model.index(0, 0)).data() == ".");
    CHECK(model.index(0, DuplicatesModel::FolderColumn, model.index(1, 0)).data() == "deep");
    const auto copies = [&](int group, int file) {
        return model.index(file, DuplicatesModel::CopiesColumn, model.index(group, 0)).data().toString();
    };
    CHECK(copies(0, 0) == "Copy 1 · hard link");
    CHECK(copies(0, 1) == "Copy 1 · hard link");
    CHECK(copies(0, 2) == "Copy 2");
    CHECK(copies(0, 3) == "Copy 3 · linked elsewhere");
    CHECK(copies(1, 0) == "Copy 1");
    using Refs = std::vector<EntryRef>;

    // One of two hard links frees nothing, both free the copy.
    CHECK(setTicked(model, 0, 0, true));
    CHECK(model.tickedBytes() == 0);
    CHECK(setTicked(model, 0, 1, true));
    CHECK(model.tickedBytes() == 100);
    CHECK(setTicked(model, 0, 3, true)); // linked elsewhere
    CHECK(model.tickedBytes() == 100);
    CHECK_FALSE(setTicked(model, 0, 2, true));
    CHECK(refused == 1);
    CHECK(model.tickedFiles() == Refs{files[0], files[1], files[3]});
    const auto checks = model.removalChecks();
    REQUIRE(checks.size() == 4); // only the group with ticks, but all of it
    CHECK(checks[2].keep);
    CHECK(std::ranges::count(checks, true, &DuplicateCheck::keep) == 1);

    model.tickAllBut(DuplicatesModel::Keep::Newest);
    CHECK(model.tickedFiles() == Refs{files[0], files[1], files[3], files[4]});
    model.tickAllBut(DuplicatesModel::Keep::Oldest);
    CHECK(model.tickedFiles() == Refs{files[0], files[1], files[2], files[5]});
    CHECK(model.tickedBytes() == 300);
    model.tickAllBut(DuplicatesModel::Keep::ShortestPath);
    CHECK(model.tickedFiles() == Refs{files[0], files[1], files[2], files[4]});

    model.clearTicks();
    CHECK(model.tickedCount() == 0);
    CHECK(model.tickFolder(deep) == 0);
    CHECK(model.tickedFiles() == Refs{files[4]});
    CHECK(model.tickFolder(sub) == 1); // group 1 has nothing left outside
    CHECK(model.tickedFiles() == Refs{files[1], files[2], files[4]});
    model.clearTicks();
    CHECK(model.tickFolder(tree.root) == 2);
    CHECK(model.tickedFiles() == Refs{files[0], files[1], files[2], files[4]});

    // One removed link: the copy stays, now without links outside the results.
    std::vector<DuplicateCheck> refreshed = model.removalChecks();
    refreshed[1].linkCount = 1;
    refreshed[1].identity.ctime.seconds = 7;
    model.applyRemoval(Refs{files[0], files[4]}, refreshed);
    REQUIRE(model.rowCount() == 1);
    CHECK(model.result().groups[0].copyCount == 3);
    CHECK(model.result().groups[0].fileCount == 3);
    CHECK(model.result().groups[0].reclaimableBytes == 200);
    CHECK(model.result().files[0].identity.ctime.seconds == 7);
    CHECK(model.tickedFiles() == Refs{files[1], files[2]});
    model.applyRemoval(Refs{files[1], files[2]}, {});
    CHECK(model.rowCount() == 0);
    CHECK(model.tickedCount() == 0);
    CHECK(model.reclaimableBytes() == 0);
}

TEST_CASE("Keep Newest and Keep Oldest order dates that do not fit in 64-bit nanoseconds") {
    test::DialogTestTree tree("/tree");
    DedupResult result;
    std::vector<EntryRef> files;
    const auto add = [&](const char *name, time_t seconds, long nanoseconds) {
        struct stat st{};
        st.st_mtim = {.tv_sec = seconds, .tv_nsec = nanoseconds};
        files.push_back(tree.file(tree.root, name, 10));
        result.files.push_back({.ref = files.back(),
                                .copy = static_cast<uint32_t>(files.size() - 1),
                                .linkCount = 1,
                                .allocatedBytes = 100,
                                .identity = fileIdentity(st)});
    };
    using Refs = std::vector<EntryRef>;
    const auto check = [&](const Refs &allButNewest, const Refs &allButOldest) {
        const auto count = static_cast<uint32_t>(files.size());
        result.groups = {{.size = 10, .reclaimableBytes = 100, .firstFile = 0, .fileCount = count, .copyCount = count}};
        DuplicatesModel model(tree.entries, tree.names, tree.root);
        model.setResult(result);
        model.tickAllBut(DuplicatesModel::Keep::Newest);
        CHECK(model.tickedFiles() == allButNewest);
        model.tickAllBut(DuplicatesModel::Keep::Oldest);
        CHECK(model.tickedFiles() == allButOldest);
        CHECK(model.index(1, DuplicatesModel::ModifiedColumn, model.index(0, 0)).data().toString().startsWith("2026-"));
    };
    add("windows epoch", -11'644'473'600, 0); // 1601-01-01
    add("a", 1'780'000'000, 1);
    add("b", 1'780'000'000, 2);
    check({files[0], files[1]}, {files[1], files[2]});
    add("year 2300", 10'413'792'000, 0);
    check({files[0], files[1], files[2]}, {files[1], files[2], files[3]});
}

TEST_CASE("sorting moves whole groups and keeps ticks, open groups and the current file") {
    test::DialogTestTree tree("/tree");
    DedupResult result;
    result.complete = true;
    std::vector<EntryRef> files;
    const auto addGroup = [&](uint64_t size, uint64_t savings, const std::vector<std::string> &names) {
        const auto count = static_cast<uint32_t>(names.size());
        result.groups.push_back({.size = size,
                                 .reclaimableBytes = savings,
                                 .firstFile = static_cast<uint32_t>(result.files.size()),
                                 .fileCount = count,
                                 .copyCount = count});
        for (uint32_t copy = 0; copy < count; ++copy) {
            files.push_back(tree.file(tree.root, names[copy], size));
            result.files.push_back(
                {.ref = files.back(), .copy = copy, .linkCount = 1, .allocatedBytes = savings / (count - 1), .identity = {}});
        }
    };
    addGroup(10, 400, {"beta", "z1", "z2"});       // files 0-2
    addGroup(40, 300, {"Alpha", "zeta"});          // files 3-4
    addGroup(20, 300, {"alpha", "z3"});            // files 5-6
    addGroup(30, 90, {"Gamma", "z4", "z5", "z6"}); // files 7-10

    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    DuplicatesWindow window(hub, tree.root, {});
    window.show();
    auto *model = window.findChild<DuplicatesModel *>();
    auto *view = window.findChild<QTreeView *>();
    QHeaderView *header = view->header();
    model->setResult(result);
    const auto shown = [&] {
        QStringList names;
        for (int row = 0; row < model->rowCount(); ++row)
            names << model->index(row, 0).data().toString();
        return names.join(' ');
    };
    const auto click = [&](int column) {
        const QPoint pos(header->sectionViewportPosition(column) + header->sectionSize(column) / 2, header->height() / 2);
        QTest::mouseClick(header->viewport(), Qt::LeftButton, {}, pos);
    };
    const auto arrow = [&](int column, Qt::SortOrder order) {
        return header->isSortIndicatorShown() && header->sortIndicatorSection() == column
               && header->sortIndicatorOrder() == order;
    };
    CHECK(shown() == "beta Alpha alpha Gamma");
    CHECK(arrow(DuplicatesModel::SavingsColumn, Qt::DescendingOrder));

    // Open "alpha" with its second file current, and tick a file in two groups.
    view->expand(model->index(2, 0));
    view->setCurrentIndex(model->index(1, 0, model->index(2, 0)));
    CHECK(setTicked(*model, 2, 1, true));
    CHECK(setTicked(*model, 3, 0, true));
    const auto stateKept = [&] {
        for (int row = 0; row < model->rowCount(); ++row)
            if (view->isExpanded(model->index(row, 0)) != (model->index(row, 0).data() == "alpha")) return false;
        return model->fileAt(view->currentIndex()) == files[6] && view->currentIndex().data() == "z3"
               && view->currentIndex().parent().data() == "alpha"
               && model->tickedFiles() == std::vector<EntryRef>{files[6], files[7]};
    };
    CHECK(stateKept());

    using Step = std::tuple<int, Qt::SortOrder, const char *>;
    // Names ignore case, and ties keep the order of the search in both directions.
    for (const auto &[column, order, names] :
         {Step{DuplicatesModel::NameColumn, Qt::AscendingOrder, "Alpha alpha beta Gamma"},
          Step{DuplicatesModel::NameColumn, Qt::DescendingOrder, "Gamma beta Alpha alpha"},
          Step{DuplicatesModel::SizeColumn, Qt::DescendingOrder, "Alpha Gamma alpha beta"},
          Step{DuplicatesModel::SizeColumn, Qt::AscendingOrder, "beta alpha Gamma Alpha"},
          Step{DuplicatesModel::CopiesColumn, Qt::DescendingOrder, "Gamma beta Alpha alpha"},
          Step{DuplicatesModel::CopiesColumn, Qt::AscendingOrder, "Alpha alpha beta Gamma"},
          Step{DuplicatesModel::SavingsColumn, Qt::DescendingOrder, "beta Alpha alpha Gamma"},
          Step{DuplicatesModel::SavingsColumn, Qt::AscendingOrder, "Gamma Alpha alpha beta"}}) {
        CAPTURE(names);
        click(column);
        CHECK(shown() == names);
        CHECK(arrow(column, order));
        CHECK(stateKept());
        for (const int unsortable : {DuplicatesModel::FolderColumn, DuplicatesModel::ModifiedColumn}) {
            click(unsortable);
            CHECK(shown() == names);
            CHECK(arrow(column, order));
        }
    }

    // Space ticks the current file from any column, and does nothing on a group.
    const QModelIndex current = view->currentIndex();
    window.activateWindow();
    REQUIRE(QTest::qWaitForWindowActive(&window));
    view->setFocus();
    for (const int column : {DuplicatesModel::FolderColumn, DuplicatesModel::NameColumn}) {
        view->setCurrentIndex(current.siblingAtColumn(column));
        QTest::keyClick(view, Qt::Key_Space);
        CHECK(model->tickedFiles() == std::vector<EntryRef>{files[7]});
        QTest::keyClick(view, Qt::Key_Space);
        CHECK(model->tickedFiles() == std::vector<EntryRef>{files[6], files[7]});
    }
    view->setCurrentIndex(current.parent());
    QTest::keyClick(view, Qt::Key_Space);
    CHECK(model->tickedCount() == 2);

    // Checks stay grouped by file, whatever the order.
    const auto checks = model->removalChecks();
    REQUIRE(checks.size() == 6);
    for (const DuplicateCheck &check : checks)
        CHECK((check.group == checks.front().group) == (check.ref.value >= files[7].value));

    // Removing "Gamma" leaves z4 to name its group, which moves to the end. "alpha" loses its duplicate.
    click(DuplicatesModel::NameColumn);
    window.applyRemoval(std::vector{files[6], files[7]}, checks);
    CHECK(shown() == "Alpha beta z4");
    CHECK(model->tickedCount() == 0);
    click(DuplicatesModel::SavingsColumn);
    CHECK(shown() == "beta Alpha z4");

    // A later result uses the chosen order.
    click(DuplicatesModel::SizeColumn);
    model->setResult(result);
    CHECK(shown() == "Alpha Gamma alpha beta");
    model->clear();
    click(DuplicatesModel::NameColumn);
    CHECK(model->rowCount() == 0);
}

TEST_CASE("removal deletes both hard links of a copy and refreshes the links it leaves") {
    for (const bool permanent : {true, false}) {
        CAPTURE(permanent);
        Disk disk;
        const EntryRef a = disk.file(disk.tree.root, "a");
        const EntryRef b = disk.link(disk.tree.root, "a", "b");
        const EntryRef c = disk.link(disk.tree.root, "a", "c");
        const EntryRef d = disk.file(disk.tree.root, "d");
        RemovalBatch batch = disk.batch({a, b},
                                        {disk.check(a, "a", 0, false),
                                         disk.check(b, "b", 0, false),
                                         disk.check(c, "c", 0, true),
                                         disk.check(d, "d", 1, true)},
                                        permanent);
        batch.prepare({});
        REQUIRE(batch.targets.size() == 2);
        REQUIRE(::mkdir(QFile::encodeName(disk.path("trash")).constData(), 0700) == 0);
        batch.run({}, [&](const QString &path) { return QFile::rename(path, disk.path("trash/") + path.section('/', -1)); });
        CHECK(batch.removed == std::vector{a, b});
        CHECK(batch.report().isEmpty());
        const struct stat left = statOf(disk.path("c"));
        CHECK(batch.duplicates[2].identity == fileIdentity(left));
        CHECK(batch.duplicates[2].linkCount == (permanent ? 1 : 3)); // files in Trash are still links
        CHECK(QFile::exists(disk.path("d")));
    }
}

TEST_CASE("removal refreshes hard links when the last one is out of reach") {
    Disk disk;
    REQUIRE(QDir(disk.dir.path()).mkdir("sub"));
    const EntryRef sub = disk.tree.dir(disk.tree.root, "sub");
    const EntryRef a = disk.file(disk.tree.root, "a");
    const EntryRef b = disk.link(disk.tree.root, "a", "b");
    const EntryRef c = disk.link(disk.tree.root, "a", "c");
    const EntryRef hidden = disk.link(sub, "a", "sub/hidden");
    const EntryRef d = disk.file(disk.tree.root, "d");
    RemovalBatch batch = disk.batch({a, b, hidden},
                                    {disk.check(a, "a", 0, false),
                                     disk.check(b, "b", 0, false),
                                     disk.check(c, "c", 0, true),
                                     disk.check(hidden, "sub/hidden", 0, false),
                                     disk.check(d, "d", 1, true)});
    // Renaming the folder hides the path without changing the file's ctime. A new file takes its place.
    REQUIRE(QDir(disk.dir.path()).rename("sub", "moved"));
    REQUIRE(QDir(disk.dir.path()).mkdir("sub"));
    writeFile(disk.path("sub/hidden"), "same");
    batch.prepare({});
    batch.run({}, {});
    CHECK(batch.removed == std::vector{a, b});
    CHECK(batch.failed == 1);
    CHECK(QFile::exists(disk.path("sub/hidden")));
    CHECK(batch.duplicates[2].identity == fileIdentity(statOf(disk.path("c"))));
    CHECK(batch.duplicates[2].linkCount == 2);
}

TEST_CASE("removal refuses a changed file, and every file of a group without an unchanged kept file") {
    Disk disk;
    REQUIRE(QDir(disk.dir.path()).mkdir("sub"));
    REQUIRE(QDir(disk.dir.path()).mkdir("sub2"));
    const EntryRef sub = disk.tree.dir(disk.tree.root, "sub");
    const EntryRef sub2 = disk.tree.dir(disk.tree.root, "sub2");
    const EntryRef a = disk.file(disk.tree.root, "a");
    const EntryRef b = disk.file(disk.tree.root, "b");
    const EntryRef kept = disk.file(sub, "sub/kept");
    const EntryRef spare = disk.file(sub2, "sub2/spare");
    const EntryRef stranger = disk.file(disk.tree.root, "stranger");
    RemovalBatch batch = disk.batch({a, b},
                                    {disk.check(a, "a", 0, false),
                                     disk.check(b, "b", 1, false),
                                     disk.check(kept, "sub/kept", 2, true),
                                     disk.check(spare, "sub2/spare", 3, true)});
    const auto run = [&] {
        batch.prepare({});
        batch.run({}, {});
    };

    SUBCASE("a selected file changed") {
        writeFile(disk.path("a"), "edit");
        run();
        CHECK(batch.removed == std::vector{b});
        CHECK(batch.report().contains("changed since the duplicate search"));
        CHECK(QFile::exists(disk.path("a")));
    }
    SUBCASE("one unchanged kept file is enough") {
        writeFile(disk.path("sub/kept"), "edit");
        run();
        CHECK(batch.removed == std::vector{a, b});
    }
    SUBCASE("no kept file is left") {
        SUBCASE("changed and deleted") {
            writeFile(disk.path("sub/kept"), "edit");
            REQUIRE(QFile::remove(disk.path("sub2/spare")));
        }
        SUBCASE("reachable only through a redirected parent folder") {
            for (const QString name : {"sub", "sub2"}) {
                REQUIRE(QFile::rename(disk.path(name), disk.path(name + "-moved")));
                REQUIRE(QFile::link(disk.path(name + "-moved"), disk.path(name)));
            }
        }
        run();
        CHECK(batch.removed.empty());
        CHECK(batch.failed == 2);
        CHECK(batch.report().contains("No unselected copy"));
        CHECK(QFile::exists(disk.path("a")));
        CHECK(QFile::exists(disk.path("b")));
    }
    SUBCASE("a target outside the search") {
        batch.targets = {stranger};
        run();
        CHECK(batch.removed.empty());
        CHECK(QFile::exists(disk.path("stranger")));
    }
}

TEST_CASE("removal checks each target against the kept files of its own group") {
    Disk disk;
    const EntryRef a = disk.file(disk.tree.root, "a");
    const EntryRef a2 = disk.file(disk.tree.root, "a2");
    const EntryRef keptA = disk.file(disk.tree.root, "keptA");
    const EntryRef b = disk.file(disk.tree.root, "b");
    const EntryRef keptB = disk.file(disk.tree.root, "keptB");
    // Also when the targets of the groups are mixed.
    RemovalBatch batch = disk.batch({a, b, a2},
                                    {disk.check(a, "a", 0, false, 0),
                                     disk.check(a2, "a2", 1, false, 0),
                                     disk.check(keptA, "keptA", 2, true, 0),
                                     disk.check(b, "b", 0, false, 1),
                                     disk.check(keptB, "keptB", 1, true, 1)});
    writeFile(disk.path("keptB"), "edit");
    batch.prepare({});
    batch.run({}, {});
    CHECK(batch.removed == std::vector{a, a2});
    CHECK(batch.failed == 1);
    CHECK(QFile::exists(disk.path("b")));
}

TEST_CASE("removal refuses the last directory entry when the kept path is the same entry") {
    // A second tree entry for one path stands in for a bind mount of the same folder.
    Disk disk;
    const EntryRef a = disk.file(disk.tree.root, "a");
    const EntryRef alias = disk.entry(disk.tree.root, "a");
    const EntryRef c = disk.file(disk.tree.root, "c");
    RemovalBatch batch =
        disk.batch({c, a}, {disk.check(a, "a", 0, false), disk.check(alias, "a", 0, true), disk.check(c, "c", 1, false)});
    batch.prepare({});
    batch.run({}, {});
    CHECK(batch.removed == std::vector{c});
    CHECK(QFile::exists(disk.path("a")));
}

TEST_CASE("a search reports once, can restart and releases the stores when abandoned") {
    QTemporaryDir dir;
    for (const auto *name : {"a", "b"})
        writeFile(dir.filePath(name), QByteArray(400'000, 'x'));
    test::DialogTestTree tree(dir.path().toStdString());
    for (const auto *name : {"a", "b"})
        tree.file(tree.root, name, 400'000);

    DuplicateSearch search(tree.entries, tree.names, tree.scan);
    int finished = 0;
    std::shared_ptr<DedupResult> last;
    QObject::connect(&search, &DuplicateSearch::finished, [&](const std::shared_ptr<DedupResult> &result, const QString &error) {
        CHECK(error.isEmpty());
        CHECK_FALSE(search.running());
        ++finished;
        last = result;
    });
    for (int run = 1; run <= 2; ++run) {
        search.start({.root = tree.root, .minSize = 1, .verifyBytes = run == 2, .devices = {}});
        CHECK(search.running());
        search.start({}); // ignored
        waitUntil([&] { return finished == run; });
        CHECK(last->complete);
        CHECK(last->groups.size() == 1);
    }
    for (int run = 0; run < 50; ++run) {
        search.start({.root = tree.root, .minSize = 1, .verifyBytes = true, .devices = {}});
        search.abandon();
        CHECK_FALSE(search.running());
        tree.entries[tree.root].apparentSize = static_cast<uint64_t>(run); // a race for TSan if a worker still reads
    }
    // Nothing from an abandoned run arrives, not even after a new one starts.
    search.start({.root = tree.root, .minSize = 1, .verifyBytes = false, .devices = {}});
    waitUntil([&] { return finished == 3; });
    QCoreApplication::processEvents();
    CHECK(finished == 3);
    {
        DuplicateSearch destroyed(tree.entries, tree.names, tree.scan);
        destroyed.start({.root = tree.root, .minSize = 1, .verifyBytes = false, .devices = {}});
    }
    QCoreApplication::processEvents();
}

TEST_CASE("the window finds duplicates, removes ticked files and stays open with updated groups") {
    QTemporaryDir dir;
    REQUIRE(QDir(dir.path()).mkpath("keep/me"));
    const QByteArray big(300'000, 'b');
    const QByteArray small(9'000, 's');
    for (const auto *name : {"big1", "big2", "keep/big3"})
        writeFile(dir.filePath(name), big);
    for (const auto *name : {"small1", "small2"})
        writeFile(dir.filePath(name), small);
    REQUIRE(::link(QFile::encodeName(dir.filePath("big1")).constData(), QFile::encodeName(dir.filePath("keep/link1")).constData())
            == 0);
    setModified(dir.filePath("big1"), 1'000'000'000);
    setModified(dir.filePath("big2"), 1'100'000'000);
    setModified(dir.filePath("keep/big3"), 1'200'000'000);
    setModified(dir.filePath("small1"), 1'000'000'000);
    setModified(dir.filePath("small2"), 1'100'000'000);

    AppSettings settings;
    settings.setValue(settingskeys::kDuplicatesMinimumSize, qulonglong{4096});
    settings.sync();
    MainWindow main;
    QPointer<DuplicatesWindow> window = scanAndOpen(main, dir);
    auto *hub = main.findChild<FileListHub *>();
    auto *model = window->findChild<DuplicatesModel *>();
    auto *tree = window->findChild<QTreeView *>();
    auto *remove = control<QPushButton>(window, "Delete Permanently…");
    const auto status = [&](const QString &text) {
        return std::ranges::any_of(window->findChildren<QLabel *>(),
                                   [&](const QLabel *label) { return label->text().contains(text); });
    };
    CHECK(status("Press Start"));
    CHECK_FALSE(remove->isEnabled());
    auto *verify = window->findChild<QCheckBox *>();
    CHECK_FALSE(verify->isChecked());
    verify->setChecked(true);

    runSearch(window);
    CHECK(status("2 groups"));
    settings.sync();
    CHECK(settings.value(settingskeys::kDuplicatesVerifyBytes).toBool());
    REQUIRE(model->rowCount() == 2);
    CHECK(model->result().groups[0].fileCount == 4);
    CHECK(model->result().groups[0].copyCount == 3);

    // Another window on the same scan closes, the initiating one stays.
    QPointer<QWidget> other = new QWidget;
    hub->trackWindow(other);
    other->show();
    tree->expand(model->index(0, 0));
    control<QAction>(window, "Keep Newest")->trigger();
    CHECK(model->tickedCount() == 4); // big1 with its link, big2, small1
    REQUIRE(remove->isEnabled());
    // Untick the hard link in keep/, so big1's other link survives with a new ctime.
    for (int row = 0; row < 4; ++row) {
        const QModelIndex index = model->index(row, 0, model->index(0, 0));
        if (index.data().toString() == "link1") CHECK(model->setData(index, Qt::Unchecked, Qt::CheckStateRole));
    }
    remove->click();
    confirmDelete(window);
    waitUntil([&] { return !hub->operationActive(); });
    REQUIRE(window);
    CHECK(window->isVisible());
    CHECK_FALSE((other && other->isVisible()));
    for (const auto *name : {"big1", "big2", "small1"})
        CHECK_FALSE(QFile::exists(dir.filePath(name)));
    for (const auto *name : {"keep/link1", "keep/big3", "small2"})
        CHECK(QFile::exists(dir.filePath(name)));
    REQUIRE(model->rowCount() == 1);
    CHECK(status("1 group ·"));
    CHECK(tree->isExpanded(model->index(0, 0)));
    CHECK(model->result().groups[0].copyCount == 2);
    CHECK(model->tickedCount() == 0);
    // The surviving link now carries the whole file in the main window's tree.
    for (const DuplicateFile &file : model->result().files) {
        const DirEntry &entry = hub->entries()[file.ref];
        CHECK(entry.hardLinks == 1);
        CHECK(entry.allocatedSize == file.allocatedBytes);
    }

    // The refreshed link is accepted without a new search.
    window->tickFolder(dir.filePath("keep"));
    CHECK(model->tickedCount() == 1);
    CHECK(window->findChild<QMessageBox *>());
    model->tickAllBut(DuplicatesModel::Keep::Newest);
    remove->click();
    confirmDelete(window);
    waitUntil([&] { return !hub->operationActive(); });
    CHECK_FALSE(QFile::exists(dir.filePath("keep/link1")));
    CHECK(QFile::exists(dir.filePath("keep/big3")));
    CHECK(model->rowCount() == 0);
    CHECK(status("No duplicates found"));

    // A rescan closes the window, also during a search.
    control<QPushButton>(window, "Start")->click();
    main.scanDirectory(dir.path());
    CHECK((!window || !window->isVisible()));
    waitUntil([&] { return main.findChild<DirListView *>()->isEnabled(); });
}

TEST_CASE("ticks cannot change while a removal is busy") {
    test::DialogTestTree tree("/tree");
    DedupResult result;
    for (const auto *name : {"a", "b", "c"}) {
        const auto copy = static_cast<uint32_t>(result.files.size());
        result.files.push_back(
            {.ref = tree.file(tree.root, name, 10), .copy = copy, .linkCount = 1, .allocatedBytes = 10, .identity = {}});
    }
    result.groups = {{.size = 10, .reclaimableBytes = 20, .firstFile = 0, .fileCount = 3, .copyCount = 3}};
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    DuplicatesWindow window(hub, tree.root, {});
    auto *model = window.findChild<DuplicatesModel *>();
    model->setResult(result);
    REQUIRE(setTicked(*model, 0, 0, true));

    hub.setOperationActive(true);
    CHECK_FALSE(setTicked(*model, 0, 0, false));
    CHECK_FALSE(setTicked(*model, 0, 1, true));
    CHECK(model->tickedFiles() == std::vector{result.files[0].ref});
    window.applyRemoval(std::vector{result.files[0].ref}, {});
    CHECK(model->rowCount(model->index(0, 0)) == 2);
    CHECK(model->tickedCount() == 0);
    hub.setOperationActive(false);
    CHECK(setTicked(*model, 0, 1, true));
}

TEST_CASE("Stop keeps finished groups, and a failed search shows its error") {
    Disk disk;
    for (const auto *name : {"small1", "small2"})
        disk.file(disk.tree.root, name, QByteArray(9'000, 's'));
    // Far too large to read completely, but almost without blocks.
    for (const auto *name : {"huge1", "huge2"}) {
        writeFile(disk.path(name), "x");
        REQUIRE(::truncate(QFile::encodeName(disk.path(name)).constData(), off_t{1} << 40) == 0);
        disk.entry(disk.tree.root, name);
    }
    AppSettings settings;
    settings.setValue(settingskeys::kDuplicatesMinimumSize, qulonglong{4096});
    settings.setValue(settingskeys::kDuplicatesVerifyBytes, false);
    settings.sync();

    FileListHub hub(disk.tree.entries, disk.tree.names, disk.tree.scan, nullptr);
    DuplicatesWindow window(hub, disk.tree.root, {});
    auto *search = window.findChild<DuplicateSearch *>();
    const auto *model = window.findChild<DuplicatesModel *>();
    const auto status = [&](const QString &text) {
        return std::ranges::any_of(window.findChildren<QLabel *>(),
                                   [&](const QLabel *label) { return label->text().contains(text); });
    };
    auto *button = control<QPushButton>(&window, "Start");
    button->click();
    CHECK(button->text() == "Stop");
    waitUntil([&] { return status("Step 3 of 3"); });

    button->click();
    const auto stopping = [&] {
        return search->running() && !button->isEnabled() && status("Stopping…");
    };
    CHECK(stopping());
    // A removal that starts and ends in another window, and progress that was already on its way.
    for (const bool busy : {true, false}) {
        hub.setOperationActive(busy);
        emit search->progress({.stage = DedupStage::Hash});
        CHECK(stopping());
    }
    waitUntil([&] { return !search->running(); });
    CHECK(status("stopped early"));
    CHECK(status("1 group ·"));
    CHECK_FALSE(model->result().complete);
    REQUIRE(model->rowCount() == 1);
    CHECK(model->result().groups[0].size == 9'000);
    CHECK(button->text() == "Start");
    CHECK(button->isEnabled());

    // The next search can be stopped again.
    button->click();
    CHECK(button->text() == "Stop");
    CHECK(button->isEnabled());
    button->click();
    CHECK(stopping());
    waitUntil([&] { return !search->running(); });

    emit search->finished(std::make_shared<DedupResult>(), "out of memory");
    CHECK(status("The search failed: out of memory"));
    CHECK(model->rowCount() == 0);
    CHECK(button->isEnabled());
}

TEST_CASE("a refused Show in File Manager does not complain about the path") {
    test::DialogTestTree tree("/tree");
    DedupResult result;
    for (const auto *name : {"a\xff", "b\xff"}) {
        const auto copy = static_cast<uint32_t>(result.files.size());
        result.files.push_back(
            {.ref = tree.file(tree.root, name, 10), .copy = copy, .linkCount = 1, .allocatedBytes = 10, .identity = {}});
    }
    result.groups = {{.size = 10, .reclaimableBytes = 10, .firstFile = 0, .fileCount = 2, .copyCount = 2}};
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    DuplicatesWindow window(hub, tree.root, {});
    auto *model = window.findChild<DuplicatesModel *>();
    model->setResult(result);
    window.findChild<QTreeView *>()->setCurrentIndex(model->index(0, 0, model->index(0, 0)));
    auto *show = control<QAction>(&window, "Show in File Manager");
    REQUIRE(show->isEnabled());

    hub.setOperationActive(true);
    CHECK_FALSE(show->isEnabled());
    show->setEnabled(true);
    show->trigger();
    CHECK_FALSE(window.findChild<QMessageBox *>());
    hub.setOperationActive(false);
    show->trigger();
    CHECK(window.findChild<QMessageBox *>());
}

TEST_CASE("ticking a folder rejects paths outside the search") {
    test::DialogTestTree tree("/tree");
    const EntryRef sub = tree.dir(tree.root, "sub");
    tree.dir(sub, "deep");
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    DuplicatesWindow window(hub, sub, {});
    for (const auto *path : {"/tree", "/tree/subway", "/tree/sub/missing", "/other"}) {
        window.tickFolder(path);
        auto *box = window.findChild<QMessageBox *>();
        REQUIRE(box);
        CHECK(box->text().contains("not part of this search"));
        delete box;
    }
    for (const auto *path : {"/tree/sub", "/tree/sub/", "/tree/sub/deep"}) {
        window.tickFolder(path);
        CHECK_FALSE(window.findChild<QMessageBox *>());
    }
}

int main(int argc, char **argv) {
    QTemporaryDir config;
    if (!config.isValid()) return 1;
    qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + config.filePath("no-bus").toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
