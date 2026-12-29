#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "dialogtesthelpers.h"
#include "dirlistcolumn.h"
#include "dirlistview.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistmodel.h"
#include "filelist/filelistwindow.h"
#include "filelist/filetypepicker.h"
#include "fileremoval.h"
#include "fileurlrecorder.h"
#include "mainwindow.h"

#include <QAction>
#include <QCheckBox>
#include <QClipboard>
#include <QDBusConnection>
#include <QDBusPendingCallWatcher>
#include <QDialogButtonBox>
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
#include <QPushButton>
#include <QScrollBar>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QWheelEvent>

#include <sys/stat.h>

#include <chrono>
#include <limits>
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

TEST_CASE("a directory with very many entries can be scrolled and filtered to its last row") {
    test::DialogTestTree tree("/tree");
    constexpr int kCount = 300'000;
    EntryRef last;
    for (int i = 0; i < kCount; ++i)
        last = tree.file(tree.root, i + 1 < kCount ? "file" : "last", 1);
    DirListView view;
    auto *column = showTree(view, tree);
    CHECK(column->rowCount() == kCount);
    press(view, Qt::Key_End);
    CHECK(column->focusedRef() == last);
    const auto *bar = column->findChild<QScrollBar *>();
    CHECK(bar->value() == bar->maximum());
    CHECK(bar->maximum() + bar->pageStep() == kCount * DirListColumn::kRowHeight);
    column->findChild<QLineEdit *>()->setText("last");
    waitUntil([&] { return column->rowCount() == 1; });
    CHECK(column->refAtRow(0) == last);
}

TEST_CASE("scrolling reaches every row, also with more pixels than an int can hold") {
    static constexpr int kView = 100;
    const auto check = [](int rows, int step) {
        CAPTURE(rows);
        const RowScroll scroll{.rows = rows, .rowHeight = DirListColumn::kRowHeight, .viewHeight = kView};
        CHECK(scroll.pixelsPerStep() == step);
        const int bottom = scroll.valueToShow(rows - 1, 0);
        CHECK(bottom == scroll.maximum());
        CHECK(scroll.rowAt(kView - 1, bottom) >= rows - 1);
        CHECK(scroll.rowTop(rows - 1, bottom) >= 0);
        CHECK(scroll.rowTop(rows - 1, bottom) + scroll.rowHeight <= kView);
        CHECK(scroll.valueToShow(rows - 1, bottom) == bottom);
        CHECK(scroll.valueToShow(0, bottom) == 0);

        int rest = 0;
        CHECK(scroll.valueAfterWheel(bottom, -120, rest) == bottom);
        CHECK(scroll.valueAfterWheel(bottom, std::numeric_limits<int>::min(), rest) == bottom);
        rest = 0;
        CHECK(scroll.valueAfterWheel(0, 120, rest) == 0);
        rest = 0;
        CHECK(scroll.valueAfterWheel(bottom, 120, rest) == bottom - 120 / step);
        // Small movements of a touchpad add up.
        rest = 0;
        int value = bottom;
        for (int i = 0; i < scroll.rowHeight; ++i)
            value = scroll.valueAfterWheel(value, 1, rest);
        CHECK(value == bottom - scroll.rowHeight / step);
    };
    check(1000, 1);
    check(97'612'893, 1); // the last count whose pixels fit
    check(97'612'894, DirListColumn::kRowHeight);
    check(std::numeric_limits<int>::max(), DirListColumn::kRowHeight);
}

TEST_CASE("the wheel stops at both ends of a directory list") {
    test::DialogTestTree tree("/tree");
    for (int i = 0; i < 100; ++i)
        tree.file(tree.root, "file", 1);
    DirListView view;
    auto *column = showTree(view, tree);
    const auto *bar = column->findChild<QScrollBar *>();
    const auto wheel = [&](int delta) {
        QWheelEvent event({10, 10},
                          column->mapToGlobal(QPointF(10, 10)),
                          {},
                          {0, delta},
                          Qt::NoButton,
                          Qt::NoModifier,
                          Qt::NoScrollPhase,
                          false);
        QApplication::sendEvent(column, &event);
    };
    wheel(-120);
    CHECK(bar->value() == 120);
    wheel(-1'000'000);
    CHECK(bar->value() == bar->maximum());
    wheel(-120);
    CHECK(bar->value() == bar->maximum());
    wheel(1'000'000);
    CHECK(bar->value() == 0);
}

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

