#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "direntrystore.h"
#include "entrytooltip.h"
#include "filecategorizer.h"
#include "filecategorystatsdialog.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistwindow.h"
#include "namestore.h"
#include "themecolors.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QTableView>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>

#include <chrono>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace {

using namespace ldirstat;

struct Tree {
    DirEntryStore entries;
    NameStore names;
    DirEntryStore::AppendCursor entryCursor;
    NameStore::AppendCursor nameCursor;
    std::unordered_map<uint32_t, EntryRef> lastChild;
    EntryRef root;

    explicit Tree(std::string_view rootName) {
        entryCursor = entries.allocateAppendCursor();
        nameCursor = names.allocateAppendCursor();
        root = add(kNoEntry, rootName, EntryType::Directory);
    }

    EntryRef add(EntryRef parent, std::string_view name, EntryType type) {
        const EntryRef ref = entries.add(entryCursor);
        REQUIRE(ref.valid());
        DirEntry &entry = entries[ref];
        entry.type = type;
        entry.name = names.add(nameCursor, name);
        entry.parent = parent;
        if (!parent.valid()) return ref;
        DirEntry &parentEntry = entries[parent];
        auto it = lastChild.find(parent.value);
        if (it == lastChild.end())
            parentEntry.firstChild = ref;
        else
            entries[it->second].nextSibling = ref;
        lastChild[parent.value] = ref;
        ++parentEntry.childCount;
        return ref;
    }

    EntryRef dir(EntryRef parent, std::string_view name) { return add(parent, name, EntryType::Directory); }

    EntryRef file(EntryRef parent, std::string_view name, uint64_t size, EntryType type = EntryType::File) {
        const EntryRef ref = add(parent, name, type);
        DirEntry &entry = entries[ref];
        entry.allocatedSize = size;
        entry.apparentSize = size;
        entry.hardLinks = type == EntryType::File ? 1 : 0;
        if (type == EntryType::File) entry.fileType = FileCategorizer::categorize(name);
        return ref;
    }
};

struct SampleTree : Tree {
    SampleTree()
        : Tree("/archive") {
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

FileListWindow *findOpenFileListWindow() {
    for (QWidget *widget : QApplication::topLevelWidgets()) {
        if (auto *window = qobject_cast<FileListWindow *>(widget); window && window->isVisible()) return window;
    }
    return nullptr;
}

void waitForPublishedResult(FileListWindow *window) {
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table != nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        for (const QLabel *label : window->findChildren<QLabel *>()) {
            if (label->text().contains(QStringLiteral("shown"))) return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    FAIL("Timed out waiting for FileListWindow to publish results");
}

} // namespace

TEST_CASE("FileCategoryStatsDialog selects the first populated category and accepts via Find Files") {
    SampleTree tree;
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);

    auto *treeWidget = dialog.findChild<QTreeWidget *>();
    REQUIRE(treeWidget != nullptr);
    QPushButton *findButton = findAcceptButton(dialog);
    REQUIRE(findButton != nullptr);

    CHECK(dialog.selectedTypeFilter() == TypeFilter::none());
    REQUIRE(treeWidget->currentItem() != nullptr);
    CHECK(treeWidget->currentItem()->text(1) == QString::fromUtf8(FileCategorizer::displayCategoryName(FileCategory::Video)));
    CHECK(findButton->isEnabled());

    findButton->click();
    CHECK(dialog.result() == QDialog::Accepted);
    CHECK(dialog.selectedTypeFilter() == TypeFilter::byCategory(FileCategory::Video));
}

TEST_CASE("FileCategoryStatsDialog accepts a child file type via Enter and rejects empty categories") {
    SampleTree tree;
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);
    dialog.show();
    QCoreApplication::processEvents();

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
    CHECK(dialog.result() == 0);
    CHECK(dialog.selectedTypeFilter() == TypeFilter::none());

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
    CHECK(dialog.result() == QDialog::Accepted);
    CHECK(dialog.selectedTypeFilter() == TypeFilter::byType(FileType::ExtMkv));
}

TEST_CASE("FileCategoryStatsDialog context menu launches populated rows and disables empty rows") {
    SampleTree tree;
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());

    SUBCASE("empty category disables Find Files in the context menu") {
        FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);
        dialog.show();
        QCoreApplication::processEvents();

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
        CHECK(dialog.result() == 0);
        CHECK(dialog.selectedTypeFilter() == TypeFilter::none());
    }

    SUBCASE("populated category accepts from the context menu") {
        FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);
        dialog.show();
        QCoreApplication::processEvents();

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
        CHECK(dialog.result() == QDialog::Accepted);
        CHECK(dialog.selectedTypeFilter() == TypeFilter::byCategory(FileCategory::Image));
    }
}

TEST_CASE("FileCategoryStatsDialog disables Find Files when the directory has no regular files") {
    Tree tree("/empty");
    tree.file(tree.root, "only-link", 0, EntryType::Symlink);
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    FileCategoryStatsDialog dialog(tree.entries, tree.names, tree.root, colors);

    auto *treeWidget = dialog.findChild<QTreeWidget *>();
    REQUIRE(treeWidget != nullptr);
    QPushButton *findButton = findAcceptButton(dialog);
    REQUIRE(findButton != nullptr);

    CHECK(treeWidget->selectedItems().isEmpty());
    CHECK_FALSE(findButton->isEnabled());
    dialog.reject();
    CHECK(dialog.selectedTypeFilter() == TypeFilter::none());
}

TEST_CASE("FileListHub::openWindow applies an initial TypeFilter on cold and warm indexes") {
    SampleTree tree;
    FileListHub hub(tree.entries, tree.names, nullptr);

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
