#include "mainwindowbuilder.h"
#include "appsettings.h"
#include "mainwindow.h"

#include "dirlistview.h"
#include "flamegraphwidget.h"
#include "headertreemapwidget.h"
#include "iconutil.h"
#include "mountspacebar.h"
#include "packedtreemapwidget.h"
#include "scanerrors.h"
#include "scanprogresswidget.h"
#include "welcomewidget.h"
#include "windowsettings.h"

#include <QAction>
#include <QActionGroup>
#include <QDir>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QMenu>
#include <QSplitter>
#include <QStackedWidget>
#include <QStyle>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>

namespace ldirstat {

void MainWindowBuilder::build(MainWindow *w) {
    configureWindow(w);
    buildToolbar(w);
    buildAnalysisWidgets(w);
    buildScanPollTimer(w);
    buildCentralView(w);
    const GraphTypeActions graphTypeActions = buildGraphTypeMenu(w);
    buildHelpMenu(w);
    connectCoreSignals(w);
    connectGraphTypeSignals(w, graphTypeActions);
    connectVisibilitySignals(w);
    updateGraphControlsVisibility(w);
}

void MainWindowBuilder::configureWindow(MainWindow *w) {
    w->setWindowTitle("LDirStat");
    AppSettings settings;
    restoreWindowGeometry(*w, settings, QSize(1200, 800));

    auto *quitAction = new QAction(MainWindow::tr("Quit"), w);
    quitAction->setShortcuts({QKeySequence(Qt::CTRL | Qt::Key_Q), QKeySequence(Qt::Key_Escape)});
    quitAction->setShortcutContext(Qt::WindowShortcut);
    quitAction->setAutoRepeat(false);
    w->addAction(quitAction);
    QObject::connect(quitAction, &QAction::triggered, w, &QWidget::close);

    auto *findAction = new QAction(MainWindow::tr("Find Files"), w);
    findAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_F));
    findAction->setShortcutContext(Qt::WindowShortcut);
    w->addAction(findAction);
    QObject::connect(findAction, &QAction::triggered, w, &MainWindow::findFiles);
}