// Only a connected bus without a file manager replies later, with an error.
TEST_CASE("Show in File Manager opens nothing if another scan starts before the reply"
          * doctest::skip(!qEnvironmentVariableIsSet("LDIRSTAT_TEST_REAL_BUS"))) {
    REQUIRE(QDBusConnection::sessionBus().isConnected());
    QTemporaryDir root;
    REQUIRE(root.isValid());
    REQUIRE(QDir(root.path()).mkdir("folder"));
    MainWindow window;
    window.show();
    auto *view = window.findChild<DirListView *>();
    window.scanDirectory(root.path());
    waitUntil([&] { return view->isEnabled(); });
    view->setFocus();
    press(*view, Qt::Key_Home);

    const test::FileUrlRecorder opened;
    press(*view, Qt::Key_O, Qt::ControlModifier | Qt::ShiftModifier);
    REQUIRE(window.findChild<QDBusPendingCallWatcher *>());
    window.scanDirectory(root.path());
    waitUntil([&] { return view->isEnabled() && !window.findChild<QDBusPendingCallWatcher *>(); });
    CHECK(opened.urls.isEmpty());
}

TEST_CASE("a failed rescan drops a filter that was still pending") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    REQUIRE(QDir(root.path()).mkpath("scan/child/nested"));
    MainWindow window;
    window.show();
    auto *view = window.findChild<DirListView *>();
    window.scanDirectory(root.filePath("scan"));
    waitUntil([&] { return view->isEnabled(); });
    REQUIRE(QDir(root.filePath("scan")).removeRecursively());

    auto *filter = view->findChild<QLineEdit *>();
    REQUIRE(filter);
    REQUIRE(QTest::qWaitForWindowActive(&window));
    filter->setFocus();
    QElapsedTimer typed;
    typed.start();
    QTest::keyClick(filter, Qt::Key_C);
    bool failed = false;
    QTimer closeWarning;
    QObject::connect(&closeWarning, &QTimer::timeout, &window, [&] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box || typed.elapsed() < 400) return; // the filter is applied 250 ms after the last key
        failed = box->windowTitle() == "Scan Failed";
        box->close();
    });
    closeWarning.start(10);
    QTest::keyClick(window.windowHandle(), Qt::Key_F5);     // the rescan deletes the filter field
    CHECK(view->findChildren<DirListColumn *>().isEmpty()); // before the stores were cleared
    waitUntil([&] { return failed; });
    CHECK(view->selectedEntries().empty());

    // The empty list accepts another scan.
    window.scanDirectory(root.path());
    waitUntil([&] { return view->isEnabled(); });
    CHECK(view->findChildren<DirListColumn *>().size() == 1);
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

    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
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
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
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
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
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
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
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

TEST_CASE("Find Files reports a worker job that throws instead of ending the app") {
    test::DialogTestTree tree("/tree");
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    bool finished = false;
    hub.runJob(&hub, [] { throw std::bad_alloc(); }, [&] { finished = true; });
    waitUntil([&] { return finished; });
    CHECK(finished);
}

TEST_CASE("Find Files inverts a selection that a sort split into separate blocks") {
    test::DialogTestTree tree("/tree");
    const std::vector<int> sizes{5, 12, 1, 9, 3, 11, 7, 2, 10, 4, 8, 6};
    for (size_t i = 0; i < sizes.size(); ++i)
        tree.file(tree.root, "f" + std::to_string(10 + i), sizes[i]);
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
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
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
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
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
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

TEST_CASE("Find Files clears the filter highlight and selection when Delete clears a Type or Modified filter") {
    test::DialogTestTree tree("/tree");
    tree.file(tree.root, "clip.mp4", 10, 100);
    tree.file(tree.root, "note.txt", 5, 100);
    tree.file(tree.root, "old.txt", 1, 50);
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    hub.openWindow(tree.root, tree.root, TypeFilter::byCategory(FileCategory::Video), ModifiedTimeRange{90, 110});
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);
    auto *actions = control<QToolButton>(window, "Actions");
    auto *type = control<QToolButton>(window, "Video");
    auto *modified = control<QToolButton>(window, "Custom range");
    const auto background = [](QToolButton *button) {
        return button->palette().button().color();
    };
    const QColor initial = background(type);
    CHECK(initial != background(actions));
    CHECK(background(modified) == initial);

    QPalette dark;
    dark.setColor(QPalette::Window, QColor("#202020"));
    dark.setColor(QPalette::Button, QColor("#303030"));
    dark.setColor(QPalette::ButtonText, Qt::white);
    dark.setColor(QPalette::Highlight, QColor("#70a0ff"));
    window->setPalette(dark);
    CHECK(background(type) != initial);
    CHECK(background(type) != background(actions));
    CHECK(background(modified) == background(type));

    auto *table = window->findChild<QTableView *>();
    REQUIRE(table);
    const auto clear = [&](QToolButton *button, int before) {
        REQUIRE(table->model()->rowCount() == before);
        clickRow(table, 0);
        REQUIRE(table->selectionModel()->hasSelection());
        CHECK(background(button) != background(actions));
        button->setFocus();
        press(*button, Qt::Key_Delete);
        waitUntil([&] { return table->model()->rowCount() == before + 1; });
        CHECK(background(button) == background(actions));
        CHECK_FALSE(table->selectionModel()->hasSelection());
    };
    clear(type, 1);
    clear(modified, 2);
    hub.closeAll();
}

