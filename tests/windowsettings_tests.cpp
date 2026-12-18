#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "appsettings.h"
#include "mainwindow.h"
#include "windowsettings.h"

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QFile>
#include <QGuiApplication>
#include <QMenu>
#include <QRect>
#include <QScreen>
#include <QSettings>
#include <QSize>
#include <QTemporaryDir>
#include <QToolButton>
#include <QWidget>
#include <QWindow>

namespace doctest {
template<> struct StringMaker<QRect> {
    static String convert(const QRect &r) {
        return QStringLiteral("QRect(%1,%2 %3x%4)").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height()).toUtf8().constData();
    }
};
template<> struct StringMaker<QSize> {
    static String convert(const QSize &s) {
        return QStringLiteral("QSize(%1x%2)").arg(s.width()).arg(s.height()).toUtf8().constData();
    }
};
template<> struct StringMaker<QString> {
    static String convert(const QString &value) { return ('"' + value + '"').toUtf8().constData(); }
};
} // namespace doctest

using ldirstat::clampWindowFrameToScreens;
using ldirstat::clampWindowRectToScreens;
using ldirstat::GraphType;
using ldirstat::kDefaultGraphType;
using ldirstat::loadGraphType;
using ldirstat::restoreWindowGeometry;
using ldirstat::saveGraphType;
using ldirstat::saveWindowGeometry;

namespace {

struct SettingsFixture {
    QTemporaryDir dir;
    QString fileName = dir.filePath(QStringLiteral("LDirStat.conf"));
    QSettings settings{fileName, QSettings::IniFormat};
    int copyCounter = 0;

    // Copies the file to a fresh path so QSettings parses from disk rather than hitting its in-process cache.
    GraphType readGraphTypeFromDisk() {
        settings.sync();
        const QString copyName = dir.filePath(QStringLiteral("copy_%1.conf").arg(++copyCounter));
        REQUIRE(QFile::copy(fileName, copyName));
        QSettings copy(copyName, QSettings::IniFormat);
        return loadGraphType(copy);
    }
};

struct XdgConfigHomeOverride {
    QByteArray oldValue = qgetenv("XDG_CONFIG_HOME");
    bool hadValue = qEnvironmentVariableIsSet("XDG_CONFIG_HOME");

    explicit XdgConfigHomeOverride(const QString &path) { qputenv("XDG_CONFIG_HOME", path.toLocal8Bit()); }
    ~XdgConfigHomeOverride() {
        if (hadValue)
            qputenv("XDG_CONFIG_HOME", oldValue);
        else
            qunsetenv("XDG_CONFIG_HOME");
    }
    XdgConfigHomeOverride(const XdgConfigHomeOverride &) = delete;
    XdgConfigHomeOverride &operator=(const XdgConfigHomeOverride &) = delete;
};

QToolButton *findGraphTypeButton(ldirstat::MainWindow &window) {
    for (QToolButton *button : window.findChildren<QToolButton *>()) {
        if (button->menu() && button->menu()->actions().size() == 3) {
            for (const QAction *action : button->menu()->actions()) {
                if (action->text() == QStringLiteral("Flame Graph")) return button;
            }
        }
    }
    return nullptr;
}

QAction *findMenuAction(QToolButton *button, const QString &text) {
    REQUIRE(button != nullptr);
    REQUIRE(button->menu() != nullptr);
    for (QAction *action : button->menu()->actions()) {
        if (action->text() == text) return action;
    }
    return nullptr;
}

bool isFrameInsideSingleAvailableScreen(const QWidget &window) {
    const QRect frame = window.frameGeometry();
    for (const QScreen *screen : QGuiApplication::screens()) {
        if (screen && screen->availableGeometry().contains(frame)) return true;
    }
    return false;
}

void processWindowEvents() {
    QCoreApplication::processEvents();
    // Deliver frame corrections queued by native exposure and state events.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
}

} // namespace