void MainWindowBuilder::buildToolbar(MainWindow *w) {
    w->toolbar_ = w->addToolBar(MainWindow::tr("Main"));
    w->toolbar_->setMovable(false);
    w->toolbar_->setFloatable(false);
    w->toolbar_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    w->toolbar_->setVisible(false);

    auto *breadcrumbWidget = new QWidget(w->toolbar_);
    breadcrumbWidget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    auto *breadcrumbLayout = new QHBoxLayout(breadcrumbWidget);
    breadcrumbLayout->setContentsMargins(0, 0, 0, 0);
    breadcrumbLayout->setSpacing(4);

    w->breadcrumbPathWidget_ = new QWidget(breadcrumbWidget);
    w->breadcrumbPathWidget_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    w->breadcrumbPathLayout_ = new QHBoxLayout(w->breadcrumbPathWidget_);
    w->breadcrumbPathLayout_->setContentsMargins(0, 0, 0, 0);
    w->breadcrumbPathLayout_->setSpacing(2);

    w->breadcrumbCopyButton_ = new QToolButton(breadcrumbWidget);
    w->breadcrumbCopyButton_->setIcon(themedIcon(w, QStringLiteral("edit-copy-symbolic"), QStyle::SP_FileIcon));
    w->breadcrumbCopyButton_->setToolTip(MainWindow::tr("Copy directory path"));
    w->breadcrumbCopyButton_->setFocusPolicy(Qt::NoFocus);
    QObject::connect(w->breadcrumbCopyButton_, &QToolButton::clicked, w, &MainWindow::copyCurrentDirectoryPath);

    w->breadcrumbClearButton_ = new QToolButton(breadcrumbWidget);
    w->breadcrumbClearButton_->setIcon(themedIcon(w, QStringLiteral("edit-clear-symbolic"), QStyle::SP_DialogResetButton));
    w->breadcrumbClearButton_->setToolTip(MainWindow::tr("Clear to root directory"));
    w->breadcrumbClearButton_->setFocusPolicy(Qt::NoFocus);
    QObject::connect(w->breadcrumbClearButton_, &QToolButton::clicked, w, &MainWindow::clearDirectoryBreadcrumb);

    breadcrumbLayout->addWidget(w->breadcrumbPathWidget_);
    breadcrumbLayout->addWidget(w->breadcrumbCopyButton_);
    breadcrumbLayout->addWidget(w->breadcrumbClearButton_);
    w->toolbar_->addWidget(breadcrumbWidget);

    w->overviewAction_ = w->toolbar_->addAction(themedIcon(w, QStringLiteral("go-home-symbolic"), QStyle::SP_DirHomeIcon),
                                                MainWindow::tr("Overview"));
    QObject::connect(w->overviewAction_, &QAction::triggered, w, &MainWindow::onOverview);

    auto *actionsButton = new QToolButton(w->toolbar_);
    actionsButton->setIcon(themedIcon(w, QStringLiteral("open-menu-symbolic"), QStyle::SP_FileDialogDetailedView));
    actionsButton->setText(MainWindow::tr("Actions"));
    actionsButton->setPopupMode(QToolButton::InstantPopup);
    actionsButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    actionsButton->setFocusPolicy(Qt::NoFocus);
    auto *actionsMenu = new QMenu(actionsButton);
    actionsMenu->setToolTipsVisible(true); // the reason why Open Saved Scan is disabled
    actionsButton->setMenu(actionsMenu);
    w->actionsMenuAction_ = w->toolbar_->addWidget(actionsButton);

    const auto configureScanAction = [w, actionsMenu](QAction *&action,
                                                      const QString &iconName,
                                                      QStyle::StandardPixmap fallback,
                                                      const QString &text,
                                                      const QKeySequence &shortcut,
                                                      auto slot) {
        action = actionsMenu->addAction(themedIcon(w, iconName, fallback), text);
        action->setShortcut(shortcut);
        action->setShortcutVisibleInContextMenu(true); // some desktops hide it in the menu of a button
        action->setAutoRepeat(false);
        w->addAction(action); // the shortcut must work while the toolbar has no space for the button
        QObject::connect(action, &QAction::triggered, w, slot);
    };
    configureScanAction(w->rescanAction_,
                        QStringLiteral("view-refresh-symbolic"),
                        QStyle::SP_BrowserReload,
                        MainWindow::tr("Rescan"),
                        QKeySequence(Qt::Key_F5),
                        &MainWindow::onRescan);
    configureScanAction(w->saveScanAction_,
                        QStringLiteral("document-save-symbolic"),
                        QStyle::SP_DialogSaveButton,
                        MainWindow::tr("Save Scan…"),
                        QKeySequence(Qt::CTRL | Qt::Key_S),
                        &MainWindow::onSaveScan);
    configureScanAction(w->openScanAction_,
                        QStringLiteral("document-open-symbolic"),
                        QStyle::SP_DialogOpenButton,
                        MainWindow::tr("Open Saved Scan…"),
                        {},
                        &MainWindow::onOpenSavedScan);

    auto configureEntryAction = [w](QAction *&action,
                                    const QString &iconName,
                                    QStyle::StandardPixmap fallback,
                                    const QString &text,
                                    const QKeySequence &shortcut,
                                    auto slot) {
        action = new QAction(themedIcon(w, iconName, fallback), text, w);
        action->setShortcut(shortcut);
        action->setShortcutContext(Qt::WidgetWithChildrenShortcut);
        action->setEnabled(false);
        w->addAction(action);
        QObject::connect(action, &QAction::triggered, w, slot);
    };

    configureEntryAction(w->openEntryAction_,
                         QStringLiteral("document-open-symbolic"),
                         QStyle::SP_DialogOpenButton,
                         MainWindow::tr("Open"),
                         QKeySequence(Qt::CTRL | Qt::Key_O),
                         &MainWindow::openCurrentEntry);
    configureEntryAction(w->showInFileManagerAction_,
                         QStringLiteral("system-file-manager-symbolic"),
                         QStyle::SP_DirOpenIcon,
                         MainWindow::tr("Show in File Manager"),
                         QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O),
                         &MainWindow::showCurrentSelectionInFileManager);
    configureEntryAction(w->openEntryTerminalAction_,
                         QStringLiteral("utilities-terminal-symbolic"),
                         QStyle::SP_ComputerIcon,
                         MainWindow::tr("Open Terminal"),
                         QKeySequence(Qt::CTRL | Qt::Key_T),
                         &MainWindow::openCurrentEntryTerminal);
    configureEntryAction(w->copyEntryAction_,
                         QStringLiteral("edit-copy-symbolic"),
                         QStyle::SP_FileIcon,
                         MainWindow::tr("Copy"),
                         QKeySequence(Qt::CTRL | Qt::Key_C),
                         &MainWindow::copyCurrentEntry);
    configureEntryAction(w->copyEntryPathAction_,
                         QStringLiteral("edit-copy-symbolic"),
                         QStyle::SP_FileIcon,
                         MainWindow::tr("Copy Path"),
                         QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_C),
                         &MainWindow::copyCurrentEntryPath);
    configureEntryAction(w->trashEntryAction_,
                         QStringLiteral("user-trash-symbolic"),
                         QStyle::SP_TrashIcon,
                         MainWindow::tr("Move to Trash"),
                         QKeySequence(Qt::Key_Delete),
                         &MainWindow::trashCurrentEntry);
    configureEntryAction(w->deleteEntryPermanentlyAction_,
                         QStringLiteral("edit-delete-symbolic"),
                         QStyle::SP_DialogDiscardButton,
                         MainWindow::tr("Delete Permanently"),
                         QKeySequence(Qt::CTRL | Qt::Key_Delete),
                         &MainWindow::deleteCurrentEntryPermanently);

    w->graphTypeButton_ = new QToolButton(w->toolbar_);
    w->graphTypeButton_->setIcon(themedIcon(w, QStringLiteral("find-location-symbolic"), QStyle::SP_FileDialogContentsView));
    w->graphTypeButton_->setText(MainWindow::tr("Graph Type"));
    w->graphTypeButton_->setPopupMode(QToolButton::InstantPopup);
    w->graphTypeButton_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    w->graphTypeButton_->setFocusPolicy(Qt::NoFocus);
}

