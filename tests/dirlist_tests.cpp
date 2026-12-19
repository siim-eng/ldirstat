#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "dialogtesthelpers.h"
#include "dirlistcolumn.h"
#include "dirlistview.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistmodel.h"
#include "filelist/filelistwindow.h"
#include "fileurlrecorder.h"
#include "mainwindow.h"

#include <QAction>
#include <QCheckBox>
#include <QClipboard>
#include <QDBusConnection>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QScrollBar>
#include <QTableView>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QtTest/qtestmouse.h>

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

void triggerPopupAction(QWidget &timerOwner, const QString &text, const QKeySequence &expectedShortcut, auto openMenu) {
    bool found = false;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &timerOwner, [&found, text, expectedShortcut] {
        auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
        if (!menu) return;
        for (QAction *action : menu->actions()) {
            if (action->text() == text) {
                found = true;
                CHECK(action->shortcut() == expectedShortcut);
                menu->setActiveAction(action);
                press(*menu, Qt::Key_Return);
                return;
            }
        }
        menu->close();
    });
    timer.start(20);
    openMenu();
    waitUntil([&] { return !timer.isActive(); }); // popup() returns immediately, exec() waits.
    REQUIRE(found);
}

QPoint rowPoint(QTableView *table, int row) {
    const QPoint pos = table->visualRect(table->model()->index(row, 0)).center();
    REQUIRE(table->viewport()->rect().contains(pos));
    return table->viewport()->mapTo(table->window(), pos);
}

void clickRow(QTableView *table, int row, Qt::KeyboardModifiers modifiers = {}, Qt::MouseButton button = Qt::LeftButton) {
    QTest::mouseClick(table->window()->windowHandle(), button, modifiers, rowPoint(table, row));
}