namespace {

void writeFile(const QString &path) {
    QFile file(path);
    REQUIRE(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
    REQUIRE(file.write("data") == 4);
}

FileListWindow *scanAndFind(MainWindow &main, const QTemporaryDir &root) {
    main.show();
    main.scanDirectory(root.path());
    waitUntil([&] { return main.findChild<DirListView *>()->isEnabled(); });
    REQUIRE(QMetaObject::invokeMethod(&main, "findFiles"));
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);
    return window;
}

QDialog *confirmation(const QWidget *parent) {
    QDialog *dialog = nullptr;
    waitUntil([&] {
        dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        return dialog && dialog->parentWidget() == parent;
    });
    REQUIRE(dialog->windowModality() == Qt::ApplicationModal);
    return dialog;
}

void confirmDelete(const QWidget *parent) {
    auto *dialog = confirmation(parent);
    auto *edit = dialog->findChild<QLineEdit *>();
    REQUIRE(edit);
    auto *button = control<QPushButton>(dialog, "Delete Permanently");
    CHECK_FALSE(button->isEnabled());
    edit->setText("YES");
    CHECK_FALSE(button->isEnabled());
    edit->setText("yes");
    REQUIRE(button->isEnabled());
    button->click();
}

} // namespace

TEST_CASE("Removal preview skips special, unreadable and ambiguous paths and checks the scope") {
    test::DialogTestTree tree("/tree");
    const auto sub = tree.dir(tree.root, "sub");
    const auto a = tree.file(sub, "<i>\n", 17);
    const auto b = tree.file(sub, "pipe", 1, EntryType::Other);
    const auto c = tree.file(sub, "unreadable", 2);
    tree.entries[c].setScanProblem(ScanProblem::StatFailed);
    const auto d = tree.file(sub, "a\xff", 3);
    RemovalBatch batch{tree.entries, tree.names, tree.scan, tree.root, sub, false, true, {a, b, c, d}};
    batch.prepare({});
    CHECK(batch.targets == std::vector{a});
    CHECK(batch.skipped == 3);
    CHECK(batch.prompt.contains("All 4 results selected · 17 B eligible"));
    CHECK(batch.prompt.contains("<i>\\u000a"));
    CHECK(batch.prompt.contains("Special files or folders: 1"));
    CHECK(batch.prompt.contains("Unavailable metadata: 1"));
    CHECK(batch.prompt.contains("Paths that cannot be represented exactly: 1"));
    CHECK(batch.prompt.contains("/tree/sub/a%FF"));
    RemovalBatch none{tree.entries, tree.names, tree.scan, tree.root, sub, true, false, {b, c, d}};
    none.prepare({});
    CHECK(none.targets.empty());
    CHECK(none.prompt.contains("None of the 3"));
    RemovalBatch outside{tree.entries, tree.names, tree.scan, tree.root, sub, true, false, {tree.file(tree.root, "outside", 1)}};
    outside.prepare({});
    CHECK_FALSE(outside.error.isEmpty());
}

TEST_CASE("Removal refuses redirected parents and replacement directories, unlinks a symlink below a linked scan root") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    QDir dir(root.path());
    REQUIRE(dir.mkpath("real/sub"));
    REQUIRE(dir.mkdir("other"));
    REQUIRE(QFile::link(dir.filePath("real"), dir.filePath("scan")));
    writeFile(dir.filePath("other/keep"));
    writeFile(dir.filePath("real/sub/keep"));
    writeFile(dir.filePath("real/file"));
    REQUIRE(QFile::link(dir.filePath("other"), dir.filePath("real/link")));
    test::DialogTestTree tree(dir.filePath("scan").toStdString());
    const auto sub = tree.dir(tree.root, "sub");
    const auto redirect = tree.file(sub, "keep", 4);
    const auto file = tree.file(tree.root, "file", 4);
    const auto link = tree.file(tree.root, "link", 1, EntryType::Symlink);
    const auto missing = tree.file(tree.root, "missing", 1);
    RemovalBatch batch{tree.entries, tree.names, tree.scan, tree.root, tree.root, true, true, {redirect, file, link, missing}};
    batch.prepare({});
    REQUIRE(dir.rename("real/sub", "real/old"));
    REQUIRE(QFile::link(dir.filePath("other"), dir.filePath("real/sub")));
    REQUIRE(dir.rename("real/file", "real/renamed"));
    REQUIRE(dir.mkdir("real/file"));
    writeFile(dir.filePath("real/file/child"));
    batch.run({}, {});
    CHECK(batch.removed == std::vector{link});
    CHECK(batch.failed == 3);
    CHECK(batch.report().contains("File type changed"));
    CHECK(dir.exists("real/file/child"));
    CHECK(dir.exists("other/keep"));
    CHECK_FALSE(dir.exists("real/link"));
    RemovalBatch trash{tree.entries, tree.names, tree.scan, tree.root, sub, false, true, {redirect}};
    trash.prepare({});
    bool called = false;
    trash.run({}, [&](const QString &) {
        called = true;
        return true;
    });
    CHECK_FALSE(called);
    CHECK(trash.failed == 1);
}

