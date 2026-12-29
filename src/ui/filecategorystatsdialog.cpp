#include "filecategorystatsdialog.h"

#include "entrytooltip.h"

#include <QAbstractItemView>
#include <QAction>
#include <QDialogButtonBox>
#include <QDir>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>

#include <algorithm>

namespace ldirstat {

namespace {

constexpr int kLabelColumn = 1;
constexpr int kFilterRole = Qt::UserRole;

QString formatCategorySize(uint64_t bytes) {
    auto formatUnit = [](double value, const char *suffix) {
        if (value < 10.0) {
            return QString::number(value, 'f', 1) + " " + suffix;
        }

        return QString::number(static_cast<uint64_t>(value)) + " " + suffix;
    };

    if (bytes < 1024) return QString::number(bytes) + " B";

    const double kb = bytes / 1024.0;
    if (kb < 1024.0) return formatUnit(kb, "KB");

    const double mb = bytes / (1024.0 * 1024.0);
    if (mb < 1024.0) return formatUnit(mb, "MB");

    const double gb = bytes / (1024.0 * 1024.0 * 1024.0);
    return formatUnit(gb, "GB");
}

QWidget *createColorSwatchWidget(const QColor &color, QWidget *parent) {
    auto *container = new QWidget(parent);
    container->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto *layout = new QHBoxLayout(container);
    layout->setContentsMargins(7, 4, 7, 4);
    layout->setSpacing(0);

    auto *swatch = new QFrame(container);
    swatch->setFixedSize(18, 11);
    swatch->setStyleSheet(
        QStringLiteral("background-color: %1; border: 1px solid palette(mid); border-radius: 2px;").arg(color.name()));
    layout->addWidget(swatch, 0, Qt::AlignCenter);

    return container;
}

TypeFilter filterOf(const QTreeWidgetItem *item) {
    return item ? item->data(kLabelColumn, kFilterRole).value<TypeFilter>() : TypeFilter::none();
}

void populateStatsRow(QTreeWidgetItem *item, const QString &label, uint64_t count, uint64_t totalSize, TypeFilter filter) {
    item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
    item->setToolTip(0, label);
    item->setToolTip(kLabelColumn, label);
    item->setText(kLabelColumn, label);
    // A row without files has nothing to find.
    item->setData(kLabelColumn, kFilterRole, QVariant::fromValue(count > 0 ? filter : TypeFilter::none()));
    item->setText(2, QString::number(count));
    item->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
    item->setText(3, formatCategorySize(totalSize));
    item->setTextAlignment(3, Qt::AlignRight | Qt::AlignVCenter);
}

} // namespace

FileCategoryStatsDialog::FileCategoryStatsDialog(const DirEntryStore &store,
                                                 const NameStore &names,
                                                 EntryRef dirRef,
                                                 const ThemeColors &themeColors,
                                                 QWidget *parent)
    : QDialog(parent, Qt::Window) {
    FileCategoryCounter counter(store);
    counter.countTree(dirRef);

    std::vector<FileCategoryCounter::Item> items(counter.items().begin(), counter.items().end());
    std::sort(items.begin(), items.end(), [](const FileCategoryCounter::Item &lhs, const FileCategoryCounter::Item &rhs) {
        if (lhs.totalSize != rhs.totalSize) return lhs.totalSize > rhs.totalSize;

        return QString::fromUtf8(FileCategorizer::displayCategoryName(lhs.category))
               < QString::fromUtf8(FileCategorizer::displayCategoryName(rhs.category));
    });

    const QString directoryPath = QDir::toNativeSeparators(entryFullPath(store, names, dirRef));

    setWindowTitle(tr("File Category Statistics - %1").arg(directoryPath));

    auto *layout = new QVBoxLayout(this);

    auto *pathLabel = new QLabel(directoryPath, this);
    pathLabel->setTextFormat(Qt::PlainText);
    pathLabel->setWordWrap(true);
    pathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(pathLabel);
    if (store[dirRef].hasIncompleteTotal()) layout->addWidget(new QLabel(coverageWarning(), this));

    auto *summaryLabel = new QLabel(tr("Breakdown for the current directory and all subdirectories."), this);
    summaryLabel->setWordWrap(true);
    layout->addWidget(summaryLabel);

    tree_ = new QTreeWidget(this);
    tree_->setColumnCount(4);
    tree_->setHeaderLabels({tr("Color"), tr("Category / File Type"), tr("Files"), tr("Total Size")});
    tree_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tree_->setSelectionMode(QAbstractItemView::SingleSelection);
    tree_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tree_->setAllColumnsShowFocus(true);
    tree_->setAlternatingRowColors(true);
    tree_->setUniformRowHeights(true);
    tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    tree_->header()->setStretchLastSection(false);
    tree_->header()->setSectionResizeMode(0, QHeaderView::Fixed);
    tree_->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    tree_->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    tree_->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    tree_->setColumnWidth(0, 36);

    QTreeWidgetItem *firstPopulated = nullptr;
    const auto &typeItems = counter.typeItems();
    for (const FileCategoryCounter::Item &item : items) {
        const QString categoryLabel = QString::fromUtf8(FileCategorizer::displayCategoryName(item.category));
        const QColor categoryColor = themeColors.colorForFileCategory(item.category);

        auto *categoryItem = new QTreeWidgetItem(tree_);
        populateStatsRow(categoryItem, categoryLabel, item.count, item.totalSize, TypeFilter::byCategory(item.category));
        tree_->setItemWidget(categoryItem, 0, createColorSwatchWidget(categoryColor, tree_));
        if (!firstPopulated && item.count > 0) firstPopulated = categoryItem;

        std::vector<FileCategoryCounter::TypeItem> childItems;
        childItems.reserve(typeItems.size());
        for (const FileCategoryCounter::TypeItem &typeItem : typeItems) {
            if (typeItem.count == 0) continue;
            if (FileCategorizer::categoryForType(typeItem.type) != item.category) continue;
            childItems.push_back(typeItem);
        }

        std::sort(childItems.begin(),
                  childItems.end(),
                  [](const FileCategoryCounter::TypeItem &lhs, const FileCategoryCounter::TypeItem &rhs) {
            if (lhs.totalSize != rhs.totalSize) return lhs.totalSize > rhs.totalSize;

            return formatFileTypeLabel(lhs.type) < formatFileTypeLabel(rhs.type);
        });

        for (const FileCategoryCounter::TypeItem &typeItem : childItems) {
            auto *typeRow = new QTreeWidgetItem(categoryItem);
            populateStatsRow(typeRow,
                             formatFileTypeLabel(typeItem.type),
                             typeItem.count,
                             typeItem.totalSize,
                             TypeFilter::byType(typeItem.type));
        }
    }

    tree_->collapseAll();
    if (firstPopulated) tree_->setCurrentItem(firstPopulated);
    layout->addWidget(tree_);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    findFilesButton_ = buttons->addButton(tr("Find Files"), QDialogButtonBox::AcceptRole);
    findFilesButton_->setDefault(true);
    connect(findFilesButton_, &QPushButton::clicked, this, [this]() { launchItem(selectedRow()); });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    connect(tree_, &QTreeWidget::itemSelectionChanged, this, &FileCategoryStatsDialog::updateFindFilesButton);
    connect(tree_, &QWidget::customContextMenuRequested, this, &FileCategoryStatsDialog::showContextMenu);
    updateFindFilesButton();
    tree_->setFocus();

    resize(560, 440);
}

QTreeWidgetItem *FileCategoryStatsDialog::selectedRow() const {
    const QList<QTreeWidgetItem *> selected = tree_->selectedItems();
    return selected.isEmpty() ? nullptr : selected.front();
}

void FileCategoryStatsDialog::updateFindFilesButton() {
    const QTreeWidgetItem *row = selectedRow();
    const bool actionable = filterOf(row).active();
    findFilesButton_->setEnabled(actionable);
    if (actionable) {
        findFilesButton_->setToolTip(tr("Open Find Files filtered to the selected category or file type"));
    } else if (row) {
        findFilesButton_->setToolTip(tr("No files in the selected category"));
    } else {
        findFilesButton_->setToolTip(tr("Select a category or file type with files"));
    }
}

void FileCategoryStatsDialog::launchItem(const QTreeWidgetItem *item) {
    const TypeFilter filter = filterOf(item);
    if (!filter.active()) return;
    emit findFilesRequested(filter);
}

void FileCategoryStatsDialog::showContextMenu(QPoint pos) {
    QTreeWidgetItem *item = tree_->itemAt(pos);
    if (!item) return;
    tree_->setCurrentItem(item);

    QMenu menu(this);
    QAction *findAction = menu.addAction(tr("Find Files…"));
    findAction->setEnabled(filterOf(item).active());
    if (menu.exec(tree_->viewport()->mapToGlobal(pos)) == findAction) launchItem(item);
}

} // namespace ldirstat