template<class T> T *control(QWidget *window, const QString &text) {
    for (auto *widget : window->findChildren<T *>())
        if (widget->text() == text) return widget;
    FAIL("Missing control: " << text.toStdString());
    return nullptr;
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

TEST_CASE("keyboard menus use the focused row, scroll it into view and update selection") {
    test::DialogTestTree tree("/tree");
    const auto first = tree.file(tree.root, "first", 1);
    const auto second = tree.file(tree.root, "second", 1);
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
    press(view, Qt::Key_Down, Qt::ShiftModifier);
    press(view, Qt::Key_Space);
    CHECK(view.selectedEntries() == std::vector{first, second});
    press(view, Qt::Key_End, Qt::ControlModifier);
    auto *scroll = column->findChild<QScrollBar *>();
    REQUIRE(scroll);
    scroll->setValue(0);
    press(view, Qt::Key_F10, Qt::ShiftModifier);
    CHECK(menus == std::vector{second, last});
    CHECK(scroll->value() == scroll->maximum());
    CHECK(view.selectedEntries() == std::vector{last});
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

TEST_CASE("Show in File Manager falls back to opening the containing directory once for a selection") {
    REQUIRE(QDBusConnection::sessionBus().isConnected() == qEnvironmentVariableIsSet("LDIRSTAT_TEST_REAL_BUS"));

    QTemporaryDir root;
    REQUIRE(root.isValid());
    REQUIRE(QDir(root.path()).mkdir("folder"));
    QFile file(root.filePath("file #1.txt"));
    REQUIRE(file.open(QIODevice::WriteOnly));
    file.close();

    MainWindow window;
    window.show();
    auto *view = window.findChild<DirListView *>();
    REQUIRE(view);
    window.scanDirectory(root.path());
    waitUntil([&] { return view->isEnabled(); });
    view->setFocus();
    press(*view, Qt::Key_Home);
    press(*view, Qt::Key_Down, Qt::ShiftModifier);
    REQUIRE(view->selectedEntries().size() == 2);

    test::FileUrlRecorder opened;
    triggerPopupAction(*view, "Show in File Manager", QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O), [&] {
        press(*view, Qt::Key_Space);
    });
    waitUntil([&] { return !opened.urls.isEmpty(); });
    CHECK(opened.urls == QList<QUrl>{QUrl::fromLocalFile(root.path())});
    opened.urls.clear();
    press(*view, Qt::Key_O, Qt::ControlModifier | Qt::ShiftModifier);
    waitUntil([&] { return !opened.urls.isEmpty(); });
    CHECK(opened.urls == QList<QUrl>{QUrl::fromLocalFile(root.path())});
}

TEST_CASE("main window Copy copies files as MIME data and Copy Path copies paths with shortcuts") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    const auto writeFile = [&](const QString &name, const QByteArray &bytes) {
        QFile f(QDir(root.path()).filePath(name));
        REQUIRE(f.open(QIODevice::WriteOnly));
        REQUIRE(f.write(bytes) == bytes.size());
        return QFileInfo(f).absoluteFilePath();
    };
    const QString firstPath = writeFile("first file.txt", QByteArray(8192, 'a'));
    const QString secondPath = writeFile("second.txt", QByteArray(4096, 'b'));

    MainWindow window;
    window.show();
    auto *view = window.findChild<DirListView *>();
    REQUIRE(view);
    window.scanDirectory(root.path());
    waitUntil([&] { return view->isEnabled(); });

    QWidget *target = QApplication::focusWidget();
    press(target ? *target : window, Qt::Key_Home);
    REQUIRE(view->hasFocus());
    REQUIRE(view->selectedEntries().size() == 1);

    QClipboard *clipboard = QGuiApplication::clipboard();
    const auto expectedGnome = [](const QList<QUrl> &urls) {
        QByteArray data("copy");
        for (const QUrl &url : urls) {
            data.append('\n');
            data.append(url.toEncoded());
        }
        return data;
    };

    // Single selection: Ctrl+C copies file MIME data; Ctrl+Alt+C copies path text.
    press(*view, Qt::Key_C, Qt::ControlModifier);
    REQUIRE(clipboard->mimeData() != nullptr);
    const QList<QUrl> oneUrl = {QUrl::fromLocalFile(firstPath)};
    CHECK(clipboard->mimeData()->urls() == oneUrl);
    CHECK(clipboard->mimeData()->data(QStringLiteral("x-special/gnome-copied-files")) == expectedGnome(oneUrl));
    CHECK_FALSE(clipboard->mimeData()->hasFormat(QStringLiteral("text/plain")));

    press(*view, Qt::Key_C, Qt::ControlModifier | Qt::AltModifier);
    CHECK(clipboard->text() == firstPath);
    CHECK_FALSE(clipboard->mimeData()->hasUrls());

    // Multi-selection: Ctrl+C copies all selected files; Ctrl+Alt+C copies newline-joined paths.
    press(*view, Qt::Key_Down, Qt::ShiftModifier);
    REQUIRE(view->selectedEntries().size() == 2);
    const QList<QUrl> twoUrls = {QUrl::fromLocalFile(firstPath), QUrl::fromLocalFile(secondPath)};

    press(*view, Qt::Key_C, Qt::ControlModifier);
    REQUIRE(clipboard->mimeData() != nullptr);
    CHECK(clipboard->mimeData()->urls() == twoUrls);
    CHECK(clipboard->mimeData()->data(QStringLiteral("x-special/gnome-copied-files")) == expectedGnome(twoUrls));

    press(*view, Qt::Key_C, Qt::ControlModifier | Qt::AltModifier);
    CHECK(clipboard->text() == firstPath + QLatin1Char('\n') + secondPath);

    // Directory list context menu shows shortcuts and triggers Copy Path / Copy on the selection.
    clipboard->clear();
    triggerPopupAction(*view, QStringLiteral("Copy Path"), QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_C), [&] {
        press(*view, Qt::Key_Space);
    });
    CHECK(clipboard->text() == firstPath + QLatin1Char('\n') + secondPath);

    clipboard->clear();
    triggerPopupAction(*view, QStringLiteral("Copy"), QKeySequence(Qt::CTRL | Qt::Key_C), [&] { press(*view, Qt::Key_Space); });
    REQUIRE(clipboard->mimeData() != nullptr);
    CHECK(clipboard->mimeData()->urls() == twoUrls);

    // Right-clicking an unselected row replaces the selection so Copy only copies the clicked item.
    press(*view, Qt::Key_Home);
    REQUIRE(view->selectedEntries().size() == 1);
    auto *column = view->findChild<DirListColumn *>();
    REQUIRE(column);
    const QPoint secondRowPos(column->width() / 2, DirListColumn::kRowHeight + DirListColumn::kRowHeight / 2);
    clipboard->clear();
    triggerPopupAction(*view, QStringLiteral("Copy"), QKeySequence(Qt::CTRL | Qt::Key_C), [&] {
        QMouseEvent click(QEvent::MouseButtonPress,
                          secondRowPos,
                          column->mapToGlobal(secondRowPos),
                          Qt::RightButton,
                          Qt::RightButton,
                          Qt::NoModifier);
        QApplication::sendEvent(column, &click);
    });
    REQUIRE(clipboard->mimeData() != nullptr);
    CHECK(clipboard->mimeData()->urls() == QList<QUrl>{QUrl::fromLocalFile(secondPath)});
    CHECK(view->selectedEntries().size() == 1);

    // Filter box keeps normal Ctrl+C text copy and blocks entry shortcuts when unfocused-text.
    auto *filter = view->findChild<QLineEdit *>();
    REQUIRE(filter);
    filter->setFocus();
    filter->setText(QStringLiteral("hello"));
    filter->selectAll();
    press(*filter, Qt::Key_C, Qt::ControlModifier);
    CHECK(clipboard->text() == QStringLiteral("hello"));

    filter->deselect();
    clipboard->setText(QStringLiteral("sentinel"));
    press(*filter, Qt::Key_C, Qt::ControlModifier);
    CHECK(clipboard->text() == QStringLiteral("sentinel"));
    press(*filter, Qt::Key_C, Qt::ControlModifier | Qt::AltModifier);
    CHECK(clipboard->text() == QStringLiteral("sentinel"));
}

