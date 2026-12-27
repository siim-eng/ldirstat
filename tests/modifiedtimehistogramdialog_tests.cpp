#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "dialogtesthelpers.h"
#include "entrytooltip.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistwindow.h"
#include "modifiedtimehistogram.h"
#include "modifiedtimehistogramdialog.h"
#include "rangeslider.h"
#include "themecolors.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDateTime>
#include <QKeyEvent>
#include <QLabel>
#include <QPointer>
#include <QTableView>
#include <QTimer>
#include <QToolButton>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

namespace {

using namespace ldirstat;
using ldirstat::test::DialogTestTree;
using ldirstat::test::findOpenFileListWindow;
using ldirstat::test::waitForPublishedResult;

uint32_t currentEpochMinutes() {
    const qint64 seconds = QDateTime::currentSecsSinceEpoch();
    return seconds > 0 ? static_cast<uint32_t>(seconds / 60) : 0;
}

const QLabel *findSummaryLabel(const QDialog &dialog) {
    for (const QLabel *label : dialog.findChildren<const QLabel *>()) {
        if (label->text().contains(QStringLiteral("Showing 24 bins")) || label->text().contains(QStringLiteral("No files"))) {
            return label;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("formatHistogramBucketDuration formats days, hours, and minutes cleanly") {
    CHECK(formatHistogramBucketDuration(0) == QStringLiteral("1 minute"));
    CHECK(formatHistogramBucketDuration(10) == QStringLiteral("1 minute"));
    CHECK(formatHistogramBucketDuration(24) == QStringLiteral("1 minute"));
    CHECK(formatHistogramBucketDuration(30) == QStringLiteral("~1 minute"));
    CHECK(formatHistogramBucketDuration(100) == QStringLiteral("~4 minutes"));
    CHECK(formatHistogramBucketDuration(24 * 45) == QStringLiteral("45 minutes"));
    CHECK(formatHistogramBucketDuration(24 * 60) == QStringLiteral("1 hour"));
    CHECK(formatHistogramBucketDuration(24 * 90) == QStringLiteral("1 hour, 30 minutes"));
    CHECK(formatHistogramBucketDuration(24 * 90 + 1) == QStringLiteral("~1 hour, 30 minutes"));
    CHECK(formatHistogramBucketDuration(24 * 1440) == QStringLiteral("1 day"));
    CHECK(formatHistogramBucketDuration(24 * (1440 + 60)) == QStringLiteral("1 day, 1 hour"));
    CHECK(formatHistogramBucketDuration(24 * (1440 + 5)) == QStringLiteral("1 day, 5 minutes"));
    CHECK(formatHistogramBucketDuration(24 * (2 * 1440 + 3 * 60 + 4)) == QStringLiteral("2 days, 3 hours, 4 minutes"));
    CHECK(formatHistogramBucketDuration(365ULL * 1440) == QStringLiteral("15 days, 5 hours"));
    CHECK(formatHistogramBucketDuration(1826ULL * 1440) == QStringLiteral("76 days, 2 hours"));

    // Approximate spans >= 1 day omit minutes and round to the nearest hour.
    CHECK(formatHistogramBucketDuration(24ULL * (76 * 1440 + 2 * 60 + 55) + 1) == QStringLiteral("~76 days, 3 hours"));
    CHECK(formatHistogramBucketDuration(24ULL * (76 * 1440 + 2 * 60 + 10) + 1) == QStringLiteral("~76 days, 2 hours"));
    CHECK(formatHistogramBucketDuration(24ULL * (1 * 1440 + 23 * 60 + 55) + 1) == QStringLiteral("~2 days"));
}

TEST_CASE("ModifiedTimeHistogramDialog enables per-row Find Files buttons, stays open, and checks exact range and size") {
    const uint32_t now = currentEpochMinutes();
    REQUIRE(now > 24 * 1440);

    // 24-day span -> 1 day per bin (with oldest-a.txt at `start` so bounds.earliestMinutes == start).
    const uint32_t start = now - 24 * 1440;
    DialogTestTree tree("/archive");
    const EntryRef sub = tree.dir(tree.root, "sub");
    tree.file(tree.root, "oldest-a.txt", 4096, start);
    tree.file(sub, "oldest-b.mp4", 8192, start + 20);
    tree.file(tree.root, "newest.png", 2048, now);
    tree.file(tree.root, "unknown.log", 1024, 0);
    tree.file(tree.root, "symlink-in-bin.txt", 512, start + 15, EntryType::Symlink);

    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    ModifiedTimeHistogramDialog dialog(tree.entries, tree.names, tree.root, colors);
    dialog.show();
    QCoreApplication::processEvents();
    CHECK_FALSE(dialog.isModal());

    auto *slider = dialog.findChild<RangeSlider *>();
    REQUIRE(slider != nullptr);
    const uint32_t appliedLower = static_cast<uint32_t>(slider->lowerValue());
    const uint32_t appliedUpper = static_cast<uint32_t>(slider->upperValue());
    const ModifiedTimeHistogram expectedBins =
        ModifiedTimeHistogramBuilder(tree.entries).build(tree.root, appliedLower, appliedUpper);

    const uint64_t spanMinutes = static_cast<uint64_t>(appliedUpper - appliedLower);
    const QLabel *summary = findSummaryLabel(dialog);
    REQUIRE(summary != nullptr);
    CHECK(summary->text().contains(QStringLiteral("(%1 each)").arg(formatHistogramBucketDuration(spanMinutes))));

    const QList<QToolButton *> buttons = dialog.findChildren<QToolButton *>();
    REQUIRE(buttons.size() == static_cast<int>(kModifiedTimeHistogramBinCount));
    CHECK(buttons[0]->isEnabled());
    CHECK(buttons[23]->isEnabled());
    for (int i = 1; i < 23; ++i)
        CHECK_FALSE(buttons[i]->isEnabled());

    std::vector<ModifiedTimeRange> requested;
    QObject::connect(&dialog, &ModifiedTimeHistogramDialog::findFilesRequested, [&](ModifiedTimeRange range) {
        requested.push_back(range);
    });

    buttons[0]->click();
    CHECK(dialog.isVisible());
    REQUIRE(requested.size() == 1);
    CHECK(requested[0] == ModifiedTimeRange{expectedBins[0].startMinutes, expectedBins[0].endMinutes});

    // Can open another bin from the same histogram without reopening it.
    buttons[23]->click();
    CHECK(dialog.isVisible());
    REQUIRE(requested.size() == 2);
    CHECK(requested[1] == ModifiedTimeRange{expectedBins[23].startMinutes, expectedBins[23].endMinutes});

    // Open FileListWindow with the chosen bucket range and verify exact count and byte total parity with bin 0.
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    hub.openWindow(tree.root, tree.root, TypeFilter::none(), requested[0]);
    FileListWindow *window = findOpenFileListWindow();
    REQUIRE(window != nullptr);

    const QList<QToolButton *> filterButtons = window->findChildren<QToolButton *>(Qt::FindDirectChildrenOnly);
    CHECK(std::ranges::any_of(filterButtons,
                              [](const QToolButton *button) { return button->text() == QStringLiteral("Custom range"); }));

    const QString countsText = waitForPublishedResult(window);
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table != nullptr);
    CHECK(table->model()->rowCount() == static_cast<int>(expectedBins[0].fileCount));
    CHECK(countsText.contains(formatSizePrecise(expectedBins[0].totalSize)));

    hub.closeAll();
    QCoreApplication::processEvents();
}

TEST_CASE("ModifiedTimeHistogramDialog activates focused row button on Return/Enter without closing") {
    const uint32_t now = currentEpochMinutes();
    REQUIRE(now > 24 * 1440);

    const uint32_t start = now - 24 * 1440;
    DialogTestTree tree("/archive");
    tree.file(tree.root, "first.txt", 4096, start);
    tree.file(tree.root, "last.txt", 2048, now);

    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Enter}) {
        ModifiedTimeHistogramDialog dialog(tree.entries, tree.names, tree.root, colors);
        dialog.show();
        QCoreApplication::processEvents();

        std::vector<ModifiedTimeRange> requested;
        QObject::connect(&dialog, &ModifiedTimeHistogramDialog::findFilesRequested, [&](ModifiedTimeRange range) {
            requested.push_back(range);
        });

        auto *slider = dialog.findChild<RangeSlider *>();
        REQUIRE(slider != nullptr);
        const ModifiedTimeHistogram expectedBins =
            ModifiedTimeHistogramBuilder(tree.entries)
                .build(tree.root, static_cast<uint32_t>(slider->lowerValue()), static_cast<uint32_t>(slider->upperValue()));

        const QList<QToolButton *> buttons = dialog.findChildren<QToolButton *>();
        REQUIRE(buttons.size() == static_cast<int>(kModifiedTimeHistogramBinCount));
        REQUIRE(buttons[0]->isEnabled());

        buttons[0]->setFocus();
        QCoreApplication::processEvents();
        QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
        QApplication::sendEvent(buttons[0], &press);

        CHECK(dialog.isVisible());
        REQUIRE(requested.size() == 1);
        CHECK(requested.front() == ModifiedTimeRange{expectedBins[0].startMinutes, expectedBins[0].endMinutes});
    }
}

TEST_CASE("ModifiedTimeHistogramDialog disables all row buttons when no known timestamps exist") {
    DialogTestTree tree("/empty");
    tree.file(tree.root, "unknown.txt", 1024, 0);

    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    ModifiedTimeHistogramDialog dialog(tree.entries, tree.names, tree.root, colors);

    int requestedCount = 0;
    QObject::connect(&dialog, &ModifiedTimeHistogramDialog::findFilesRequested, [&](ModifiedTimeRange) { ++requestedCount; });

    const QLabel *summary = findSummaryLabel(dialog);
    REQUIRE(summary != nullptr);
    CHECK(summary->text().contains(QStringLiteral("No files with known modified timestamps")));

    const QList<QToolButton *> buttons = dialog.findChildren<QToolButton *>();
    REQUIRE(buttons.size() == static_cast<int>(kModifiedTimeHistogramBinCount));
    for (const QToolButton *button : buttons)
        CHECK_FALSE(button->isEnabled());

    dialog.reject();
    CHECK(requestedCount == 0);
}

TEST_CASE("FileListHub returns focus to histogram and stops its slider timer on closeAll before stores clear") {
    const uint32_t now = currentEpochMinutes();
    REQUIRE(now > 24 * 1440);

    const uint32_t start = now - 24 * 1440;
    DialogTestTree tree("/archive");
    tree.file(tree.root, "first.txt", 4096, start);
    tree.file(tree.root, "last.txt", 2048, now);

    tree.entries[tree.root].flags = DirEntry::kIncompleteSubtreeFlag;
    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);

