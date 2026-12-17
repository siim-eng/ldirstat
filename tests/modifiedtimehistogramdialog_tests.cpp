#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "direntrystore.h"
#include "filecategorizer.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistwindow.h"
#include "modifiedtimehistogram.h"
#include "modifiedtimehistogramdialog.h"
#include "namestore.h"
#include "rangeslider.h"
#include "themecolors.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDateTime>
#include <QLabel>
#include <QTableView>
#include <QToolButton>

#include <chrono>
#include <cstdint>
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

    EntryRef file(EntryRef parent,
                  std::string_view name,
                  uint64_t size,
                  uint32_t modifiedMinutes,
                  EntryType type = EntryType::File) {
        const EntryRef ref = add(parent, name, type);
        DirEntry &entry = entries[ref];
        entry.allocatedSize = size;
        entry.apparentSize = size;
        entry.hardLinks = type == EntryType::File ? 1 : 0;
        entry.setModifiedMinutes(modifiedMinutes);
        if (type == EntryType::File) entry.fileType = FileCategorizer::categorize(name);
        return ref;
    }
};

uint32_t currentEpochMinutes() {
    const qint64 seconds = QDateTime::currentSecsSinceEpoch();
    return seconds > 0 ? static_cast<uint32_t>(seconds / 60) : 0;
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
    CHECK(formatHistogramBucketDuration(24 * 1440) == QStringLiteral("1 day"));
    CHECK(formatHistogramBucketDuration(24 * (1440 + 60)) == QStringLiteral("1 day, 1 hour"));
    CHECK(formatHistogramBucketDuration(24 * (1440 + 5)) == QStringLiteral("1 day, 5 minutes"));
    CHECK(formatHistogramBucketDuration(24 * (2 * 1440 + 3 * 60 + 4)) == QStringLiteral("2 days, 3 hours, 4 minutes"));
    CHECK(formatHistogramBucketDuration(365ULL * 1440) == QStringLiteral("15 days, 5 hours"));
    CHECK(formatHistogramBucketDuration(1826ULL * 1440) == QStringLiteral("76 days, 2 hours"));
}

TEST_CASE("ModifiedTimeHistogramDialog enables per-row Find Files buttons for populated bins and updates top label") {
    const uint32_t now = currentEpochMinutes();
    REQUIRE(now > 24 * 1440);

    // 24-day span -> 1 day per bin (with oldest-a.txt at `start` so bounds.earliestMinutes == start).
    const uint32_t start = now - 24 * 1440;
    Tree tree("/archive");
    const EntryRef sub = tree.dir(tree.root, "sub");
    tree.file(tree.root, "oldest-a.txt", 4096, start);
    tree.file(sub, "oldest-b.mp4", 8192, start + 20);
    tree.file(tree.root, "newest.png", 2048, now);
    tree.file(tree.root, "unknown.log", 1024, 0);
    tree.file(tree.root, "symlink-in-bin.txt", 512, start + 15, EntryType::Symlink);

    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    ModifiedTimeHistogramDialog dialog(tree.entries, tree.names, tree.root, colors);

    auto *slider = dialog.findChild<RangeSlider *>();
    REQUIRE(slider != nullptr);
    const uint64_t spanMinutes = static_cast<uint64_t>(slider->upperValue() - slider->lowerValue());
    const QLabel *summary = findSummaryLabel(dialog);
    REQUIRE(summary != nullptr);
    CHECK(summary->text().contains(QStringLiteral("(%1 each)").arg(formatHistogramBucketDuration(spanMinutes))));

    const QList<QToolButton *> buttons = dialog.findChildren<QToolButton *>();
    REQUIRE(buttons.size() == static_cast<int>(kModifiedTimeHistogramBinCount));
    CHECK(buttons[0]->isEnabled());
    CHECK(buttons[23]->isEnabled());
    for (int i = 1; i < 23; ++i)
        CHECK_FALSE(buttons[i]->isEnabled());

    CHECK_FALSE(dialog.selectedModifiedRange().has_value());

    buttons[0]->click();
    CHECK(dialog.result() == QDialog::Accepted);
    REQUIRE(dialog.selectedModifiedRange().has_value());

    // Open FileListWindow with the chosen bucket range and verify exact parity with bin 0 (2 files: oldest-a.txt, oldest-b.mp4).
    FileListHub hub(tree.entries, tree.names, nullptr);
    hub.openWindow(tree.root, tree.root, TypeFilter::none(), dialog.selectedModifiedRange());
    FileListWindow *window = findOpenFileListWindow();
    REQUIRE(window != nullptr);

    const QList<QToolButton *> filterButtons = window->findChildren<QToolButton *>(Qt::FindDirectChildrenOnly);
    REQUIRE(filterButtons.size() == 2);
    CHECK(filterButtons[1]->text() == QStringLiteral("Custom range"));

    waitForPublishedResult(window);
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table != nullptr);
    CHECK(table->model()->rowCount() == 2);

    hub.closeAll();
    QCoreApplication::processEvents();
}

TEST_CASE("ModifiedTimeHistogramDialog disables all row buttons when no known timestamps exist") {
    Tree tree("/empty");
    tree.file(tree.root, "unknown.txt", 1024, 0);

    const ThemeColors colors = ThemeColors::fromPalette(QApplication::palette());
    ModifiedTimeHistogramDialog dialog(tree.entries, tree.names, tree.root, colors);

    const QLabel *summary = findSummaryLabel(dialog);
    REQUIRE(summary != nullptr);
    CHECK(summary->text().contains(QStringLiteral("No files with known modified timestamps")));

    const QList<QToolButton *> buttons = dialog.findChildren<QToolButton *>();
    REQUIRE(buttons.size() == static_cast<int>(kModifiedTimeHistogramBinCount));
    for (const QToolButton *button : buttons)
        CHECK_FALSE(button->isEnabled());

    dialog.reject();
    CHECK_FALSE(dialog.selectedModifiedRange().has_value());
}

TEST_CASE("ModifiedTimeHistogramDialog updates bucket duration label when slider range changes") {
    const uint32_t now = currentEpochMinutes();
    REQUIRE(now > 48 * 60);

    Tree tree("/recent");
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