TEST_CASE("graph type: unset and invalid values fall back to default") {
    SettingsFixture f;
    REQUIRE(f.dir.isValid());
    CHECK(loadGraphType(f.settings) == kDefaultGraphType);

    f.settings.setValue(ldirstat::settingskeys::kGraphType, QStringLiteral("unknownGraph"));
    CHECK(loadGraphType(f.settings) == kDefaultGraphType);

    f.settings.setValue(ldirstat::settingskeys::kGraphType, QString());
    CHECK(loadGraphType(f.settings) == kDefaultGraphType);
}

TEST_CASE("graph type: all graph types round-trip through INI file") {
    SettingsFixture f;
    REQUIRE(f.dir.isValid());

    saveGraphType(f.settings, GraphType::FlameGraph);
    CHECK(loadGraphType(f.settings) == GraphType::FlameGraph);
    CHECK(f.readGraphTypeFromDisk() == GraphType::FlameGraph);

    saveGraphType(f.settings, GraphType::HeaderTreeMap);
    CHECK(loadGraphType(f.settings) == GraphType::HeaderTreeMap);
    CHECK(f.readGraphTypeFromDisk() == GraphType::HeaderTreeMap);

    saveGraphType(f.settings, GraphType::PackedTreeMap);
    CHECK(loadGraphType(f.settings) == GraphType::PackedTreeMap);
    CHECK(f.readGraphTypeFromDisk() == GraphType::PackedTreeMap);
}

TEST_CASE("clampWindowRectToScreens: window inside single monitor is untouched") {
    const QRect primary(0, 32, 1920, 1048);
    const QRect win(100, 120, 1200, 800);
    CHECK(clampWindowRectToScreens(win, {primary}, primary) == win);

    // Exact fit flush against available geometry edges is untouched.
    CHECK(clampWindowRectToScreens(primary, {primary}, primary) == primary);
}

TEST_CASE("clampWindowRectToScreens: partially off-screen and panel-overlapping windows are clamped inside") {
    const QRect primary(0, 32, 1920, 1048); // bottom = 1079

    // Title bar above top panel.
    const QRect abovePanel = clampWindowRectToScreens(QRect(100, 0, 1200, 800), {primary}, primary);
    CHECK(abovePanel == QRect(100, 32, 1200, 800));
    CHECK(primary.contains(abovePanel));

    // Overhanging right and bottom edges.
    const QRect bottomRight = clampWindowRectToScreens(QRect(1500, 700, 1200, 800), {primary}, primary);
    CHECK(bottomRight == QRect(720, 280, 1200, 800));
    CHECK(primary.contains(bottomRight));

    // Overhanging left edge.
    const QRect leftEdge = clampWindowRectToScreens(QRect(-400, 100, 1200, 800), {primary}, primary);
    CHECK(leftEdge == QRect(0, 100, 1200, 800));
    CHECK(primary.contains(leftEdge));
}

TEST_CASE("clampWindowRectToScreens: oversized window shrinks to fit screen") {
    const QRect smallScreen(0, 24, 1366, 744);
    const QRect huge(50, 50, 2400, 1400);
    const QRect clamped = clampWindowRectToScreens(huge, {smallScreen}, smallScreen);
    CHECK(clamped == smallScreen);
    CHECK(smallScreen.contains(clamped));
}

TEST_CASE("clampWindowRectToScreens: multi-monitor preserves valid positions including negative coordinates") {
    const QRect leftMonitor(-1920, 0, 1920, 1080);
    const QRect primary(0, 32, 1920, 1048);
    const QRect rightMonitor(1920, 0, 2560, 1440);
    const QRect topMonitor(0, -1080, 1920, 1080);
    const QList<QRect> screens{leftMonitor, primary, rightMonitor, topMonitor};

    const QRect onLeft(-1600, 100, 1200, 800);
    CHECK(clampWindowRectToScreens(onLeft, screens, primary) == onLeft);

    const QRect onRight(2100, 200, 1400, 900);
    CHECK(clampWindowRectToScreens(onRight, screens, primary) == onRight);

    const QRect onTop(200, -900, 1200, 800);
    CHECK(clampWindowRectToScreens(onTop, screens, primary) == onTop);
}

