#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "dialogtesthelpers.h"
#include "dirlistcolumn.h"
#include "dirlistview.h"
#include "mainwindow.h"

#include <QDir>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QTimer>

#include <chrono>
#include <thread>
#include <vector>

using namespace ldirstat;

namespace {

void press(QWidget &widget, Qt::Key key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QKeyEvent event(QEvent::KeyPress, key, modifiers, key == Qt::Key_Space ? " " : "");
    QApplication::sendEvent(&widget, &event);
}

void waitUntil(auto ready) {
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < 5000) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(ready());
}

DirListColumn *showTree(DirListView &view, const test::DialogTestTree &tree) {
    view.resize(900, 300);
    view.setRoot(tree.entries, tree.names, tree.root);
    view.show();
    view.setFocus();
    QApplication::processEvents();
    auto *column = view.findChild<DirListColumn *>();
    REQUIRE(column);
    return column;
}

} // namespace

TEST_CASE("paging and range selection use the filtered rows and the current viewport") {
    test::DialogTestTree tree("/tree");
    std::vector<EntryRef> visible;
    for (int i = 0; i < 80; ++i) {
        tree.file(tree.root, "hidden", 1);
        visible.push_back(tree.file(tree.root, "match", 1));
    }
    DirListView view;
    auto *column = showTree(view, tree);
    auto *filter = column->findChild<QLineEdit *>();
    REQUIRE(filter);
    filter->setText("match");
    waitUntil([&] { return column->rowCount() == 80; });

    auto *scroll = column->findChild<QScrollBar *>();
    REQUIRE(scroll);
    const int page = scroll->pageStep() / DirListColumn::kRowHeight;
    REQUIRE(page > 1);
    press(view, Qt::Key_Home);
    CHECK(column->focusedRef() == visible.front());
    press(view, Qt::Key_PageDown, Qt::ShiftModifier);
    CHECK(column->focusedIndex() == page);
    CHECK(view.selectedEntries() == std::vector<EntryRef>(visible.begin(), visible.begin() + page + 1));
    const auto selection = view.selectedEntries();
    press(view, Qt::Key_End, Qt::ControlModifier);
    CHECK(column->focusedRef() == visible.back());
    CHECK(view.selectedEntries() == selection);
    press(view, Qt::Key_PageDown);
    CHECK(view.selectedEntries() == std::vector{visible.back()});
    view.resize(900, 400);
    QApplication::processEvents();
    const int newPage = scroll->pageStep() / DirListColumn::kRowHeight;
    REQUIRE(newPage > page);
    press(view, Qt::Key_PageUp, Qt::ControlModifier);
    CHECK(column->focusedIndex() == 79 - newPage);
    CHECK(view.selectedEntries() == std::vector{visible.back()});
    press(view, Qt::Key_Home, Qt::ShiftModifier);
    CHECK(column->selectionCount() == 80 - newPage);
    press(view, Qt::Key_PageUp);
    CHECK(view.selectedEntries() == std::vector{visible.front()});
}

TEST_CASE("Enter and Backspace traverse columns and leave files and empty columns alone") {
    test::DialogTestTree tree("/tree");
    const auto dir = tree.dir(tree.root, "dir");
    const auto file = tree.file(dir, "file", 1);
    const auto empty = tree.dir(tree.root, "empty");
    DirListView view;
    showTree(view, tree);
    press(view, Qt::Key_Home);
    press(view, Qt::Key_Return);
    CHECK(view.selectedEntries() == std::vector{file});
    press(view, Qt::Key_Return);
    CHECK(view.selectedEntries() == std::vector{file});
    press(view, Qt::Key_Backspace);
    CHECK(view.selectedEntries() == std::vector{dir});
    press(view, Qt::Key_End);
    press(view, Qt::Key_Enter, Qt::KeypadModifier);
    press(view, Qt::Key_PageDown);
    CHECK(view.selectedEntries().empty());
    press(view, Qt::Key_Backspace);
    CHECK(view.selectedEntries() == std::vector{empty});
}

TEST_CASE("keyboard menus use the focused row, scroll it into view and preserve selection") {
    test::DialogTestTree tree("/tree");
    const auto first = tree.file(tree.root, "first", 1);
    for (int i = 0; i < 40; ++i)
        tree.file(tree.root, "middle", 1);
    const auto last = tree.file(tree.root, "last", 1);
    DirListView view;
    auto *column = showTree(view, tree);
    std::vector<EntryRef> menus;
    QObject::connect(&view, &DirListView::contextMenuRequested, [&](EntryRef ref, QPoint pos) {
        menus.push_back(ref);
        CHECK(column->rect().contains(column->mapFromGlobal(pos)));
    });
    press(view, Qt::Key_Space);
    CHECK(menus.empty());
    press(view, Qt::Key_Down);
    press(view, Qt::Key_Space);
    press(view, Qt::Key_End, Qt::ControlModifier);
    auto *scroll = column->findChild<QScrollBar *>();
    REQUIRE(scroll);
    scroll->setValue(0);
    press(view, Qt::Key_F10, Qt::ShiftModifier);
    CHECK(menus == std::vector{first, last});
    CHECK(scroll->value() == scroll->maximum());
    CHECK(view.selectedEntries() == std::vector{first, last});
}

TEST_CASE("main window leaves editing keys to the filter and F5 rescans the original root") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    QDir dir(root.path());
    REQUIRE(dir.mkpath("child/nested"));
    MainWindow window;
    window.show();
    auto *view = window.findChild<DirListView *>();
    REQUIRE(view);
    window.scanDirectory(root.path());
    waitUntil([&] { return view->isEnabled(); });
    QWidget *target = QApplication::focusWidget();
    press(target ? *target : window, Qt::Key_Down);
    REQUIRE(view->hasFocus());
    REQUIRE(view->selectedEntries().size() == 1);
    auto *filter = view->findChild<QLineEdit *>();
    REQUIRE(filter);
    filter->setFocus();
    press(*filter, Qt::Key_Space);
    CHECK(filter->text() == " ");
    press(*filter, Qt::Key_Backspace);
    press(*filter, Qt::Key_Return);
    CHECK(filter->text().isEmpty());
    CHECK(filter->hasFocus());
    view->setFocus();
    bool opened = false;
    // Give the offscreen platform time to activate the popup before dismissing it.
    QTimer::singleShot(20, view, [&opened] {
        if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
            opened = true;
            press(*menu, Qt::Key_Escape);
        }
    });
    press(*view, Qt::Key_Space);
    REQUIRE(opened);
    CHECK(window.isVisible());
    CHECK(QApplication::activePopupWidget() == nullptr);
    CHECK(view->hasFocus());
    press(*view, Qt::Key_Return);
    REQUIRE(view->findChildren<DirListColumn *>().size() == 3);
    REQUIRE(dir.mkdir("added"));
    press(*view, Qt::Key_F5);
    REQUIRE_FALSE(view->isEnabled());
    waitUntil([&] { return view->isEnabled(); });
    auto *column = view->findChild<DirListColumn *>();
    REQUIRE(column);
    CHECK(column->rowCount() == 2);
}

int main(int argc, char **argv) {
    QTemporaryDir config;
    if (!config.isValid()) return 1;
    qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