TEST_CASE("Removal excludes mount points and their containing folders from both actions") {
    test::DialogTestTree tree("/tree");
    const auto safe = tree.dir(tree.root, "safe");
    tree.file(safe, "file", 1);
    const auto folder = tree.dir(tree.root, "folder");
    tree.file(folder, "sibling", 1);
    const auto nested = tree.dir(folder, "nested");
    const auto mount = tree.dir(nested, "backup");
    tree.entries[mount].type = EntryType::MountPoint;
    for (bool permanent : {false, true}) {
        RemovalBatch direct{tree.entries, tree.names, tree.scan, tree.root, kNoEntry, permanent, false, {mount}};
        direct.prepare({});
        CHECK(direct.targets.empty());
        CHECK(direct.skipped == 1);
        CHECK(direct.prompt.contains("mount point", Qt::CaseInsensitive));
        RemovalBatch mixed{tree.entries, tree.names, tree.scan, tree.root, kNoEntry, permanent, false, {safe, folder}};
        mixed.prepare({});
        CHECK(mixed.targets == std::vector{safe});
        CHECK(mixed.skipped == 1);
        CHECK(mixed.prompt.contains("mount point", Qt::CaseInsensitive));
        CHECK_FALSE(mixed.prompt.contains("/tree/folder"));
    }
    tree.entries[mount].type = EntryType::Directory;
    tree.entries[mount].flags |= DirEntry::kContinuedMountFlag;
    const auto child = tree.file(mount, "inside", 1);
    RemovalBatch continued{tree.entries, tree.names, tree.scan, tree.root, kNoEntry, true, false, {folder}};
    continued.prepare({});
    CHECK(continued.targets.empty());
    RemovalBatch individual{tree.entries, tree.names, tree.scan, tree.root, mount, true, false, {child}};
    individual.prepare({});
    CHECK(individual.targets == std::vector{child});
}

TEST_CASE("Removal of a folder never follows a file's inode number as a child") {
    test::DialogTestTree tree("/tree");
    const auto folder = tree.dir(tree.root, "folder");
    const auto file = tree.file(folder, "linked", 1);
    const auto mount = tree.dir(tree.root, "backup");
    tree.entries[mount].type = EntryType::MountPoint;
    tree.entries[file].hardLinks = 2;
    // Read as a child, this inode number would lead to the unrelated mount point.
    tree.entries[file].setInode(~uint64_t{mount.value});
    REQUIRE(tree.entries[file].firstChild == mount);
    RemovalBatch batch{tree.entries, tree.names, tree.scan, tree.root, kNoEntry, true, false, {folder}};
    batch.prepare({});
    CHECK(batch.targets == std::vector{folder});
    CHECK(batch.skipped == 0);
}

TEST_CASE("Removal checks main-window folders and special files before Trash or permanent deletion") {
    for (bool permanent : {false, true}) {
        QTemporaryDir root;
        REQUIRE(root.isValid());
        QDir dir(root.path());
        REQUIRE(dir.mkpath("parent/sub"));
        REQUIRE(dir.mkpath("outside/sub"));
        writeFile(dir.filePath("outside/sub/keep"));
        const auto pipe = dir.filePath("pipe");
        REQUIRE(::mkfifo(QFile::encodeName(pipe).constData(), 0600) == 0);
        test::DialogTestTree tree(root.path().toStdString());
        const auto parent = tree.dir(tree.root, "parent");
        const auto folder = tree.dir(parent, "sub");
        const auto fifo = tree.add(tree.root, "pipe", EntryType::Other);
        tree.entries[fifo].mode = S_IFIFO | 0600;
        RemovalBatch batch{tree.entries, tree.names, tree.scan, tree.root, kNoEntry, permanent, false, {folder, fifo}};
        batch.prepare({});
        REQUIRE(batch.targets.size() == 2);
        REQUIRE(dir.rename("parent", "old"));
        REQUIRE(QFile::link(dir.filePath("outside"), dir.filePath("parent")));
        REQUIRE(dir.rename("pipe", "old-pipe"));
        writeFile(pipe);
        bool called = false;
        batch.run({}, [&](const QString &) {
            called = true;
            return true;
        });
        CHECK_FALSE(called);
        CHECK(batch.removed.empty());
        CHECK(batch.failed == 2);
        CHECK(batch.report().contains("parent folder"));
        CHECK(batch.report().contains("File type changed"));
        CHECK(dir.exists("outside/sub/keep"));
        CHECK(dir.exists("pipe"));
    }
}