    QPointer<ModifiedTimeHistogramDialog> dialog = new ModifiedTimeHistogramDialog(tree.entries, tree.names, tree.root, colors);
    hub.trackWindow(dialog);
    QObject::connect(dialog, &ModifiedTimeHistogramDialog::findFilesRequested, &hub, [&](ModifiedTimeRange range) {
        hub.openWindow(tree.root, tree.root, TypeFilter::none(), range, dialog);
    });
    dialog->showMaximized();
    dialog->activateWindow();
    QCoreApplication::processEvents();

    const QList<QToolButton *> buttons = dialog->findChildren<QToolButton *>();
    REQUIRE(buttons.size() == static_cast<int>(kModifiedTimeHistogramBinCount));
    REQUIRE(buttons[0]->isEnabled());

    // Escape should restore the minimized histogram to its previous maximized state.
    buttons[0]->click();
    QCoreApplication::processEvents();
    CHECK(dialog->isVisible());
    FileListWindow *window = findOpenFileListWindow();
    REQUIRE(window != nullptr);
    CHECK(QApplication::activeWindow() == window);
    CHECK(ldirstat::test::hasCoverageWarning(*dialog));
    CHECK(ldirstat::test::hasCoverageWarning(*window));

    dialog->showMinimized();
    QCoreApplication::processEvents();
    REQUIRE(dialog->isMinimized());
    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(window, &escape);
    QCoreApplication::processEvents();
    REQUIRE(dialog != nullptr);
    CHECK(dialog->isVisible());
    CHECK_FALSE(dialog->isMinimized());
    CHECK(dialog->isMaximized());
    CHECK(QApplication::activeWindow() == dialog.data());