TEST_CASE("Find Files supports copying and showing a result in the file manager via shortcuts and right-click menu") {
    test::DialogTestTree tree("/tree");
    const auto sub = tree.dir(tree.root, "sub");
    tree.file(sub, "hello world.txt", 4096);

    FileListHub hub(tree.entries, tree.names, nullptr);
    hub.openWindow(tree.root, tree.root);
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);

    auto *table = window->findChild<QTableView *>();
    auto *search = window->findChild<QLineEdit *>();
    REQUIRE(table);
    REQUIRE(search);
    REQUIRE(table->model()->rowCount() == 1);

    const QString expectedPath = QStringLiteral("/tree/sub/hello world.txt");
    const QUrl expectedUrl = QUrl::fromLocalFile(expectedPath);
    const QByteArray expectedGnome = QByteArray("copy\n") + expectedUrl.toEncoded();
    QClipboard *clipboard = QGuiApplication::clipboard();

    table->setFocus();
    table->setCurrentIndex(table->model()->index(0, 0));
    QApplication::processEvents();

    press(*table, Qt::Key_C, Qt::ControlModifier);
    REQUIRE(clipboard->mimeData() != nullptr);
    CHECK(clipboard->mimeData()->urls() == QList<QUrl>{expectedUrl});
    CHECK(clipboard->mimeData()->data(QStringLiteral("x-special/gnome-copied-files")) == expectedGnome);
    CHECK_FALSE(clipboard->mimeData()->hasFormat(QStringLiteral("text/plain")));

    press(*table, Qt::Key_C, Qt::ControlModifier | Qt::AltModifier);
    CHECK(clipboard->text() == expectedPath);
    CHECK_FALSE(clipboard->mimeData()->hasUrls());

    const auto openTableMenu = [&] {
        const QRect cellRect = table->visualRect(table->model()->index(0, 0));
        emit table->customContextMenuRequested(cellRect.center());
    };

    clipboard->clear();
    triggerPopupAction(*table, QStringLiteral("Copy Path"), QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_C), openTableMenu);
    CHECK(clipboard->text() == expectedPath);

    clipboard->clear();
    triggerPopupAction(*table, QStringLiteral("Copy"), QKeySequence(Qt::CTRL | Qt::Key_C), openTableMenu);
    REQUIRE(clipboard->mimeData() != nullptr);
    CHECK(clipboard->mimeData()->urls() == QList<QUrl>{expectedUrl});

    test::FileUrlRecorder opened;
    triggerPopupAction(*table, "Show in File Manager", QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O), openTableMenu);
    waitUntil([&] { return !opened.urls.isEmpty(); });
    CHECK(opened.urls.takeFirst() == QUrl::fromLocalFile("/tree/sub"));
    press(*table, Qt::Key_O, Qt::ControlModifier | Qt::ShiftModifier);
    waitUntil([&] { return !opened.urls.isEmpty(); });
    CHECK(opened.urls.takeFirst() == QUrl::fromLocalFile("/tree/sub"));

    // Search field keeps normal Ctrl+C text copy.
    search->setFocus();
    search->setText(QStringLiteral("world"));
    search->selectAll();
    press(*search, Qt::Key_C, Qt::ControlModifier);
    CHECK(clipboard->text() == QStringLiteral("world"));

    hub.closeAll();
}