TEST_CASE("Removal deletes ordinary nested folders and FIFOs without traversing directory links") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    QDir dir(root.path());
    REQUIRE(dir.mkpath("a/b/selected/sub/leaf"));
    REQUIRE(dir.mkdir("outside"));
    writeFile(dir.filePath("outside/keep"));
    writeFile(dir.filePath("a/b/selected/sub/leaf/file"));
    writeFile(dir.filePath("a/b/selected/.hidden"));
    REQUIRE(QFile::link(dir.filePath("outside"), dir.filePath("a/b/selected/link")));
    REQUIRE(::mkfifo(QFile::encodeName(dir.filePath("a/b/pipe")).constData(), 0600) == 0);
    test::DialogTestTree tree(root.path().toStdString());
    const auto parent = tree.dir(tree.dir(tree.root, "a"), "b");
    const auto folder = tree.dir(parent, "selected");
    const auto fifo = tree.add(parent, "pipe", EntryType::Other);
    tree.entries[fifo].mode = S_IFIFO | 0600;
    RemovalBatch batch{tree.entries, tree.names, tree.scan, tree.root, kNoEntry, true, false, {folder, fifo}};
    batch.prepare({});
    batch.run({}, {});
    CHECK(batch.removed == std::vector<EntryRef>{folder, fifo});
    CHECK_FALSE(dir.exists("a/b/selected"));
    CHECK_FALSE(dir.exists("a/b/pipe"));
    CHECK(dir.exists("outside/keep"));
}

TEST_CASE("Removal reports failed Trash and stops between files without falling back to deletion") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    test::DialogTestTree tree(root.path().toStdString());
    std::vector<EntryRef> files;
    for (const auto *name : {"a", "b", "c"}) {
        writeFile(root.filePath(name));
        files.push_back(tree.file(tree.root, name, 4));
    }
    RemovalBatch batch{tree.entries, tree.names, tree.scan, tree.root, tree.root, false, true, files};
    batch.prepare({});
    std::stop_source stop;
    batch.run(stop.get_token(), [&](const QString &path) {
        if (path == root.filePath("a")) return false;
        stop.request_stop();
        return QFile::rename(path, root.filePath("trashed"));
    });
    CHECK(batch.removed == std::vector{files[1]});
    CHECK(batch.processed.load() == 2);
    CHECK(batch.report().contains("1 completed · 0 skipped · 1 failed · 1 unprocessed"));
    CHECK(batch.report().contains("Could not move to Trash"));
    CHECK(QFile::exists(root.filePath("a")));
    CHECK(QFile::exists(root.filePath("trashed")));
    CHECK(QFile::exists(root.filePath("c")));
}

TEST_CASE("Find Files removal guards pending actions, cancellation, competing scans and origin detachment") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    writeFile(root.filePath("<b>test"));
    MainWindow main;
    auto *window = scanAndFind(main, root);
    auto *hub = main.findChild<FileListHub *>();
    auto *table = window->findChild<QTableView *>();
    auto *search = window->findChild<QLineEdit *>();
    auto *trash = control<QAction>(window, "Move to Trash…");
    auto *permanent = control<QAction>(window, "Delete Permanently…");
    CHECK_FALSE(trash->isEnabled());
    CHECK_FALSE(permanent->autoRepeat());
    CHECK_FALSE(trash->autoRepeat());
    clickRow(table, 0);
    REQUIRE(trash->isEnabled());
    search->setFocus();
    search->setText(" ");
    CHECK_FALSE(trash->isEnabled());
    press(*search, Qt::Key_Return);
    REQUIRE(trash->isEnabled());
    // Past eight words the ninth is dropped, so the list can hold files the user meant to exclude.
    const QString eight = QStringLiteral("< b > t e s te es");
    for (const auto &[text, removable] : {std::pair(eight, true), std::pair(eight + " st", false), std::pair(eight, true)}) {
        search->setText(text);
        press(*search, Qt::Key_Return);
        waitUntil([&] { return qobject_cast<FileListModel *>(table->model())->snapshot()->query->terms.size() == 8; });
        REQUIRE(table->model()->rowCount() == 1);
        table->selectAll();
        CHECK(trash->isEnabled() == removable);
        CHECK(permanent->isEnabled() == removable);
    }
    emit table->horizontalHeader()->sectionClicked(FileListModel::SizeColumn);
    CHECK_FALSE(permanent->isEnabled());
    waitUntil([&] { return permanent->isEnabled(); });
    table->setFocus();
    press(*table, Qt::Key_Delete);
    auto *dialog = confirmation(window);
    auto *label = dialog->findChild<QLabel *>();
    REQUIRE(label);
    CHECK(label->textFormat() == Qt::PlainText);
    CHECK(label->text().contains(root.filePath("<b>test")));
    CHECK(dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Cancel)->isDefault());
    CHECK_FALSE(permanent->isEnabled());
    main.scanDirectory(root.path());
    CHECK(main.findChild<DirListView *>()->isEnabled());
    CHECK(window->isVisible());
    dialog->reject();
    CHECK_FALSE(hub->operationActive());
    REQUIRE(permanent->isEnabled());
    permanent->trigger();
    confirmation(window);
    hub->closeAll();
    CHECK_FALSE(hub->operationActive());
    CHECK(QFile::exists(root.filePath("<b>test")));
}