    // The timer must stop before closeAll() returns, even if Qt defers deleting the dialog.
    auto *slider = dialog->findChild<RangeSlider *>();
    REQUIRE(slider != nullptr);
    slider->setLowerValue(slider->upperValue() - 24 * 60);
    QPointer<QTimer> timer = dialog->findChild<QTimer *>(Qt::FindDirectChildrenOnly);
    REQUIRE((timer && timer->isActive()));

    hub.closeAll();
    CHECK_FALSE((timer && timer->isActive()));
    tree.entries.clear();
    tree.names.clear();

    QCoreApplication::processEvents();
    CHECK(dialog == nullptr);
}

TEST_CASE("ModifiedTimeHistogramDialog updates bucket duration label when slider range changes") {
    const uint32_t now = currentEpochMinutes();
    REQUIRE(now > 48 * 60);

    DialogTestTree tree("/recent");
    tree.file(tree.root, "a.txt", 1024, now - 48 * 60);
    tree.file(tree.root, "b.txt", 1024, now);

    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    ModifiedTimeHistogramDialog dialog(tree.entries, tree.names, tree.root, colors);

    auto *slider = dialog.findChild<RangeSlider *>();
    REQUIRE(slider != nullptr);
    const uint64_t initialSpan = static_cast<uint64_t>(slider->upperValue() - slider->lowerValue());
    const QLabel *summary = findSummaryLabel(dialog);
    REQUIRE(summary != nullptr);
    CHECK(summary->text().contains(QStringLiteral("(%1 each)").arg(formatHistogramBucketDuration(initialSpan))));

    slider->setLowerValue(slider->upperValue() - 24 * 60);

    // Wait for the 100 ms debounce timer to apply the new range.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline && !summary->text().contains(QStringLiteral("(1 hour each)"))) {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(summary->text().contains(QStringLiteral("(1 hour each)")));
}

int main(int argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