TEST_CASE("clampWindowRectToScreens: unplugged secondary monitor centers window on primary") {
    const QRect primary(0, 32, 1920, 1048);

    // Previously on a monitor to the right that is now disconnected.
    const QRect fromRight = clampWindowRectToScreens(QRect(2200, 150, 1200, 800), {primary}, primary);
    CHECK(fromRight == QRect(360, 156, 1200, 800));
    CHECK(primary.contains(fromRight));

    // Previously on a monitor to the left (negative coordinates) that is now disconnected.
    const QRect fromLeft = clampWindowRectToScreens(QRect(-1500, 100, 1200, 800), {primary}, primary);
    CHECK(fromLeft == QRect(360, 156, 1200, 800));
    CHECK(primary.contains(fromLeft));

    // Previously on an unplugged 4K monitor and larger than primary.
    const QRect from4k = clampWindowRectToScreens(QRect(2000, 100, 2400, 1400), {primary}, primary);
    CHECK(from4k == primary);
    CHECK(primary.contains(from4k));
}

TEST_CASE("clampWindowRectToScreens: L-shaped multi-monitor dead zone is moved onto primary screen") {
    const QRect leftMonitor(0, 0, 1920, 1080);
    const QRect rightMonitor(1920, 0, 2560, 1440);
    const QList<QRect> screens{leftMonitor, rightMonitor};

    // Inside the virtual bounding box (0..4480 x 0..1440) but below leftMonitor and left of rightMonitor.
    const QRect deadZoneWindow(200, 1100, 800, 300);
    const QRect clamped = clampWindowRectToScreens(deadZoneWindow, screens, leftMonitor);
    CHECK(leftMonitor.contains(clamped));
    CHECK(clamped == QRect(560, 390, 800, 300));
}

TEST_CASE("clampWindowRectToScreens: window straddling two monitors clamps onto the one with greater overlap") {
    const QRect leftMonitor(0, 0, 1920, 1080);
    const QRect rightMonitor(1920, 0, 1920, 1080);
    const QList<QRect> screens{leftMonitor, rightMonitor};

    // 200px on leftMonitor, 1000px on rightMonitor -> clamps onto rightMonitor.
    const QRect mostlyRight = clampWindowRectToScreens(QRect(1720, 100, 1200, 800), screens, leftMonitor);
    CHECK(rightMonitor.contains(mostlyRight));
    CHECK(mostlyRight == QRect(1920, 100, 1200, 800));

    // 1000px on leftMonitor, 200px on rightMonitor -> clamps onto leftMonitor.
    const QRect mostlyLeft = clampWindowRectToScreens(QRect(920, 100, 1200, 800), screens, leftMonitor);
    CHECK(leftMonitor.contains(mostlyLeft));
    CHECK(mostlyLeft == QRect(720, 100, 1200, 800));
}

TEST_CASE("clampWindowRectToScreens: handles missing screens and empty rects safely") {
    const QRect win(100, 100, 800, 600);
    CHECK(clampWindowRectToScreens(win, {}, QRect()) == win);
    CHECK(clampWindowRectToScreens(QRect(), {QRect(0, 0, 1920, 1080)}, QRect(0, 0, 1920, 1080)) == QRect());

    // Falls back to first valid screen when primary is invalid.
    const QRect secondary(100, 50, 1280, 720);
    const QRect clamped = clampWindowRectToScreens(QRect(5000, 5000, 800, 600), {QRect(), secondary}, QRect());
    CHECK(secondary.contains(clamped));
}

TEST_CASE("window geometry: missing or corrupt settings apply clamped default size") {
    SettingsFixture f;
    REQUIRE(f.dir.isValid());

    const QRect smallScreen(0, 0, 640, 480);
    QWidget w;
    CHECK_FALSE(restoreWindowGeometry(w, f.settings, QSize(1200, 800), {smallScreen}, smallScreen));
    CHECK(w.size() == QSize(640, 480));

    f.settings.setValue(ldirstat::settingskeys::kMainWindowGeometry, QByteArray("corrupt-geometry"));
    QWidget w2;
    CHECK_FALSE(restoreWindowGeometry(w2, f.settings, QSize(500, 400), {smallScreen}, smallScreen));
    CHECK(w2.size() == QSize(500, 400));
}

