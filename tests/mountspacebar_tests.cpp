#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "mainwindow.h"
#include "mountspacebar.h"

#include <QAction>
#include <QApplication>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QTemporaryDir>
#include <QToolButton>
#include <QtCore/qtestsupport_core.h>

using namespace ldirstat;

namespace {

MountInfo local(const std::string &point) {
    return {.device = "/dev/<disk>&",
            .mountPoint = point,
            .fsType = "ext4",
            .kind = FileSystemType::Real,
            .totalBytes = 4096,
            .availBytes = 1024,
            .freeBytes = 1536};
}

QLabel *label(MountSpaceBar &bar, QSizePolicy::Policy policy) {
    for (auto *child : bar.findChildren<QLabel *>()) {
        if (child->sizePolicy().horizontalPolicy() == policy) return child;
    }
    FAIL("Missing bar label");
    return nullptr;
}

void waitUntil(auto ready) {
    REQUIRE(QTest::qWaitFor(ready, 5000));
}

} // namespace

TEST_CASE("mount labels stay plain and single-line, with exact byte counts in an escaped tooltip") {
    MountSpaceBar bar;
    bar.resize(1000, 40);
    bar.show();
    const auto *left = label(bar, QSizePolicy::Ignored);
    const auto *right = label(bar, QSizePolicy::Fixed);
    auto mount = local("/<a>\n\t\r&\x01");
    mount.fsType = "<fs>";
    mount.readOnly = true;
    bar.setMount(&mount);
    QApplication::processEvents();
    CHECK(left->textFormat() == Qt::PlainText);
    CHECK(right->textFormat() == Qt::PlainText);
    CHECK(left->text() == "/<a>\\n\\t\\r&\\u0001 (<fs>)");
    CHECK(right->text() == "1.0 KB available of 4.0 KB (25% available) · Read-only");
    const auto tip = bar.toolTip();
    CHECK(tip.contains("&lt;a&gt;"));
    CHECK(tip.contains("/dev/&lt;disk&gt;&amp;"));
    CHECK(tip.contains("&lt;fs&gt;"));
    CHECK(tip.contains("Read-only"));
    CHECK(tip.contains("Yes"));
    CHECK(tip.contains("4.0 KB (4096 bytes)"));
    CHECK(tip.contains("2.5 KB (2560 bytes)"));
    CHECK(tip.contains("1.5 KB (1536 bytes)"));
    CHECK(tip.contains("1.0 KB (1024 bytes)"));
    CHECK(tip.contains("Reserved"));
    CHECK(tip.contains("512 B"));

    mount.availBytes = mount.freeBytes = 0;
    mount.totalBytes = 1ULL << 40;
    mount.readOnly = false;
    bar.setMount(&mount);
    CHECK(right->text() == "0 B available of 1.0 TB (0% available)");
    CHECK_FALSE(bar.toolTip().contains("Reserved"));
    mount.availBytes = mount.freeBytes = mount.totalBytes * 2 / 3;
    bar.setMount(&mount);
    CHECK(right->text().endsWith("(67% available)"));
    bar.setMount(nullptr);
    CHECK(left->text().isEmpty());
    CHECK(right->text().isEmpty());
    CHECK(bar.toolTip().isEmpty());
}

TEST_CASE("mount capacity distinguishes ext4 reserves, Btrfs space and ZFS datasets") {
    MountSpaceBar bar;
    auto mount = local("/data");
    bar.setMount(&mount);
    CHECK(bar.toolTip().contains("privileged"));

    mount.fsType = "btrfs";
    bar.setMount(&mount);
    CHECK_FALSE(bar.toolTip().contains("Reserved"));
    CHECK(bar.toolTip().contains("Free"));
    CHECK(bar.toolTip().contains("Available"));

    mount.fsType = "zfs";
    mount.device = "tank/home";
    mount.freeBytes = mount.availBytes;
    bar.setMount(&mount);
    CHECK(label(bar, QSizePolicy::Fixed)->text() == "1.0 KB available");
    const auto tip = bar.toolTip();
    CHECK(tip.contains("Dataset"));
    CHECK(tip.contains("tank/home"));
    CHECK(tip.contains("Pool"));
    CHECK(tip.contains(">tank<"));
    CHECK(tip.contains("1.0 KB (1024 bytes)"));
    CHECK_FALSE(tip.contains("Device"));
    CHECK_FALSE(tip.contains("Total"));
    CHECK_FALSE(tip.contains("4096"));
}

TEST_CASE("mount labels elide long paths without shrinking capacity and restore them on resize") {
    MountSpaceBar bar;
    bar.resize(360, 40);
    bar.show();
    auto mount = local("/" + std::string(70, 'w') + "/end");
    bar.setMount(&mount);
    QApplication::processEvents();
    auto *left = label(bar, QSizePolicy::Ignored);
    const auto *right = label(bar, QSizePolicy::Fixed);
    const auto full = QString::fromStdString(mount.mountPoint) + " (ext4)";
    CHECK(left->text() != full);
    CHECK(bar.toolTip().contains(QString::fromStdString(mount.mountPoint)));
    CHECK(right->width() >= right->sizeHint().width());
    bar.resize(1600, 40);
    CHECK(left->text() == full);
    auto font = left->font();
    font.setPixelSize(50);
    left->setFont(font);
    CHECK(left->text() != full);
}

