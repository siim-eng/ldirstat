#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "dialogtesthelpers.h"
#include "entrytooltip.h"
#include "filecategorizer.h"
#include "filecategorystatsdialog.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistwindow.h"
#include "themecolors.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QKeyEvent>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QTableView>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>

#include <vector>

namespace {

using namespace ldirstat;
using ldirstat::test::DialogTestTree;
using ldirstat::test::findOpenFileListWindow;
using ldirstat::test::waitForPublishedResult;

struct SampleTree : DialogTestTree {
    SampleTree()
        : DialogTestTree("/archive") {
        const EntryRef clips = dir(root, "clips");
        file(clips, "master.mp4", 4096);
        file(clips, "take.mkv", 2048);
        file(root, "cover.png", 1024);
        file(root, "link.mp4", 0, EntryType::Symlink);
    }
};

QPushButton *findAcceptButton(QDialog &dialog) {
    auto *buttons = dialog.findChild<QDialogButtonBox *>();
    REQUIRE(buttons != nullptr);
    for (QAbstractButton *button : buttons->buttons()) {
        if (buttons->buttonRole(button) == QDialogButtonBox::AcceptRole) return qobject_cast<QPushButton *>(button);
    }
    return nullptr;
}

QTreeWidgetItem *findTopLevelRow(QTreeWidget *tree, const QString &label) {
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = tree->topLevelItem(i);
        if (item->text(1) == label) return item;
    }
    return nullptr;
}

} // namespace

TEST_CASE("FileCategoryStatsDialog selects the first populated category and emits findFilesRequested without closing") {
    SampleTree tree;
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);
    dialog.show();
    QCoreApplication::processEvents();

    auto *treeWidget = dialog.findChild<QTreeWidget *>();
    REQUIRE(treeWidget != nullptr);
    QPushButton *findButton = findAcceptButton(dialog);
    REQUIRE(findButton != nullptr);

    std::vector<TypeFilter> requested;
    QObject::connect(&dialog, &FileCategoryStatsDialog::findFilesRequested, [&](TypeFilter filter) {
        requested.push_back(filter);
    });

    CHECK_FALSE(dialog.isModal());
    REQUIRE(treeWidget->currentItem() != nullptr);
    CHECK(treeWidget->currentItem()->text(1) == QString::fromUtf8(FileCategorizer::displayCategoryName(FileCategory::Video)));
    CHECK(findButton->isEnabled());

    findButton->click();
    CHECK(dialog.isVisible());
    REQUIRE(requested.size() == 1);
    CHECK(requested.front() == TypeFilter::byCategory(FileCategory::Video));
}