TEST_CASE("window geometry: save and restore round-trips size, position, and clamps when screen shrinks or disappears") {
    SettingsFixture f;
    REQUIRE(f.dir.isValid());

    const QRect fullScreen(0, 0, 800, 600);

    QWidget writer;
    writer.setGeometry(120, 90, 420, 310);
    saveWindowGeometry(writer, f.settings);

    // Restoring onto a screen that contains the saved rect preserves exact geometry.
    QWidget sameScreen;
    REQUIRE(restoreWindowGeometry(sameScreen, f.settings, QSize(1200, 800), {fullScreen}, fullScreen));
    CHECK(sameScreen.geometry() == QRect(120, 90, 420, 310));

    // Restoring when the screen is now smaller than the saved geometry clamps inside the smaller screen.
    const QRect shrunkScreen(0, 20, 350, 250);
    QWidget clampedWidget;
    REQUIRE(restoreWindowGeometry(clampedWidget, f.settings, QSize(1200, 800), {shrunkScreen}, shrunkScreen));
    CHECK(shrunkScreen.contains(clampedWidget.geometry()));
    CHECK(clampedWidget.size() == QSize(350, 250));

    // Restoring when the original monitor area no longer exists moves the window onto the primary screen.
    const QRect otherPrimary(1000, 1000, 500, 400);
    QWidget unpluggedWidget;
    REQUIRE(restoreWindowGeometry(unpluggedWidget, f.settings, QSize(1200, 800), {otherPrimary}, otherPrimary));
    CHECK(otherPrimary.contains(unpluggedWidget.geometry()));
    CHECK(unpluggedWidget.size() == QSize(420, 310));
}

TEST_CASE("window geometry: monitor layout changes preserve valid saved position and fitting size") {
    SettingsFixture f;
    REQUIRE(f.dir.isValid());

    // Save a 1000x670 window at (300, 150) as if on a 1920x1080 monitor.
    QWidget writer;
    writer.setGeometry(300, 150, 1000, 670);
    saveWindowGeometry(writer, f.settings);

    // Connect a second 1920x1080 monitor to the left (shifting the original monitor from index 0 to index 1).
    // Even though QWidget::restoreGeometry() runs against the active QPA screen, our saved normalGeometry
    // must keep the window at (300, 150) on the original monitor rather than moving it left.
    const QRect newLeftMonitor(-1920, 0, 1920, 1080);
    const QRect originalMonitor(0, 0, 1920, 1080);
    QWidget withLeftMonitor;
    REQUIRE(
        restoreWindowGeometry(withLeftMonitor, f.settings, QSize(1200, 800), {newLeftMonitor, originalMonitor}, originalMonitor));
    CHECK(withLeftMonitor.geometry() == QRect(300, 150, 1000, 670));

    // Switch to a narrower 1366x768 monitor where a 1100x650 window still fits: size must not be discarded.
    QWidget writerLarge;
    writerLarge.setGeometry(100, 50, 1100, 650);
    saveWindowGeometry(writerLarge, f.settings);

    const QRect laptopMonitor(0, 0, 1366, 768);
    QWidget onLaptop;
    REQUIRE(restoreWindowGeometry(onLaptop, f.settings, QSize(1200, 800), {laptopMonitor}, laptopMonitor));
    CHECK(onLaptop.geometry() == QRect(100, 50, 1100, 650));
}

TEST_CASE("window geometry: post-show frame clamping keeps window borders inside screen") {
    const QScreen *screen = QGuiApplication::primaryScreen();
    REQUIRE(screen != nullptr);
    const QRect available = screen->availableGeometry();

    QWidget widget;
    widget.setGeometry(available);
    widget.show();
    QCoreApplication::processEvents();

    clampWindowFrameToScreens(widget);
    QCoreApplication::processEvents();
    CHECK(available.contains(widget.frameGeometry()));
    widget.close();
}

