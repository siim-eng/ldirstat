#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include "dialogtesthelpers.h"
#include "entrytooltip.h"
#include "filelist/filelisthub.h"
#include "filelist/filelistmodel.h"
#include "savedscan/savedscan.h"
#include "scanerrors.h"
#include "scanner.h"
#include "scanproblems.h"

#include <QAction>
#include <QDialog>
#include <QKeyEvent>
#include <QPushButton>
#include <QTemporaryFile>
#include <QToolButton>

#include <atomic>
#include <cerrno>
#include <map>
#include <stop_token>
#include <string>
#include <utility>

using namespace ldirstat;

TEST_CASE("unknown metadata, zero bytes and partial totals stay distinct in tooltips and Find Files") {
    test::DialogTestTree tree("/tree");
    auto empty = tree.file(tree.root, "empty", 0);
    auto missing = tree.file(tree.root, "missing", 0);
    auto locked = tree.dir(tree.root, "locked");
    auto clean = tree.dir(tree.root, "complete");
    tree.entries[tree.root].flags = DirEntry::kIncompleteSubtreeFlag;
    tree.entries[tree.root].fileCount = 2;
    tree.entries[tree.root].dirCount = 2;
    ScanProblems problems;
    problems.record(tree.entries[missing], missing, ScanProblem::StatFailed, EIO);
    problems.record(tree.entries[locked], locked, ScanProblem::OpenFailed, EACCES);
    CHECK(entryTooltip(tree.entries, tree.names, tree.root).contains("≥2 dirs, ≥2 files"));
    CHECK(entryTooltip(tree.entries, tree.names, locked).contains("? dirs, ? files"));
    CHECK(entryTooltip(tree.entries, tree.names, clean).contains("0 dirs, 0 files"));
    CHECK(entryTooltip(tree.entries, tree.names, empty).contains("Size on disk: 0 B"));
    CHECK(entryTooltip(tree.entries, tree.names, missing).contains("Size on disk: ?"));

    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    hub.openWindow(tree.root, tree.root);
    auto *window = test::findOpenFileListWindow();
    REQUIRE(window);
    test::waitForPublishedResult(window);
    CHECK(test::hasCoverageWarning(*window));
    auto *table = window->findChild<QTableView *>();
    REQUIRE(table);
    auto *model = table->model();
    REQUIRE(model->rowCount() == 2);
    for (int row = 0; row < 2; ++row) {
        const bool known = model->index(row, FileListModel::NameColumn).data().toString() == "empty";
        CHECK(model->index(row, FileListModel::SizeColumn).data().toString() == (known ? "0 B" : "?"));
    }
    window->close();
    hub.openWindow(tree.root, clean);
    window = test::findOpenFileListWindow();
    REQUIRE(window);
    CHECK_FALSE(test::hasCoverageWarning(*window));
    hub.closeAll();
}

TEST_CASE("the summary does not call imported file problems directories") {
    test::DialogTestTree tree("/tree");
    ScanProblems problems;
    const auto record = [&](EntryRef ref, ScanProblem problem) {
        problems.record(tree.entries[ref], ref, problem);
    };
    record(tree.file(tree.root, "file", 0), ScanProblem::ImportedError);
    record(tree.file(tree.root, "special", 0, EntryType::Other), ScanProblem::Excluded);
    CHECK(scanSummary(tree.entries, problems) == "Scan incomplete — 1 entry with a read error · 1 entry excluded.");

    record(tree.dir(tree.root, "imported"), ScanProblem::ImportedError);
    record(tree.dir(tree.root, "excluded"), ScanProblem::Excluded);
    record(tree.dir(tree.root, "unreadable"), ScanProblem::ReadFailed);
    record(tree.dir(tree.root, "skipped"), ScanProblem::NotScanned);
    CHECK(scanSummary(tree.entries, problems)
          == "Scan incomplete — 1 directory read error · 1 directory not scanned · 2 entries with read errors · 2 entries excluded.");
}