TEST_CASE("Find Files removal refreshes the same search twice, preserves the main file and excludes deselected strip matches") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    for (const auto *name : {"build", "build.txt", "build.log", "unrelated"})
        writeFile(root.filePath(name));
    MainWindow main;
    QPointer<FileListWindow> window = scanAndFind(main, root);
    auto *hub = main.findChild<FileListHub *>();
    auto *table = window->findChild<QTableView *>();
    auto *model = qobject_cast<FileListModel *>(table->model());
    auto *search = window->findChild<QLineEdit *>();
    auto *view = main.findChild<DirListView *>();
    const EntryRef scan = window->root();
    for (EntryRef ref : hub->index()->fileRefs())
        if (hub->names().get(hub->entries()[ref].name) == "unrelated") hub->requestShowEntry(ref);
    const auto selected = view->selectedEntries();
    REQUIRE(selected.size() == 1);
    QPointer<QWidget> aux = new QWidget;
    hub->trackWindow(aux);
    aux->show();
    window->activateWindow();
    auto *type = control<QToolButton>(window, "Type");
    emit type->menu()->aboutToShow();
    auto *picker = window->findChild<FileTypePicker *>();
    REQUIRE(picker->hasCounts());
    auto *modified = control<QToolButton>(window, "Modified");
    control<QAction>(modified, "Last 7 days")->trigger();
    search->setText("build");
    press(*search, Qt::Key_Return);
    // Descending names put the exact match last, so Best matches stays visible.
    emit table->horizontalHeader()->sectionClicked(FileListModel::NameColumn);
    emit table->horizontalHeader()->sectionClicked(FileListModel::NameColumn);
    waitUntil([&] { return model->rowCount() == 8 && model->snapshot()->sort.key == SortKey::Name; });
    table->setFocus();
    waitUntil([&] { return table->hasFocus(); });
    press(*table, Qt::Key_A, Qt::ControlModifier);
    REQUIRE(model->index(1, 0).data().toString() == "build");
    clickRow(table, 1, Qt::ControlModifier);
    press(*table, Qt::Key_Delete, Qt::ControlModifier);
    auto *label = confirmation(window)->findChild<QLabel *>();
    CHECK(label->text().contains("Permanently delete 2 files?"));
    confirmDelete(window);
    waitUntil([&] { return !hub->operationActive() && window && window->isEnabled() && model->snapshot()->rows->size() == 1; });
    CHECK_FALSE((aux && aux->isVisible()));
    CHECK_FALSE(picker->hasCounts());
    CHECK_FALSE(table->selectionModel()->hasSelection());
    CHECK(test::findOpenFileListWindow() == window);
    CHECK(window->root() == scan);
    CHECK(modified->text() == "Last 7 days");
    CHECK(search->text() == "build");
    CHECK(model->snapshot()->sort.key == SortKey::Name);
    CHECK(hub->entries()[scan].fileCount == 2);
    CHECK(view->selectedEntries() == selected);
    CHECK(QFile::exists(root.filePath("build")));
    CHECK_FALSE(QFile::exists(root.filePath("build.txt")));
    CHECK_FALSE(QFile::exists(root.filePath("build.log")));
    control<QAction>(window, "Select All")->trigger();
    control<QAction>(window, "Delete Permanently…")->trigger();
    confirmDelete(window);
    waitUntil([&] { return !hub->operationActive() && window && window->isEnabled() && model->rowCount() == 0; });
    CHECK(modified->text() == "Last 7 days");
    CHECK(hub->entries()[scan].fileCount == 1);
    CHECK(view->selectedEntries() == selected);
    CHECK(QFile::exists(root.filePath("unrelated")));
    CHECK_FALSE(QFile::exists(root.filePath("build")));
}

TEST_CASE("Find Files removal reconciles only successes after a partial failure or a closed origin") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    writeFile(root.filePath("gone"));
    writeFile(root.filePath("remove"));
    MainWindow main;
    auto *window = scanAndFind(main, root);
    auto *hub = main.findChild<FileListHub *>();
    const auto scan = window->root();
    control<QAction>(window, "Select All")->trigger();
    control<QAction>(window, "Delete Permanently…")->trigger();
    confirmation(window);
    REQUIRE(QFile::rename(root.filePath("gone"), root.filePath("moved")));
    confirmDelete(window);
    SUBCASE("close before the worker completion is delivered") {
        window->close();
        waitUntil([&] { return !hub->operationActive(); });
        CHECK_FALSE(test::findOpenFileListWindow());
        CHECK(main.findChild<QMessageBox *>());
    }
    SUBCASE("destroy the origin and its progress dialog before completion") {
        QPointer<QWidget> stop = control<QPushButton>(window, "Stop");
        delete window;
        CHECK_FALSE(stop);
        waitUntil([&] { return !hub->operationActive(); });
        CHECK(main.findChild<QMessageBox *>());
    }
    SUBCASE("show failures on the surviving origin") {
        waitUntil([&] { return !hub->operationActive() && window->isEnabled(); });
        auto *box = window->findChild<QMessageBox *>();
        REQUIRE(box);
        CHECK(box->textFormat() == Qt::PlainText);
        CHECK(box->text().contains("1 completed · 0 skipped · 1 failed · 0 unprocessed"));
        CHECK(box->text().contains(root.filePath("gone")));
        CHECK(window->findChild<QTableView *>()->model()->rowCount() == 1);
    }
    CHECK(hub->entries()[scan].fileCount == 1);
    CHECK_FALSE(QFile::exists(root.filePath("remove")));
    CHECK(QFile::exists(root.filePath("moved")));
}