TEST_CASE("window geometry: maximized window preserves maximized state and clamps normal geometry to available screen") {
    SettingsFixture f;
    REQUIRE(f.dir.isValid());

    QWidget writer;
    writer.setGeometry(100, 80, 400, 300);
    writer.showMaximized();
    QCoreApplication::processEvents();
    saveWindowGeometry(writer, f.settings);
    writer.close();

    const QRect newPrimary(1000, 1000, 500, 400);
    QWidget restored;
    REQUIRE(restoreWindowGeometry(restored, f.settings, QSize(1200, 800), {newPrimary}, newPrimary));
    CHECK(restored.isMaximized());
    const QRect normalRect = restored.normalGeometry().isValid() && !restored.normalGeometry().isEmpty()
                                 ? restored.normalGeometry()
                                 : restored.geometry();
    CHECK(newPrimary.contains(normalRect));
}

TEST_CASE("window geometry: maximized and fullscreen state survive a rejected Qt geometry on a smaller screen") {
    SettingsFixture f;
    REQUIRE(f.dir.isValid());
    QWidget writer;
    writer.setGeometry(2200, 100, 1100, 650);
    SUBCASE("maximized") {
        writer.showMaximized();
    }
    SUBCASE("fullscreen") {
        writer.showFullScreen();
    }
    QCoreApplication::processEvents();
    saveWindowGeometry(writer, f.settings);

    // Qt can reject its entire geometry record when the screen width changes.
    f.settings.setValue(ldirstat::settingskeys::kMainWindowGeometry, QByteArray("rejected"));
    const QRect laptop(0, 0, 1366, 768);
    QWidget restored;
    REQUIRE(restoreWindowGeometry(restored, f.settings, QSize(1200, 800), {laptop}, laptop));
    CHECK(restored.isMaximized() == writer.isMaximized());
    CHECK(restored.isFullScreen() == writer.isFullScreen());
    CHECK(restored.normalGeometry() == QRect(133, 59, 1100, 650));
}

TEST_CASE("MainWindow waits for exposure before finishing frame correction") {
    QTemporaryDir configDir;
    REQUIRE(configDir.isValid());
    const XdgConfigHomeOverride configOverride(configDir.path());
    ldirstat::MainWindow window;
    window.show();
    // Deliver queued callbacks before the platform exposes the window, as can happen on X11.
    QCoreApplication::sendPostedEvents();
    REQUIRE_FALSE(window.windowHandle()->isExposed());
    window.setGeometry(window.screen()->availableGeometry());
    processWindowEvents();
    REQUIRE(window.windowHandle()->isExposed());
    CHECK(isFrameInsideSingleAvailableScreen(window));

    // Subsequent user moves must not trigger another startup correction.
    window.move(-50, 20);
    QCoreApplication::processEvents();
    CHECK(window.frameGeometry().left() < 0);
}

TEST_CASE("MainWindow first launch fits full frameGeometry inside available screen") {
    QTemporaryDir configDir;
    REQUIRE(configDir.isValid());
    const XdgConfigHomeOverride configOverride(configDir.path());

    // Default size is 1200x800, which exceeds the 800x600 offscreen display; after show(), the full frame
    // including platform window borders must fit inside one screen's availableGeometry().
    ldirstat::MainWindow window;
    window.show();
    processWindowEvents();

    CHECK(isFrameInsideSingleAvailableScreen(window));
    window.close();
    QCoreApplication::processEvents();
}