TEST_CASE("Find Files actions process selected paths once in result order across folders") {
    test::DialogTestTree tree("/tree");
    const auto sub = tree.dir(tree.root, "sub");
    auto first = tree.file(sub, "one", 20);
    auto second = tree.file(tree.root, "two", 10);
    tree.entries[first].hardLinks = tree.entries[second].hardLinks = 2;
    tree.entries[tree.file(tree.root, "unknown", 0)].setScanProblem(ScanProblem::StatFailed);
    FileListHub hub(tree.entries, tree.names, nullptr);
    std::vector<EntryRef> shown;
    QObject::connect(&hub, &FileListHub::showEntryRequested, [&](EntryRef ref) { shown.push_back(ref); });
    hub.openWindow(tree.root, tree.root);
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    CHECK(test::waitForPublishedResult(window).contains("≥30 B shown"));
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table);
    CHECK(table->findChildren<QItemSelectionModel *>(Qt::FindDirectChildrenOnly).size() == 1);
    table->setFocus();
    auto *actions = control<QToolButton>(window, "Actions");
    auto *clipboard = QGuiApplication::clipboard();
    clickRow(table, 1);
    clickRow(table, 0, Qt::ControlModifier);
    CHECK(control<QLabel>(window, "2 selected · 30 B")->isVisible());
    press(*table, Qt::Key_Return);
    CHECK(shown == std::vector{first});
    for (const auto key : {Qt::Key_C, Qt::Key_Insert}) {
        clipboard->clear();
        press(*table, key, Qt::ControlModifier);
        REQUIRE(clipboard->mimeData());
        CHECK(clipboard->mimeData()->urls()
              == QList<QUrl>{QUrl::fromLocalFile("/tree/sub/one"), QUrl::fromLocalFile("/tree/two")});
    }
    test::FileUrlRecorder opened;
    press(*table, Qt::Key_O, Qt::ControlModifier | Qt::ShiftModifier);
    waitUntil([&] { return !opened.urls.isEmpty(); });
    CHECK(opened.urls == QList<QUrl>{QUrl::fromLocalFile("/tree/sub")});

    const auto rightClick = [&](int row) {
        clickRow(table, row, {}, Qt::RightButton);
        emit table->customContextMenuRequested(table->visualRect(table->model()->index(row, 0)).center());
    };
    const QKeySequence copyPaths(Qt::CTRL | Qt::ALT | Qt::Key_C);
    triggerPopupAction(*table, "Copy Paths", copyPaths, [&] { rightClick(1); });
    CHECK(clipboard->text() == "/tree/sub/one\n/tree/two");
    CHECK(table->currentIndex().row() == 1);
    triggerPopupAction(*table, "Copy Path", copyPaths, [&] { rightClick(2); });
    CHECK(clipboard->text() == "/tree/unknown");
    CHECK(control<QLabel>(window, "1 selected · ≥0 B")->isVisible());

    triggerPopupAction(*table, "Invert Selection", {}, [&] { actions->click(); });
    CHECK(control<QLabel>(window, "2 selected · 30 B")->isVisible());
    triggerPopupAction(*table, "Select All", QKeySequence::SelectAll, [&] { actions->click(); });
    CHECK(control<QLabel>(window, "3 selected · ≥30 B")->isVisible());
    triggerPopupAction(*table, "Clear Selection", {}, [&] { actions->click(); });
    CHECK_FALSE(table->selectionModel()->hasSelection());
    for (auto *action : actions->menu()->actions()) {
        if (action->text().startsWith("Copy") || action->text().startsWith("Show")) CHECK_FALSE(action->isEnabled());
    }
    clipboard->setText("sentinel");
    press(*table, Qt::Key_C, Qt::ControlModifier);
    press(*table, Qt::Key_Insert, Qt::ControlModifier);
    press(*table, Qt::Key_C, Qt::ControlModifier | Qt::AltModifier);
    CHECK(clipboard->text() == "sentinel");
    hub.closeAll();
}