TEST_CASE("network and unavailable mounts display status without capacity") {
    MountSpaceBar bar;
    const auto *right = label(bar, QSizePolicy::Fixed);
    MountInfo mount;
    bar.setMount(&mount);
    CHECK(label(bar, QSizePolicy::Ignored)->text().isEmpty());
    CHECK(right->text() == "Space unavailable");
    mount.mountPoint = "/test";
    mount.readOnly = true;
    for (const auto *type : {"nfs", "fuse.sshfs", "fuse.gvfsd-fuse", "fuse.unknown", "proc", "tmpfs", "ext4"}) {
        mount.fsType = type;
        mount.kind = FileSystems::classifyFileSystem(type);
        bar.setMount(&mount);
        const bool remote = mount.fsType == "nfs" || mount.fsType == "fuse.sshfs" || mount.fsType == "fuse.gvfsd-fuse";
        CHECK(right->text() == (remote ? "Network drive · Read-only" : "Space unavailable · Read-only"));
        CHECK_FALSE(bar.toolTip().contains("bytes"));
    }
}

namespace ldirstat {

// Use temporary directories as mount boundaries without requiring mount privileges.
struct MountSpaceTest {
    QTemporaryDir dir;
    MainWindow window{nullptr, false};
    MountSpaceBar &bar = *window.mountSpaceBar_;
    auto &records() { return window.mountInfos_; }

    void scan() {
        REQUIRE(dir.isValid());
        window.show();
        window.scanDirectory(dir.path());
        CHECK_FALSE(bar.isVisible());
        CHECK(records().empty());
        CHECK(bar.toolTip().isEmpty());
        waitUntil([&] { return window.scanThread_ == nullptr; });
        REQUIRE(records().size() == 1);
        REQUIRE(bar.isVisible());
    }

    EntryRef child(std::string_view name, EntryRef parent = kNoEntry) {
        const auto &entries = window.entryStore_;
        if (!parent.valid()) parent = window.currentRoot_;
        for (auto ref = entries[parent].firstChild; ref.valid(); ref = entries[ref].nextSibling) {
            if (window.nameStore_.get(entries[ref].name) == name) return ref;
        }
        FAIL("Missing fixture entry");
        return kNoEntry;
    }

    void select(EntryRef ref) { window.navigateToEntry(ref); }

    void continueMount(EntryRef ref, bool cancel) {
        window.entryStore_[ref].type = EntryType::MountPoint;
        window.startContinueScan(ref);
        CHECK_FALSE(bar.isVisible());
        REQUIRE(window.scanThread_);
        // Deliver Stop after the result is queued but before the UI can commit it.
        REQUIRE(window.scanThread_->wait(5000));
        if (cancel) window.onStopScan();
        waitUntil([&] { return window.scanThread_ == nullptr; });
        CHECK(window.entryStore_[ref].isMountPoint() == cancel);
        CHECK(bar.isVisible());
    }

    void switchGraphs() {
        const auto actions = window.graphTypeButton_->menu()->actions();
        REQUIRE(actions.size() == 3);
        for (auto *action : actions) {
            action->trigger();
            CHECK(bar.isVisible());
            CHECK(window.graphTypeAction_->isVisible());
        }
        window.overviewAction_->trigger();
        CHECK_FALSE(bar.isVisible());
        CHECK_FALSE(window.graphTypeAction_->isVisible());
        window.overviewAction_->trigger();
        CHECK(bar.isVisible());
    }

    QDialog *previewRemoval(std::vector<EntryRef> targets, bool permanent) {
        window.beginRemoval(nullptr, std::move(targets), permanent, false);
        waitUntil([] { return QApplication::activeModalWidget() != nullptr; });
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        REQUIRE(dialog);
        return dialog;
    }

    void removeFiles(std::vector<EntryRef> targets) {
        auto *dialog = previewRemoval(std::move(targets), true);
        auto *edit = dialog->findChild<QLineEdit *>();
        REQUIRE(edit);
        CHECK(records().front().second.mountPoint == "/old");
        edit->setText("yes");
        dialog->accept();
        waitUntil([&] { return !window.removal_; });
    }
};

} // namespace ldirstat

TEST_CASE_FIXTURE(MountSpaceTest, "scan, graph switching, Overview and Back keep the scanned root reading") {
    CHECK_FALSE(bar.isVisible());
    scan();
    const auto expected = queryMountInfo(dir.path().toStdString());
    REQUIRE_FALSE(expected.mountPoint.empty());
    CHECK(records().front().second.mountPoint == expected.mountPoint);
    CHECK(records().front().second.totalBytes == expected.totalBytes);
    records().front().second = local("/cached");
    switchGraphs();
    CHECK(bar.toolTip().contains("/cached"));
}