void MainWindowBuilder::buildAnalysisWidgets(MainWindow *w) {
    w->dirListView_ = new DirListView(w);
    w->scanErrorBar_ = new ScanErrorBar(*w->fileListHub_, w->scanner_.problems(), w);
    w->flameGraphWidget_ = new FlameGraphWidget(w);
    w->headerTreeMapWidget_ = new HeaderTreeMapWidget(w);
    w->packedTreeMapWidget_ = new PackedTreeMapWidget(w);
    w->graphWidget_ = w->packedTreeMapWidget_;

    w->scanProgress_ = new ScanProgressWidget(w);

    w->graphTypeStack_ = new QStackedWidget(w);
    w->graphTypeStack_->addWidget(w->flameGraphWidget_);
    w->graphTypeStack_->addWidget(w->headerTreeMapWidget_);
    w->graphTypeStack_->addWidget(w->packedTreeMapWidget_);
    w->graphTypeStack_->setCurrentWidget(w->packedTreeMapWidget_);

    w->flameStack_ = new QStackedWidget(w);
    w->flameStack_->addWidget(w->scanProgress_);
    w->flameStack_->addWidget(w->graphTypeStack_);
    w->flameStack_->setCurrentIndex(1);
}

void MainWindowBuilder::buildScanPollTimer(MainWindow *w) {
    w->scanPollTimer_ = new QTimer(w);
    w->scanPollTimer_->setInterval(100);
    QObject::connect(w->scanPollTimer_, &QTimer::timeout, w, &MainWindow::onScanPollTick);
}