TEST_CASE("Find Files rejects an entire copy if decoding a path would point to another file") {
    test::DialogTestTree tree("/tree");
    tree.file(tree.root, "a�", 2);
    tree.file(tree.root, "a\xff", 1);
    FileListHub hub(tree.entries, tree.names, nullptr);
    hub.openWindow(tree.root, tree.root);
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table);
    table->setFocus();
    press(*table, Qt::Key_A, Qt::ControlModifier);
    QGuiApplication::clipboard()->setText("sentinel");
    press(*table, Qt::Key_C, Qt::ControlModifier);
    REQUIRE(window->findChild<QMessageBox *>());
    CHECK(QGuiApplication::clipboard()->text() == "sentinel");
    hub.closeAll();
}

TEST_CASE("Find Files keeps the Best matches strip in sync through ranges, drag, invert and re-filter") {
    test::DialogTestTree tree("/tree");
    tree.file(tree.root, "build", 1);
    tree.file(tree.root, "build.txt", 2);
    tree.file(tree.root, "build.log", 3);
    tree.file(tree.root, "other", 4);
    FileListHub hub(tree.entries, tree.names, nullptr);
    hub.openWindow(tree.root, tree.root);
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);
    auto *table = window->findChild<QTableView *>();
    auto *search = window->findChild<QLineEdit *>();
    REQUIRE(table);
    REQUIRE(search);
    search->setText("build");
    press(*search, Qt::Key_Return);
    auto *model = table->model();
    waitUntil([&] { return model->rowCount() == 8; });
    // 0 header, 1 build, 2 build.log, 3 build.txt, 4 header, 5 build.log, 6 build.txt, 7 build
    REQUIRE(model->index(1, 0).data().toString() == "build");
    auto *selection = table->selectionModel();
    const auto checkRows = [&](const std::vector<int> &expected) {
        std::vector<int> actual;
        for (int i = 0; i < model->rowCount(); ++i)
            if (selection->isSelected(model->index(i, 0))) actual.push_back(i);
        CHECK(actual == expected);
    };
    table->setFocus();
    clickRow(table, 1);
    checkRows({1, 7});
    clickRow(table, 7, Qt::ControlModifier);
    checkRows({});
    clickRow(table, 2);
    clickRow(table, 5, Qt::ShiftModifier);
    checkRows({2, 3, 5, 6});
    clickRow(table, 6);
    clickRow(table, 3, Qt::ShiftModifier);
    checkRows({2, 3, 5, 6});
    clickRow(table, 3);
    press(*table, Qt::Key_Down, Qt::ShiftModifier);
    checkRows({2, 3, 5, 6});
    press(*table, Qt::Key_Up, Qt::ShiftModifier);
    checkRows({3, 6});
    QTest::mousePress(window->windowHandle(), Qt::LeftButton, {}, rowPoint(table, 1));
    QTest::mouseMove(window->windowHandle(), rowPoint(table, 2));
    QTest::mouseRelease(window->windowHandle(), Qt::LeftButton, {}, rowPoint(table, 2));
    checkRows({1, 2, 5, 7});

    press(*table, Qt::Key_A, Qt::ControlModifier);
    checkRows({1, 2, 3, 5, 6, 7});
    CHECK(control<QLabel>(window, "3 selected · 6 B")->isVisible());
    clickRow(table, 2, Qt::ControlModifier);
    checkRows({1, 3, 6, 7});
    press(*table, Qt::Key_C, Qt::ControlModifier | Qt::AltModifier);
    CHECK(QGuiApplication::clipboard()->text() == "/tree/build.txt\n/tree/build");
    auto *actions = control<QToolButton>(window, "Actions");
    triggerPopupAction(*table, "Invert Selection", {}, [&] { actions->click(); });
    checkRows({2, 5});
    CHECK(control<QLabel>(window, "1 selected · 3 B")->isVisible());
    // The last main row is selected, so there is no gap after it.
    triggerPopupAction(*table, "Invert Selection", {}, [&] { actions->click(); });
    checkRows({1, 3, 6, 7});
    CHECK(control<QLabel>(window, "2 selected · 3 B")->isVisible());
    triggerPopupAction(*table, "Invert Selection", {}, [&] { actions->click(); });
    checkRows({2, 5});

    auto *rank = control<QCheckBox>(window, "Best matches");
    rank->click();
    waitUntil([&] { return model->rowCount() == 3; });
    checkRows({0});
    CHECK(table->currentIndex().data().toString() == "build.log");
    rank->click();
    waitUntil([&] { return model->rowCount() == 8; });
    checkRows({2, 5});
    search->setFocus();
    press(*search, Qt::Key_A, Qt::ControlModifier);
    CHECK(search->selectedText() == "build");
    checkRows({2, 5});
    search->setText("build.log");
    press(*search, Qt::Key_Return);
    waitUntil([&] { return model->rowCount() == 1; });
    checkRows({});
    hub.closeAll();
}