TEST_CASE("MainWindow clamps disconnected-monitor and unmaximized frames inside available screen") {
    QTemporaryDir configDir;
    REQUIRE(configDir.isValid());
    const XdgConfigHomeOverride configOverride(configDir.path());

    const QScreen *screen = QGuiApplication::primaryScreen();
    REQUIRE(screen != nullptr);
    const QRect available = screen->availableGeometry();

    QRect normal;
    SUBCASE("normal size still fits") {
        normal = QRect(120, 100, 420, 310);
    }
    SUBCASE("disconnected screen") {
        normal = QRect(2200, 150, available.width(), available.height());
    }
    for (const auto state : {Qt::WindowNoState, Qt::WindowMaximized, Qt::WindowFullScreen}) {
        CAPTURE(static_cast<int>(state));
        ldirstat::AppSettings settings;
        QWidget writer;
        writer.setGeometry(normal);
        writer.setWindowState(state);
        saveWindowGeometry(writer, settings);

        ldirstat::MainWindow restored;
        restored.show();
        processWindowEvents();
        CHECK(restored.isFullScreen() == (state == Qt::WindowFullScreen));
        CHECK(restored.isMaximized() == (state == Qt::WindowMaximized));
        if (state != Qt::WindowNoState) {
            restored.showNormal();
            processWindowEvents();
            CHECK_FALSE(restored.isMaximized());
            CHECK_FALSE(restored.isFullScreen());
        }
        CHECK(isFrameInsideSingleAvailableScreen(restored));
        if (available.contains(normal)) CHECK(restored.geometry() == normal);
        restored.close();
        QCoreApplication::processEvents();
    }
}

TEST_CASE("MainWindow persists and restores graph type and window geometry across sessions") {
    QTemporaryDir configDir;
    REQUIRE(configDir.isValid());
    const XdgConfigHomeOverride configOverride(configDir.path());

    // First session: default graph type is PackedTreeMap; switch to FlameGraph, move/resize, and close.
    {
        ldirstat::MainWindow window;
        QToolButton *graphButton = findGraphTypeButton(window);
        REQUIRE(graphButton != nullptr);
        CHECK(graphButton->text() == QStringLiteral("Tree Map no headers"));
        CHECK(findMenuAction(graphButton, QStringLiteral("Tree Map no headers"))->isChecked());

        QAction *flameAction = findMenuAction(graphButton, QStringLiteral("Flame Graph"));
        REQUIRE(flameAction != nullptr);
        flameAction->trigger();
        CHECK(graphButton->text() == QStringLiteral("Flame Graph"));
        CHECK(flameAction->isChecked());

        window.setGeometry(40, 30, 520, 360);
        window.show();
        QCoreApplication::processEvents();
        window.close();
        QCoreApplication::processEvents();
    }

    // Second session: MainWindow restores FlameGraph and saved window geometry inside screen bounds.
    {
        ldirstat::MainWindow restored;
        QToolButton *graphButton = findGraphTypeButton(restored);
        REQUIRE(graphButton != nullptr);
        CHECK(graphButton->text() == QStringLiteral("Flame Graph"));
        CHECK(findMenuAction(graphButton, QStringLiteral("Flame Graph"))->isChecked());
        CHECK_FALSE(findMenuAction(graphButton, QStringLiteral("Tree Map no headers"))->isChecked());

        restored.show();
        processWindowEvents();
        CHECK(isFrameInsideSingleAvailableScreen(restored));
        CHECK(restored.size() == QSize(520, 360));

        // Switch to HeaderTreeMap and verify persistence immediately.
        QAction *headerAction = findMenuAction(graphButton, QStringLiteral("Tree Map - Directory Headers"));
        REQUIRE(headerAction != nullptr);
        headerAction->trigger();
        CHECK(graphButton->text() == QStringLiteral("Tree Map - Directory Headers"));
        restored.close();
        QCoreApplication::processEvents();
    }

    // Third session: HeaderTreeMap was persisted immediately even without closing explicitly.
    {
        ldirstat::MainWindow third;
        QToolButton *graphButton = findGraphTypeButton(third);
        REQUIRE(graphButton != nullptr);
        CHECK(graphButton->text() == QStringLiteral("Tree Map - Directory Headers"));
        CHECK(findMenuAction(graphButton, QStringLiteral("Tree Map - Directory Headers"))->isChecked());
    }
}

int main(int argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QT_SCALE_FACTOR", "1");
    qunsetenv("QT_SCREEN_SCALE_FACTORS");
    qunsetenv("QT_AUTO_SCREEN_SCALE_FACTOR");
    qunsetenv("QT_ENABLE_HIGHDPI_SCALING");
    QApplication app(argc, argv);
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