TEST_CASE("FileCategoryStatsDialog launches a child file type via Enter while staying open and ignores empty categories") {
    SampleTree tree;
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);
    dialog.show();
    QCoreApplication::processEvents();

    std::vector<TypeFilter> requested;
    QObject::connect(&dialog, &FileCategoryStatsDialog::findFilesRequested, [&](TypeFilter filter) {
        requested.push_back(filter);
    });

    auto *treeWidget = dialog.findChild<QTreeWidget *>();
    REQUIRE(treeWidget != nullptr);
    QPushButton *findButton = findAcceptButton(dialog);
    REQUIRE(findButton != nullptr);

    QTreeWidgetItem *emptyCategory =
        findTopLevelRow(treeWidget, QString::fromUtf8(FileCategorizer::displayCategoryName(FileCategory::Document)));
    REQUIRE(emptyCategory != nullptr);
    treeWidget->setCurrentItem(emptyCategory);
    CHECK_FALSE(findButton->isEnabled());

    QKeyEvent enterOnEmpty(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(treeWidget, &enterOnEmpty);
    CHECK(dialog.isVisible());
    CHECK(requested.empty());

    treeWidget->clearSelection();
    CHECK_FALSE(findButton->isEnabled());

    QTreeWidgetItem *videoCategory =
        findTopLevelRow(treeWidget, QString::fromUtf8(FileCategorizer::displayCategoryName(FileCategory::Video)));
    REQUIRE(videoCategory != nullptr);
    videoCategory->setExpanded(true);
    QTreeWidgetItem *mkvRow = nullptr;
    for (int i = 0; i < videoCategory->childCount(); ++i) {
        if (videoCategory->child(i)->text(1) == formatFileTypeLabel(FileType::ExtMkv)) mkvRow = videoCategory->child(i);
    }
    REQUIRE(mkvRow != nullptr);

    treeWidget->setCurrentItem(mkvRow);
    CHECK(findButton->isEnabled());
    QKeyEvent enterOnMkv(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(treeWidget, &enterOnMkv);
    CHECK(dialog.isVisible());
    REQUIRE(requested.size() == 1);
    CHECK(requested.front() == TypeFilter::byType(FileType::ExtMkv));
}

TEST_CASE("FileCategoryStatsDialog context menu launches populated rows without closing and disables empty rows") {
    SampleTree tree;
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());

    SUBCASE("empty category disables Find Files in the context menu") {
        FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);
        dialog.show();
        QCoreApplication::processEvents();

        std::vector<TypeFilter> requested;
        QObject::connect(&dialog, &FileCategoryStatsDialog::findFilesRequested, [&](TypeFilter filter) {
            requested.push_back(filter);
        });

        auto *treeWidget = dialog.findChild<QTreeWidget *>();
        REQUIRE(treeWidget != nullptr);
        QTreeWidgetItem *emptyCategory =
            findTopLevelRow(treeWidget, QString::fromUtf8(FileCategorizer::displayCategoryName(FileCategory::Document)));
        REQUIRE(emptyCategory != nullptr);
        treeWidget->scrollToItem(emptyCategory);
        const QPoint pos = treeWidget->visualItemRect(emptyCategory).center();

        bool sawMenu = false;
        bool actionEnabled = true;
        QTimer::singleShot(0, [&]() {
            if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                sawMenu = true;
                REQUIRE(menu->actions().size() == 1);
                actionEnabled = menu->actions().front()->isEnabled();
                menu->close();
            }
        });
        emit treeWidget->customContextMenuRequested(pos);
        CHECK(sawMenu);
        CHECK_FALSE(actionEnabled);
        CHECK(dialog.isVisible());
        CHECK(requested.empty());
    }

    SUBCASE("populated category emits findFilesRequested from the context menu and stays open") {
        FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);
        dialog.show();
        QCoreApplication::processEvents();

        std::vector<TypeFilter> requested;
        QObject::connect(&dialog, &FileCategoryStatsDialog::findFilesRequested, [&](TypeFilter filter) {
            requested.push_back(filter);
        });

        auto *treeWidget = dialog.findChild<QTreeWidget *>();
        REQUIRE(treeWidget != nullptr);
        QTreeWidgetItem *imageCategory =
            findTopLevelRow(treeWidget, QString::fromUtf8(FileCategorizer::displayCategoryName(FileCategory::Image)));
        REQUIRE(imageCategory != nullptr);
        treeWidget->scrollToItem(imageCategory);
        const QPoint pos = treeWidget->visualItemRect(imageCategory).center();

        bool sawMenu = false;
        QTimer::singleShot(0, [&]() {
            if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                sawMenu = true;
                REQUIRE(menu->actions().size() == 1);
                CHECK(menu->actions().front()->isEnabled());
                menu->setActiveAction(menu->actions().front());
                QKeyEvent trigger(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                QApplication::sendEvent(menu, &trigger);
            }
        });
        emit treeWidget->customContextMenuRequested(pos);
        CHECK(sawMenu);
        CHECK(dialog.isVisible());
        REQUIRE(requested.size() == 1);
        CHECK(requested.front() == TypeFilter::byCategory(FileCategory::Image));
    }
}

TEST_CASE("FileCategoryStatsDialog disables Find Files when the directory has no regular files") {
    DialogTestTree tree("/empty");
    tree.file(tree.root, "only-link", 0, EntryType::Symlink);
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);

    int requestedCount = 0;
    QObject::connect(&dialog, &FileCategoryStatsDialog::findFilesRequested, [&](TypeFilter) { ++requestedCount; });

    auto *treeWidget = dialog.findChild<QTreeWidget *>();
    REQUIRE(treeWidget != nullptr);
    QPushButton *findButton = findAcceptButton(dialog);
    REQUIRE(findButton != nullptr);

    CHECK(treeWidget->selectedItems().isEmpty());
    CHECK_FALSE(findButton->isEnabled());
    dialog.reject();
    CHECK(requestedCount == 0);
}