TEST_CASE("Find Files inverts a selection that a sort split into separate blocks") {
    test::DialogTestTree tree("/tree");
    const std::vector<int> sizes{5, 12, 1, 9, 3, 11, 7, 2, 10, 4, 8, 6};
    for (size_t i = 0; i < sizes.size(); ++i)
        tree.file(tree.root, "f" + std::to_string(10 + i), sizes[i]);
    FileListHub hub(tree.entries, tree.names, nullptr);
    hub.openWindow(tree.root, tree.root);
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table);
    auto *model = qobject_cast<FileListModel *>(table->model());
    REQUIRE(model);
    auto *selection = table->selectionModel();
    const auto sortBy = [&](int column, SortKey key) {
        while (model->snapshot()->sort.key != key) {
            emit table->horizontalHeader()->sectionClicked(column);
            waitUntil([&] { return model->snapshot()->sort.key == key; });
        }
    };
    const auto checkRows = [&](const std::vector<int> &expected) {
        std::vector<int> actual;
        for (int i = 0; i < model->rowCount(); ++i)
            if (selection->isSelected(model->index(i, 0))) actual.push_back(i);
        CHECK(actual == expected);
    };
    auto *actions = control<QToolButton>(window, "Actions");
    const auto invert = [&] {
        triggerPopupAction(*table, "Invert Selection", {}, [&] { actions->click(); });
    };
    table->setFocus();
    sortBy(FileListModel::SizeColumn, SortKey::Size);
    REQUIRE(model->snapshot()->sort.descending);
    clickRow(table, 0);
    clickRow(table, 5, Qt::ShiftModifier);
    CHECK(control<QLabel>(window, "6 selected · 57 B")->isVisible());
    sortBy(FileListModel::NameColumn, SortKey::Name);
    REQUIRE_FALSE(model->snapshot()->sort.descending);
    checkRows({1, 3, 5, 6, 8, 10});
    CHECK(selection->selection().size() == 5);

    // Gaps at both ends of the list.
    invert();
    checkRows({0, 2, 4, 7, 9, 11});
    CHECK(selection->selection().size() == 6);
    CHECK(control<QLabel>(window, "6 selected · 21 B")->isVisible());
    // Selected rows at both ends.
    invert();
    checkRows({1, 3, 5, 6, 8, 10});
    CHECK(selection->selection().size() == 5);
    CHECK(control<QLabel>(window, "6 selected · 57 B")->isVisible());

    press(*table, Qt::Key_A, Qt::ControlModifier);
    invert();
    CHECK_FALSE(selection->hasSelection());
    invert();
    CHECK(selection->selection().size() == 1);
    CHECK(control<QLabel>(window, "12 selected · 78 B")->isVisible());
    hub.closeAll();
}

