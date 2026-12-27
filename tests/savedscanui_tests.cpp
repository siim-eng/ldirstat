#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "jobprogressdialog.h"
#include "scaninfo.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QLabel>
#include <QLocale>
#include <QProgressBar>
#include <QPushButton>
#include <QTest>

#include <cstdint>

using namespace ldirstat;

namespace {

void waitUntil(auto ready) {
    REQUIRE(QTest::qWaitFor(ready, 5000));
}

QLabel *labelWith(const QWidget &dialog, const QString &text) {
    for (auto *label : dialog.findChildren<QLabel *>())
        if (label->text() == text) return label;
    return nullptr;
}

} // namespace

TEST_CASE("only a live scan is writable, and every new scan gets another generation") {
    ScanInfo info;
    CHECK(info.readOnly());
    const uint64_t first = info.documentGeneration;

    info.replace(ScanInfo::Origin::Saved, {.program = "ncdu", .exportedAt = 5}, "/tmp/scan.json.gz");
    CHECK(info.readOnly());
    CHECK(info.details.program == "ncdu");
    CHECK(info.sourceFile == "/tmp/scan.json.gz");
    CHECK(info.documentGeneration > first);

    const uint64_t second = info.documentGeneration;
    info.replace(ScanInfo::Origin::Live, {.scannedAt = 7});
    CHECK_FALSE(info.readOnly());
    CHECK(info.details.program.empty());
    CHECK(info.details.exportedAt == 0);
    CHECK(info.sourceFile.isEmpty());
    CHECK(info.documentGeneration > second);
}

TEST_CASE("job progress appears after a delay and follows the job from a measured to an unmeasured phase") {
    constexpr uint64_t kTotal = uint64_t{1} << 40; // more than the int range of the bar
    JobProgress phases[] = {
        {.status = "Reading…", .done = kTotal / 4, .total = kTotal},
        {.status = "Sorting…", .details = "Entries: 12 <b>"},
        {.status = "Processing…", .done = 3, .total = 10, .barFormat = "%v / %m"},
    };
    size_t phase = 0;
    QElapsedTimer timer;
    timer.start();
    JobProgressDialog dialog(nullptr, "Open Saved Scan", [&] { return phases[phase]; }, [] {});
    CHECK(dialog.windowTitle() == "Open Saved Scan");
    CHECK(dialog.windowModality() == Qt::ApplicationModal);
    CHECK_FALSE(dialog.isVisible());
    waitUntil([&] { return dialog.isVisible(); });
    CHECK(timer.elapsed() >= 280); // Qt timers can fire slightly early

    const auto *bar = dialog.findChild<QProgressBar *>();
    REQUIRE(bar);
    CHECK(bar->text() == "25%");
    REQUIRE(labelWith(dialog, "Reading…"));
    const auto *details = labelWith(dialog, {});
    REQUIRE(details);
    CHECK_FALSE(details->isVisible());

    phases[0].done = kTotal + 1; // a file can grow while it is read
    waitUntil([&] { return bar->value() == bar->maximum(); });

    ++phase;
    waitUntil([&] { return labelWith(dialog, "Sorting…") != nullptr; });
    CHECK(bar->minimum() == bar->maximum()); // indeterminate
    CHECK(details->isVisible());
    CHECK(details->text() == "Entries: 12 <b>");
    CHECK(details->textFormat() == Qt::PlainText);

    ++phase;
    waitUntil([&] { return bar->text() == "3 / 10"; });
    CHECK_FALSE(details->isVisible());
}

TEST_CASE("job progress above the int range is complete only at the end and shows exact counts") {
    constexpr uint64_t kTotal = (uint64_t{1} << 31) + 1;
    JobProgress progress{.done = kTotal - 1, .total = kTotal};
    SUBCASE("percentage") {
        const JobProgressDialog dialog(nullptr, "Job", [&] { return progress; }, [] {});
        CHECK(dialog.findChild<QProgressBar *>()->text() == "99%");
    }
    SUBCASE("counts") {
        progress.barFormat = "%v / %m";
        const JobProgressDialog dialog(nullptr, "Job", [&] { return progress; }, [] {});
        CHECK(dialog.findChild<QProgressBar *>()->text() == "2147483648 / 2147483649");
    }
    SUBCASE("complete") {
        progress.done = kTotal;
        const JobProgressDialog dialog(nullptr, "Job", [&] { return progress; }, [] {});
        CHECK(dialog.findChild<QProgressBar *>()->text() == "100%");
    }
}

TEST_CASE("job progress requests a stop once and stays open until the job ends") {
    JobProgress progress{.status = "Working…", .total = 10};
    int stops = 0;
    JobProgressDialog dialog(nullptr, "Job", [&] { return progress; }, [&] { ++stops; });
    dialog.show();
    auto *stop = dialog.findChild<QPushButton *>();
    REQUIRE(stop);
    SUBCASE("Stop") {
        stop->click();
    }
    SUBCASE("Escape") {
        QKeyEvent key(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QApplication::sendEvent(&dialog, &key);
    }
    SUBCASE("window close") {
        dialog.close();
    }
    CHECK(stops == 1);
    CHECK_FALSE(stop->isEnabled());
    dialog.close();
    CHECK(stops == 1);
    CHECK(dialog.isVisible());

    // The job can go on for a moment. Its progress is shown, but not its status.
    progress.done = 4;
    waitUntil([&] { return dialog.findChild<QProgressBar *>()->value() == 4; });
    CHECK(labelWith(dialog, "Stopping…"));
    CHECK_FALSE(labelWith(dialog, "Working…"));
}

int main(int argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    // The input method plugin of the desktop can leak memory, which fails the test in a sanitizer build.
    qunsetenv("QT_IM_MODULES");
    qunsetenv("QT_IM_MODULE");
    QLocale::setDefault(QLocale::c()); // the progress bar formats its numbers
    QApplication app(argc, argv);
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