TEST_CASE("Find Files removal leaves failed selections and other windows open") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    writeFile(root.filePath("file"));
    MainWindow main;
    auto *window = scanAndFind(main, root);
    auto *hub = main.findChild<FileListHub *>();
    auto *table = window->findChild<QTableView *>();
    hub->openWindow(window->root(), window->root());
    auto *other = qobject_cast<FileListWindow *>(QApplication::activeWindow());
    waitUntil([&] {
        other = qobject_cast<FileListWindow *>(QApplication::activeWindow());
        return other && other != window;
    });
    test::waitForPublishedResult(other);
    control<QAction>(other, "Select All")->trigger();
    control<QAction>(window, "Select All")->trigger();
    control<QAction>(window, "Move to Trash…")->trigger();
    auto *dialog = confirmation(window);
    CHECK_FALSE(control<QAction>(other, "Delete Permanently…")->isEnabled());
    REQUIRE(QFile::rename(root.filePath("file"), root.filePath("renamed")));
    control<QPushButton>(dialog, "Move to Trash")->click();
    waitUntil([&] { return !hub->operationActive(); });
    REQUIRE(window->findChild<QMessageBox *>());
    CHECK(control<QAction>(other, "Delete Permanently…")->isEnabled());
    CHECK(other->isVisible());
    CHECK(table->selectionModel()->hasSelection());
    CHECK(hub->entries()[window->root()].fileCount == 1);
    CHECK(QFile::exists(root.filePath("renamed")));
}

TEST_CASE("Find Files removal keeps the visible file when a row above it is removed") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    for (int i = 0; i < 80; ++i)
        writeFile(root.filePath((i < 40 ? "a-build" : "z-build") + QString::number(i)));
    writeFile(root.filePath("build"));
    MainWindow main;
    auto *window = scanAndFind(main, root);
    auto *hub = main.findChild<FileListHub *>();
    auto *table = window->findChild<QTableView *>();
    auto *model = qobject_cast<FileListModel *>(table->model());
    auto *search = window->findChild<QLineEdit *>();
    search->setText("build");
    press(*search, Qt::Key_Return);
    emit table->horizontalHeader()->sectionClicked(FileListModel::NameColumn);
    waitUntil([&] { return model->snapshot()->sort.key == SortKey::Name && model->rowMap().hasSections(); });
    const int first = static_cast<int>(model->rowMap().mainStart());
    const int position = first + 40;
    const auto top = model->index(position, 0).data();
    REQUIRE(top.toString() == "build");
    REQUIRE(model->index(1, 0).data() == top);
    clickRow(table, first);
    table->scrollTo(model->index(position, 0), QAbstractItemView::PositionAtTop);
    REQUIRE(table->rowAt(0) == position);
    control<QAction>(window, "Delete Permanently…")->trigger();
    confirmDelete(window);
    waitUntil([&] { return !hub->operationActive() && window->isEnabled() && model->snapshot()->rows->size() == 80; });
    CHECK(table->rowAt(0) == position - 1);
    CHECK(model->index(table->rowAt(0), 0).data() == top);
    CHECK_FALSE(table->selectionModel()->hasSelection());
}

TEST_CASE("Find Files removal progress stays modal while stopping") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    writeFile(root.filePath("file"));
    MainWindow main;
    auto *window = scanAndFind(main, root);
    auto *hub = main.findChild<FileListHub *>();
    control<QAction>(window, "Select All")->trigger();
    control<QAction>(window, "Delete Permanently…")->trigger();
    // Exercise the dialog before the queued completion, without a slow filesystem.
    QPointer<QDialog> progress = window->findChild<QDialog *>();
    REQUIRE(progress);
    progress->show();
    REQUIRE(QApplication::activeModalWidget() == progress);
    auto *stop = control<QPushButton>(progress, "Stop");
    SUBCASE("Stop") {
        stop->click();
    }
    SUBCASE("Escape") {
        press(*progress, Qt::Key_Escape);
    }
    SUBCASE("window close") {
        progress->close();
    }
    REQUIRE(progress->isVisible());
    CHECK_FALSE(stop->isEnabled());
    CHECK(control<QLabel>(progress, "Stopping…")->isVisible());
    CHECK(hub->operationActive());
    waitUntil([&] { return !hub->operationActive(); });
    CHECK_FALSE(progress);
    CHECK(QFile::exists(root.filePath("file")));
}