TEST_CASE("Find Files keeps the scrollbar in place when sorting with no selection") {
    test::DialogTestTree tree("/tree");
    for (int i = 0; i < 100; ++i)
        tree.file(tree.root, "row" + std::to_string(i), i);
    FileListHub hub(tree.entries, tree.names, nullptr);
    hub.openWindow(tree.root, tree.root);
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table);
    auto *model = qobject_cast<FileListModel *>(table->model());
    REQUIRE(model);
    auto *scroll = table->verticalScrollBar();
    REQUIRE(scroll->maximum() > 2);
    for (const int offset : {0, 1, scroll->maximum() / 2, scroll->maximum()}) {
        CAPTURE(offset);
        scroll->setValue(offset);
        if (offset > 0) {
            // Clear Selection leaves a current file that may move far away on sort.
            clickRow(table, table->rowAt(0));
            table->clearSelection();
        }
        REQUIRE_FALSE(table->selectionModel()->hasSelection());
        REQUIRE(scroll->value() == offset);
        const bool descending = model->snapshot()->sort.descending;
        emit table->horizontalHeader()->sectionClicked(FileListModel::SizeColumn);
        waitUntil([&] { return model->snapshot()->sort.descending != descending; });
        CHECK(scroll->value() == offset);
    }
    hub.closeAll();
}