void MainWindowBuilder::buildCentralView(MainWindow *w) {
    auto *dirPane = new QWidget(w);
    auto *dirPaneLayout = new QVBoxLayout(dirPane);
    dirPaneLayout->setContentsMargins(0, 0, 0, 0);
    dirPaneLayout->setSpacing(0);
    dirPaneLayout->addWidget(w->dirListView_, 1);
    dirPaneLayout->addWidget(w->scanErrorBar_);

    auto *mainSplitter = new QSplitter(Qt::Vertical, w);
    mainSplitter->setOpaqueResize(false);
    mainSplitter->addWidget(dirPane);
    mainSplitter->addWidget(w->flameStack_);
    int totalHeight = w->height();
    mainSplitter->setSizes({totalHeight * 60 / 100, totalHeight * 40 / 100});

    auto *analysis = new QWidget(w);
    auto *layout = new QVBoxLayout(analysis);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(mainSplitter, 1);
    w->mountSpaceBar_ = new MountSpaceBar(analysis);
    layout->addWidget(w->mountSpaceBar_);
    w->savedScanBanner_ = new QLabel(analysis);
    w->savedScanBanner_->setTextFormat(Qt::PlainText);
    w->savedScanBanner_->setWordWrap(true);
    w->savedScanBanner_->setMargin(6);
    layout->addWidget(w->savedScanBanner_);

    w->welcomeWidget_ = new WelcomeWidget(w);
    w->viewStack_ = new QStackedWidget(w);
    w->viewStack_->addWidget(w->welcomeWidget_);
    w->viewStack_->addWidget(analysis);
    w->setCentralWidget(w->viewStack_);
}

MainWindowBuilder::GraphTypeActions MainWindowBuilder::buildGraphTypeMenu(MainWindow *w) {
    auto *graphTypeMenu = new QMenu(w->graphTypeButton_);
    auto *graphTypeGroup = new QActionGroup(graphTypeMenu);
    graphTypeGroup->setExclusive(true);

    GraphTypeActions actions;
    actions.flameGraph = graphTypeMenu->addAction(MainWindow::tr("Flame Graph"));
    actions.flameGraph->setCheckable(true);
    graphTypeGroup->addAction(actions.flameGraph);

    actions.treeMapHeaders = graphTypeMenu->addAction(MainWindow::tr("Tree Map - Directory Headers"));
    actions.treeMapHeaders->setCheckable(true);
    graphTypeGroup->addAction(actions.treeMapHeaders);

    actions.treeMapPacked = graphTypeMenu->addAction(MainWindow::tr("Tree Map no headers"));
    actions.treeMapPacked->setCheckable(true);
    graphTypeGroup->addAction(actions.treeMapPacked);

    w->graphTypeButton_->setMenu(graphTypeMenu);
    w->graphTypeAction_ = w->toolbar_->addWidget(w->graphTypeButton_);
    w->graphTypeAction_->setVisible(false);

    return actions;
}

void MainWindowBuilder::buildHelpMenu(MainWindow *w) {
    QIcon helpIcon = themedIcon(w, QStringLiteral("help-contents-symbolic"), QStyle::SP_DialogHelpButton);

    auto *helpButton = new QToolButton(w->toolbar_);
    helpButton->setIcon(helpIcon);
    helpButton->setToolTip(MainWindow::tr("Help"));
    helpButton->setPopupMode(QToolButton::InstantPopup);
    helpButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
    helpButton->setFocusPolicy(Qt::NoFocus);

    auto *helpMenu = new QMenu(helpButton);
    helpMenu->addAction(w->scanErrorBar_->action());
    const QAction *helpAction = helpMenu->addAction(MainWindow::tr("Help"));
    QObject::connect(helpAction, &QAction::triggered, w, &MainWindow::openHelpPage);

    const QAction *reportIssueAction = helpMenu->addAction(MainWindow::tr("Report an Issue"));
    QObject::connect(reportIssueAction, &QAction::triggered, w, &MainWindow::reportIssue);

    helpMenu->addSeparator();

    const QAction *aboutAction = helpMenu->addAction(MainWindow::tr("About"));
    QObject::connect(aboutAction, &QAction::triggered, w, &MainWindow::showAboutDialog);

    helpButton->setMenu(helpMenu);
    w->toolbar_->addWidget(helpButton);
}