TEST_CASE("scan error details reopen after dismissal, navigate to exact rows and detach before store mutation") {
    test::DialogTestTree tree("/tree");
    const auto dir = tree.dir(tree.root, "denied");
    const auto file = tree.file(tree.root, "unknown", 0, EntryType::Other);
    ScanProblems problems;
    problems.record(tree.entries[dir], dir, ScanProblem::OpenFailed, EACCES);
    problems.record(tree.entries[file], file, ScanProblem::StatFailed, EIO);
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    std::vector<EntryRef> shown;
    QObject::connect(&hub, &FileListHub::showEntryRequested, [&](EntryRef ref) { shown.push_back(ref); });
    ScanErrorBar bar(hub, problems, nullptr);
    CHECK_FALSE(bar.action()->isVisible());
    bar.refresh();
    REQUIRE(bar.isVisible());
    auto *dismiss = bar.findChild<QToolButton *>();
    REQUIRE(dismiss);
    dismiss->click();
    CHECK_FALSE(bar.isVisible());
    REQUIRE(bar.action()->isVisible());
    bar.action()->trigger();
    QApplication::processEvents();
    QPointer<QDialog> dialog;
    for (auto *widget : QApplication::topLevelWidgets()) {
        if (widget->isVisible() && widget->windowTitle() == "Scan Errors") dialog = qobject_cast<QDialog *>(widget);
    }
    REQUIRE(dialog);
    CHECK_FALSE(dialog->isModal());
    auto *table = dialog->findChild<QTableView *>();
    REQUIRE(table);
    auto *model = table->model();
    REQUIRE(model->rowCount() == 2);
    CHECK(model->index(0, 0).data().toString() == "/tree/denied");
    CHECK(model->index(1, 1).data().toString() == "Read metadata");
    CHECK(model->index(1, 2).data().toString() == scanReason(tree.entries[file]));
    emit table->clicked(model->index(1, 2));
    table->setCurrentIndex(model->index(0, 0));
    QKeyEvent key(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(table, &key);
    CHECK(shown == std::vector{file, dir});
    CHECK(dialog->isVisible());
    hub.closeAll();
    CHECK_FALSE((dialog && dialog->isVisible()));
    problems = {};
    tree.entries.clear();
    tree.names.clear();
    bar.refresh();
    QApplication::processEvents();
    CHECK_FALSE(bar.action()->isVisible());
    CHECK_FALSE(dialog);
}

TEST_CASE("a loaded scan shows its saved reasons or says that they were not saved") {
    const QString notSaved = QStringLiteral("The reason was not saved");
    using Row = std::pair<QString, QString>;
    std::map<QString, Row> expected;
    std::string extension;
    SUBCASE("saved by LDirStat") {
        extension = R"(,"ld_version":1)";
        expected = {{"/data/denied", {"Open directory", errnoMessage(EACCES)}},
                    {"/data/file", {"Read metadata", errnoMessage(EIO)}},
                    {"/data/no number", {"Read directory", notSaved}},
                    {"/data/cut", {"Directory partially scanned", "Scan entry limit reached"}},
                    {"/data/pattern", {"Excluded from the scan", notSaved}}};
    }
    SUBCASE("saved by another program") {
        expected = {{"/data/denied", {"Read directory", notSaved}},
                    {"/data/file", {"Read error", notSaved}},
                    {"/data/no number", {"Read directory", notSaved}},
                    {"/data/cut", {"Read directory", notSaved}},
                    {"/data/pattern", {"Excluded from the scan", notSaved}}};
    }
    const std::string json = R"([1,2,{"progname":"x","progver":"1","timestamp":1797984910)" + extension + R"(},[{"name":"/data"},
[{"name":"denied","read_error":true,"ld_problem":"open","ld_errno":13}],
{"name":"file","read_error":true,"ld_problem":"stat","ld_errno":5},
[{"name":"no number","read_error":true,"ld_problem":"read"}],
[{"name":"cut","read_error":true,"ld_problem":"truncated"}],
{"name":"pattern","excluded":"pattern"}]])";
    QTemporaryFile file;
    REQUIRE(file.open());
    REQUIRE(file.write(json.data(), static_cast<qint64>(json.size())) == static_cast<qint64>(json.size()));
    REQUIRE(file.seek(0));
    LoadedScan loaded;
    std::atomic<uint64_t> bytesRead{0};
    REQUIRE(loadScan(file.handle(), loaded, 1, std::stop_token{}, bytesRead).kind == SavedScanError::Kind::None);

    // The hub and the bar keep their references while the stores get the loaded tree.
    test::DialogTestTree tree("/old");
    Scanner scanner(tree.entries, tree.names);
    FileListHub hub(tree.entries, tree.names, tree.scan, nullptr);
    ScanErrorBar bar(hub, scanner.problems(), nullptr);
    bar.refresh();
    REQUIRE_FALSE(bar.action()->isVisible());
    tree.entries.swap(loaded.entries);
    tree.names.swap(loaded.names);
    scanner.adoptProblems(std::move(loaded.problems));
    bar.refresh();
    REQUIRE(bar.action()->isVisible());
    bar.action()->trigger();

    QTableView *table = nullptr;
    for (auto *widget : QApplication::topLevelWidgets()) {
        if (widget->isVisible() && widget->windowTitle() == "Scan Errors") table = widget->findChild<QTableView *>();
    }
    REQUIRE(table);
    const auto *model = table->model();
    std::map<QString, Row> shown;
    for (int row = 0; row < model->rowCount(); ++row) {
        const auto text = [&](int column) {
            return model->index(row, column).data().toString();
        };
        shown[text(0)] = {text(1), text(2)};
        CHECK(model->index(row, 0).data(Qt::ToolTipRole).toString().contains(text(1) + QStringLiteral(" — ") + text(2)));
    }
    CHECK(shown == expected);

    hub.closeAll();
    scanner.clearResults();
    tree.entries.clear();
    tree.names.clear();
    bar.refresh();
    CHECK_FALSE(bar.isVisible());
    CHECK_FALSE(bar.action()->isVisible());
}

int main(int argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    doctest::Context context;
    context.applyCommandLine(argc, argv);
    return context.run();
}