TEST_CASE("Find Files preserves the current file, selection and scroll anchor on sort and clears them on scope changes") {
    test::DialogTestTree tree("/tree");
    tree.file(tree.root, "outside", 200);
    const auto root = tree.dir(tree.root, "sub");
    for (int i = 0; i < 100; ++i)
        tree.file(root, "row" + std::to_string(i), i);
    FileListHub hub(tree.entries, tree.names, nullptr);
    hub.openWindow(tree.root, root);
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table);
    auto *model = qobject_cast<FileListModel *>(table->model());
    REQUIRE(model);
    window->resize(720, 440);
    table->setFocus();
    press(*table, Qt::Key_A, Qt::ControlModifier);
    CHECK(control<QLabel>(window, "100 selected · 4.8 KB")->isVisible());
    CHECK(table->selectionModel()->selection().size() == 1);
    table->scrollTo(model->index(40, 0), QAbstractItemView::PositionAtTop);
    clickRow(table, 42);
    clickRow(table, 44, Qt::ControlModifier);
    const auto sort = [&] {
        emit table->horizontalHeader()->sectionClicked(FileListModel::SizeColumn);
    };
    auto *horizontal = table->horizontalScrollBar();
    REQUIRE(horizontal->maximum() > 0);
    horizontal->setValue(horizontal->maximum());
    sort();
    emit table->customContextMenuRequested(table->visualRect(model->index(44, FileListModel::PermissionsColumn)).center());
    auto *menu = control<QToolButton>(window, "Actions")->menu();
    REQUIRE(menu->isVisible());
    waitUntil([&] { return !model->snapshot()->sort.descending; });
    CHECK_FALSE(menu->isVisible());
    CHECK(table->rowAt(0) == 59);
    CHECK(horizontal->value() == horizontal->maximum());
    horizontal->setValue(0);
    CHECK(table->currentIndex().row() == 55);
    CHECK(control<QLabel>(window, "2 selected · 112 B")->isVisible());
    // The offscreen plugin can leave the window inactive after a popup closes during a reset.
    window->activateWindow();
    table->setFocus();
    waitUntil([&] { return table->hasFocus(); });
    press(*table, Qt::Key_C, Qt::ControlModifier | Qt::AltModifier);
    CHECK(QGuiApplication::clipboard()->text() == "/tree/sub/row55\n/tree/sub/row57");
    control<QCheckBox>(window, "Filename only")->click();
    CHECK_FALSE(table->selectionModel()->hasSelection());
    CHECK(table->rowAt(0) == 0);
    press(*table, Qt::Key_A, Qt::ControlModifier);
    sort();
    waitUntil([&] { return model->snapshot()->sort.descending; });
    CHECK(table->rowAt(0) == 0);
    CHECK(control<QLabel>(window, "100 selected · 4.8 KB")->isVisible());
    table->scrollTo(model->index(40, 0), QAbstractItemView::PositionAtTop);
    sort();
    control<QCheckBox>(window, "Filename only")->click();
    waitUntil([&] { return !model->snapshot()->sort.descending; });
    CHECK(table->rowAt(0) == 0);
    CHECK_FALSE(table->selectionModel()->hasSelection());
    sort();
    auto *search = window->findChild<QLineEdit *>();
    search->setText("row55");
    press(*search, Qt::Key_Return);
    waitUntil([&] { return model->rowCount() == 1; });
    CHECK_FALSE(table->selectionModel()->hasSelection());
    clickRow(table, 0);
    emit table->customContextMenuRequested(table->visualRect(model->index(0, 0)).center());
    REQUIRE(menu->isVisible());
    hub.closeAll();
    CHECK_FALSE(menu->isVisible());
}

TEST_CASE("Find Files clears selection when Delete clears a Type or Modified filter") {
    test::DialogTestTree tree("/tree");
    tree.file(tree.root, "clip.mp4", 10, 100);
    tree.file(tree.root, "note.txt", 5, 100);
    tree.file(tree.root, "old.txt", 1, 50);
    FileListHub hub(tree.entries, tree.names, nullptr);
    hub.openWindow(tree.root, tree.root, TypeFilter::byCategory(FileCategory::Video), ModifiedTimeRange{90, 110});
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table);
    const auto clear = [&](const QString &label, int before) {
        REQUIRE(table->model()->rowCount() == before);
        clickRow(table, 0);
        REQUIRE(table->selectionModel()->hasSelection());
        auto *button = control<QToolButton>(window, label);
        button->setFocus();
        press(*button, Qt::Key_Delete);
        waitUntil([&] { return table->model()->rowCount() == before + 1; });
        CHECK_FALSE(table->selectionModel()->hasSelection());
    };
    clear("Video", 1);
    clear("Custom range", 2);
    hub.closeAll();
}

int main(int argc, char **argv) {
    QTemporaryDir config;
    if (!config.isValid()) return 1;
    qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
    // Only the isolated dbus-run-session test supplies a connected bus.
    if (!qEnvironmentVariableIsSet("LDIRSTAT_TEST_REAL_BUS"))
        qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + config.filePath("no-bus").toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