TEST_CASE("FileListHub tracks stats windows, returns to opener on close, and closes them on closeAll") {
    SampleTree tree;
    tree.entries[tree.root].flags = DirEntry::kIncompleteSubtreeFlag;
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);

    QPointer<FileCategoryStatsDialog> dialog = new FileCategoryStatsDialog(tree.entries, tree.names, tree.root, colors);
    hub.trackWindow(dialog);
    QObject::connect(dialog, &FileCategoryStatsDialog::findFilesRequested, &hub, [&](TypeFilter filter) {
        hub.openWindow(tree.root, tree.root, filter, std::nullopt, dialog);
    });
    dialog->show();
    dialog->activateWindow();
    QCoreApplication::processEvents();
    CHECK_FALSE(dialog->testAttribute(Qt::WA_QuitOnClose));

    // Launch a file list; dialog stays open and file list becomes active.
    QPushButton *findButton = findAcceptButton(*dialog);
    REQUIRE(findButton != nullptr);
    findButton->click();
    QCoreApplication::processEvents();
    CHECK(dialog->isVisible());
    FileListWindow *window = findOpenFileListWindow();
    REQUIRE(window != nullptr);
    CHECK(QApplication::activeWindow() == window);
    CHECK(ldirstat::test::hasCoverageWarning(*dialog));
    CHECK(ldirstat::test::hasCoverageWarning(*window));

    // Closing the file list brings the stats dialog back to the front.
    window->close();
    QCoreApplication::processEvents();
    REQUIRE(dialog != nullptr);
    CHECK(dialog->isVisible());
    CHECK(QApplication::activeWindow() == dialog.data());

    // Closing the dialog before its file list does not crash or reopen the dialog.
    findButton->click();
    QCoreApplication::processEvents();
    FileListWindow *secondWindow = findOpenFileListWindow();
    REQUIRE(secondWindow != nullptr);
    dialog->reject();
    QCoreApplication::processEvents();
    CHECK(dialog == nullptr);
    secondWindow->close();
    QCoreApplication::processEvents();

    // closeAll() closes tracked windows as well as file list windows.
    QPointer<FileCategoryStatsDialog> tracked = new FileCategoryStatsDialog(tree.entries, tree.names, tree.root, colors);
    hub.trackWindow(tracked);
    tracked->show();
    QCoreApplication::processEvents();
    CHECK(tracked->isVisible());

    hub.closeAll();
    QCoreApplication::processEvents();
    CHECK(tracked == nullptr);
}

TEST_CASE("FileListHub::openWindow applies an initial TypeFilter on cold and warm indexes") {
    SampleTree tree;
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);

    // Cold index: category filter (Video -> master.mp4 and take.mkv, excluding cover.png and link.mp4).
    hub.openWindow(tree.root, tree.root, TypeFilter::byCategory(FileCategory::Video));
    FileListWindow *videoWindow = findOpenFileListWindow();
    REQUIRE(videoWindow != nullptr);
    const QList<QToolButton *> videoButtons = videoWindow->findChildren<QToolButton *>();
    REQUIRE(videoButtons.size() >= 1);
    CHECK(videoButtons.front()->text() == QString::fromUtf8(FileCategorizer::displayCategoryName(FileCategory::Video)));

    waitForPublishedResult(videoWindow);
    auto *videoTable = videoWindow->findChild<QTableView *>();
    REQUIRE(videoTable != nullptr);
    CHECK(videoTable->model()->rowCount() == 2);
    videoWindow->close();
    QCoreApplication::processEvents();

    // Warm index: exact file type filter (ExtMkv -> take.mkv only).
    REQUIRE(hub.index() != nullptr);
    hub.openWindow(tree.root, tree.root, TypeFilter::byType(FileType::ExtMkv));
    FileListWindow *mkvWindow = findOpenFileListWindow();
    REQUIRE(mkvWindow != nullptr);
    const QList<QToolButton *> mkvButtons = mkvWindow->findChildren<QToolButton *>();
    REQUIRE(mkvButtons.size() >= 1);
    CHECK(mkvButtons.front()->text() == formatFileTypeLabel(FileType::ExtMkv));

    waitForPublishedResult(mkvWindow);
    auto *mkvTable = mkvWindow->findChild<QTableView *>();
    REQUIRE(mkvTable != nullptr);
    REQUIRE(mkvTable->model()->rowCount() == 1);
    CHECK(mkvTable->model()->index(0, 0).data().toString() == QStringLiteral("take.mkv"));

    hub.closeAll();
    QCoreApplication::processEvents();
}

int main(int argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