TEST_CASE("Find Files removal joins the worker at shutdown and cancels abandoned confirmations") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    writeFile(root.filePath("file"));
    QPointer<FileListWindow> window;
    {
        MainWindow main;
        window = scanAndFind(main, root);
        auto *hub = main.findChild<FileListHub *>();
        control<QAction>(window, "Select All")->trigger();
        control<QAction>(window, "Delete Permanently…")->trigger();
        SUBCASE("shut down immediately after acceptance") {
            confirmDelete(window);
            CHECK(hub->operationActive());
        }
        SUBCASE("destroy the origin while confirming") {
            confirmation(window);
            delete window.data();
            CHECK_FALSE(hub->operationActive());
            CHECK(QFile::exists(root.filePath("file")));
        }
        SUBCASE("shut down while preparing") {
            CHECK(hub->operationActive());
        }
    }
    QApplication::processEvents();
    CHECK_FALSE(window);
}

TEST_CASE("Main window removal uses the shared confirmation and closes open searches") {
    QTemporaryDir root;
    REQUIRE(root.isValid());
    REQUIRE(QDir(root.path()).mkdir("dir"));
    writeFile(root.filePath("dir/<b>"));
    MainWindow main;
    QPointer<FileListWindow> window = scanAndFind(main, root);
    auto *hub = main.findChild<FileListHub *>();
    const auto scan = window->root();
    auto *view = main.findChild<DirListView *>();
    main.activateWindow();
    view->setFocus();
    waitUntil([&] { return view->hasFocus(); });
    press(*view, Qt::Key_Home);
    REQUIRE(view->selectedEntries().size() == 1);
    REQUIRE(QMetaObject::invokeMethod(&main, "deleteCurrentEntryPermanently"));
    confirmDelete(&main);
    waitUntil([&] { return !hub->operationActive(); });
    CHECK_FALSE(QFile::exists(root.filePath("dir")));
    CHECK(hub->entries()[scan].childCount == 0);
    CHECK_FALSE((window && window->isVisible()));
}

TEST_CASE("Find Files resizes Name and Folder columns with window while enforcing minimums") {
    test::DialogTestTree tree("/tree");
    tree.file(tree.root, "file.txt", 4096);

    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    hub.openWindow(tree.root, tree.root);
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);

    auto *table = window->findChild<QTableView *>();
    REQUIRE(table);
    auto *header = table->horizontalHeader();
    REQUIRE(header);

    const auto totalColumnWidth = [table]() {
        int sum = 0;
        for (int c = 0; c < FileListModel::ColumnCount; ++c)
            sum += table->columnWidth(c);
        return sum;
    };
    const auto fixedWidth = [table]() {
        int sum = 0;
        for (int c = 0; c < FileListModel::ColumnCount; ++c) {
            if (c != FileListModel::NameColumn && c != FileListModel::FolderColumn) sum += table->columnWidth(c);
        }
        return sum;
    };
    const auto resizeAndFlush = [window](int width) {
        window->resize(width, 620);
        QApplication::processEvents();
        QApplication::processEvents();
    };

    const int initialFixed = fixedWidth();
    for (int c = 0; c < FileListModel::ColumnCount; ++c) {
        if (c != FileListModel::NameColumn && c != FileListModel::FolderColumn)
            CHECK(table->columnWidth(c) >= header->sectionSizeHint(c));
    }

    // Widening fills the viewport by expanding Name and Folder, leaving other columns fixed.
    resizeAndFlush(1500);
    const int wideName = table->columnWidth(FileListModel::NameColumn);
    const int wideFolder = table->columnWidth(FileListModel::FolderColumn);
    CHECK(fixedWidth() == initialFixed);
    CHECK(totalColumnWidth() == table->viewport()->width());
    CHECK(wideName > 280);
    CHECK(wideFolder > 340);

    // Shrinking past the minimum clamps Name and Folder at their minimum widths.
    resizeAndFlush(600);
    CHECK(fixedWidth() == initialFixed);
    CHECK(table->columnWidth(FileListModel::NameColumn) >= 140);
    CHECK(table->columnWidth(FileListModel::FolderColumn) >= 160);
    CHECK(totalColumnWidth() > table->viewport()->width());

    // Re-growing restores the exact Name/Folder split without drift.
    resizeAndFlush(1500);
    CHECK(table->columnWidth(FileListModel::NameColumn) == wideName);
    CHECK(table->columnWidth(FileListModel::FolderColumn) == wideFolder);

    // A manual Name resize becomes the new share used on future window resizes.
    table->setColumnWidth(FileListModel::NameColumn, 600);
    table->setColumnWidth(FileListModel::FolderColumn, 200);
    QApplication::processEvents();
    resizeAndFlush(1600);
    CHECK(totalColumnWidth() == table->viewport()->width());
    CHECK(table->columnWidth(FileListModel::NameColumn) > table->columnWidth(FileListModel::FolderColumn) * 2);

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
