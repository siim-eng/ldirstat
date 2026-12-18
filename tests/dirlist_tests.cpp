#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "dialogtesthelpers.h"
#include "dirlistcolumn.h"
#include "dirlistview.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistwindow.h"
#include "fileurlrecorder.h"
#include "mainwindow.h"

#include <QAction>
#include <QClipboard>
#include <QDBusConnection>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QScrollBar>
#include <QTableView>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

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
    QTimer::singleShot(20, &timerOwner, [&found, text, expectedShortcut] {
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
    openMenu();
    REQUIRE(found);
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