TEST_CASE_FIXTURE(MountSpaceTest, "removal explains space recovery for eligible mounts only") {
    REQUIRE(QDir(dir.path()).mkpath("backup/inside"));
    REQUIRE(QDir(dir.path()).mkdir("local"));
    scan();
    const auto backup = child("backup");
    continueMount(backup, false);
    records().front().second.fsType = "xfs";
    records().back().second.fsType = "zfs";
    const auto preview = [&](std::vector<EntryRef> refs, bool permanent) {
        auto *dialog = previewRemoval(std::move(refs), permanent);
        const auto *label = dialog->findChild<QLabel *>();
        REQUIRE(label);
        const auto text = label->text();
        dialog->reject();
        return text;
    };
    const auto inside = child("inside", backup);
    const auto mixed = preview({child("local"), inside}, true);
    CHECK(mixed.contains("hard links"));
    CHECK(mixed.contains("open files"));
    CHECK(mixed.contains("XFS"));
    CHECK(mixed.contains("ZFS"));
    CHECK(mixed.contains("snapshots"));
    CHECK(mixed.endsWith("Type yes to confirm."));
    const auto skipped = preview({child("local"), backup}, true);
    CHECK(skipped.contains("XFS"));
    CHECK_FALSE(skipped.contains("ZFS"));
    records().back().second.fsType = "btrfs";
    const auto nested = preview({inside}, true);
    CHECK(nested.contains("Btrfs"));
    CHECK_FALSE(nested.contains("XFS"));
    CHECK(preview({inside}, false).contains("same filesystem"));
}

TEST_CASE_FIXTURE(MountSpaceTest, "cancelled and skipped mounts inherit space, committed nested mounts mask it") {
    REQUIRE(QDir(dir.path()).mkdir("outer"));
    scan();
    records().front().second = local("/parent");
    const auto outer = child("outer");
    continueMount(outer, true);
    REQUIRE(records().size() == 1);
    select(outer);
    CHECK(bar.toolTip().contains("/parent"));

    REQUIRE(QDir(dir.path()).mkdir("outer/inner"));
    continueMount(outer, false);
    REQUIRE(records().size() == 2);
    CHECK(records().back().first == outer);
    CHECK_FALSE(records().back().second.mountPoint.empty());
    records().back().second = local("/continued");
    const auto inner = child("inner", outer);
    select(inner);
    CHECK(bar.toolTip().contains("/continued"));
    REQUIRE(QDir(dir.path()).mkdir("outer/inner/leaf"));
    continueMount(inner, false);
    REQUIRE(records().size() == 3);
    records().back().second = {};
    select(child("leaf", inner));
    CHECK(label(bar, QSizePolicy::Fixed)->text() == "Space unavailable");
    select(outer);
    CHECK(bar.toolTip().contains("/continued"));
    scan();
}

TEST_CASE_FIXTURE(MountSpaceTest, "partial removal replaces every local reading, clearing failed queries") {
    for (const auto *name : {"gone", "remove"}) {
        QFile file(dir.filePath(name));
        REQUIRE(file.open(QIODevice::WriteOnly));
    }
    for (const auto *name : {"missing", "other", "remote"})
        REQUIRE(QDir(dir.path()).mkdir(name));
    scan();
    records().front().second = local("/old");
    records().emplace_back(child("missing"), local("/stale"));
    records().emplace_back(child("other"), local("/sibling"));
    records().emplace_back(child("remote"),
                           MountInfo{.mountPoint = "/network", .fsType = "nfs", .kind = FileSystemType::Network});
    REQUIRE(QDir(dir.path()).rmdir("missing"));
    REQUIRE(QFile::remove(dir.filePath("gone")));
    SUBCASE("no successes leave the cache unchanged") {
        removeFiles({child("gone")});
        CHECK(records().front().second.mountPoint == "/old");
        CHECK(records()[1].second.mountPoint == "/stale");
    }
    SUBCASE("one success refreshes all local paths") {
        removeFiles({child("gone"), child("remove")});
        CHECK_FALSE(QFile::exists(dir.filePath("remove")));
        const auto expected = queryMountInfo(dir.path().toStdString());
        REQUIRE(records().size() == 4);
        CHECK(records().front().second.mountPoint == expected.mountPoint);
        CHECK(records()[1].second.mountPoint.empty());
        CHECK_FALSE(records()[1].second.hasSpace());
        CHECK(records()[2].second.mountPoint == expected.mountPoint);
        CHECK(records()[3].second.mountPoint == "/network");
        CHECK_FALSE(bar.toolTip().contains("/old"));
    }
}

int main(int argc, char **argv) {
    QTemporaryDir config;
    if (!config.isValid()) return 1;
    qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    return doctest::Context(argc, argv).run();
}