void MainWindowBuilder::connectCoreSignals(MainWindow *w) {
    QObject::connect(w->dirListView_, &DirListView::directorySelected, w, &MainWindow::onDirSelected);
    QObject::connect(w->dirListView_, &DirListView::entrySelected, w, &MainWindow::onEntrySelected);
    QObject::connect(w->flameGraphWidget_, &GraphWidget::entrySelected, w, &MainWindow::onGraphEntrySelected);
    QObject::connect(w->headerTreeMapWidget_, &GraphWidget::entrySelected, w, &MainWindow::onGraphEntrySelected);
    QObject::connect(w->packedTreeMapWidget_, &GraphWidget::entrySelected, w, &MainWindow::onGraphEntrySelected);
    QObject::connect(w->dirListView_, &DirListView::directoryMenuCreated, w, &MainWindow::addDirectoryActions);
    QObject::connect(w->dirListView_, &DirListView::contextMenuRequested, w, &MainWindow::showDirListContextMenu);
    QObject::connect(w->flameGraphWidget_, &GraphWidget::contextMenuRequested, w, &MainWindow::showEntryContextMenu);
    QObject::connect(w->headerTreeMapWidget_, &GraphWidget::contextMenuRequested, w, &MainWindow::showEntryContextMenu);
    QObject::connect(w->packedTreeMapWidget_, &GraphWidget::contextMenuRequested, w, &MainWindow::showEntryContextMenu);
    QObject::connect(w->welcomeWidget_, &WelcomeWidget::scanRequested, w, &MainWindow::startScan);
    QObject::connect(w->welcomeWidget_, &WelcomeWidget::mountAndScanRequested, w, &MainWindow::mountAndScan);
    QObject::connect(w->welcomeWidget_, &WelcomeWidget::openDirectoryRequested, w, [w]() {
        QString dir = QFileDialog::getExistingDirectory(w, MainWindow::tr("Select Directory"), QDir::homePath());
        if (!dir.isEmpty()) w->startScan(dir);
    });
    QObject::connect(w->welcomeWidget_, &WelcomeWidget::openSavedScanRequested, w, &MainWindow::onOpenSavedScan);
    QObject::connect(w->scanProgress_, &ScanProgressWidget::stopRequested, w, &MainWindow::onStopScan);
}

void MainWindowBuilder::connectGraphTypeSignals(MainWindow *w, const GraphTypeActions &actions) {
    AppSettings settings;
    const GraphType initialType = loadGraphType(settings);

    auto connectGraphAction = [w, initialType](QAction *action, GraphWidget *widget, GraphType type) {
        const QString label = action->text();
        QObject::connect(action, &QAction::triggered, w, [w, widget, label, type]() {
            activateGraphWidget(w, widget, label);
            AppSettings currentSettings;
            saveGraphType(currentSettings, type);
        });
        if (type == initialType) {
            action->setChecked(true);
            activateGraphWidget(w, widget, label);
        }
    };

    connectGraphAction(actions.flameGraph, w->flameGraphWidget_, GraphType::FlameGraph);
    connectGraphAction(actions.treeMapHeaders, w->headerTreeMapWidget_, GraphType::HeaderTreeMap);
    connectGraphAction(actions.treeMapPacked, w->packedTreeMapWidget_, GraphType::PackedTreeMap);
}

void MainWindowBuilder::connectVisibilitySignals(MainWindow *w) {
    QObject::connect(w->viewStack_, &QStackedWidget::currentChanged, w, [w](int) {
        updateGraphControlsVisibility(w);
        w->updateActions();
    });
    QObject::connect(w->flameStack_, &QStackedWidget::currentChanged, w, [w](int) {
        updateGraphControlsVisibility(w);
        w->updateActions();
    });
}

void MainWindowBuilder::updateGraphControlsVisibility(MainWindow *w) {
    const bool graphVisible = w->isGraphPageVisible();
    w->graphTypeAction_->setVisible(graphVisible);
    const bool saved = w->scanInfo_.origin == ScanInfo::Origin::Saved;
    w->mountSpaceBar_->setVisible(graphVisible && !saved);
    w->savedScanBanner_->setVisible(graphVisible && saved);
}

void MainWindowBuilder::activateGraphWidget(MainWindow *w, GraphWidget *widget, const QString &label) {
    w->graphWidget_ = widget;
    w->graphTypeStack_->setCurrentWidget(widget);
    w->graphTypeButton_->setText(label);
    w->graphWidget_->setThemeColors(w->themeColors_);

    if (w->currentRoot_.valid())
        w->graphWidget_->setStores(&w->entryStore_, &w->nameStore_);
    else
        w->graphWidget_->setStores(nullptr, nullptr);

    const EntryRef focusDir = w->graphFocusDir_.valid() ? w->graphFocusDir_ : w->currentRoot_;
    w->graphWidget_->setDirectory(focusDir.valid() ? focusDir : kNoEntry);
    w->graphWidget_->setSelectedEntry(w->currentEntry_);
}

} // namespace ldirstat
