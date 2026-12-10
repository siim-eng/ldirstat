#include "filetypepicker.h"

#include "entrytooltip.h"
#include "filelistfilters.h"
#include "themecolors.h"

#include <QAbstractItemView>
#include <QCoreApplication>
#include <QFontMetrics>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLineEdit>
#include <QLocale>
#include <QMouseEvent>
#include <QSignalBlocker>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <vector>

namespace ldirstat {

namespace {

constexpr int kKindRole = Qt::UserRole;
constexpr int kValueRole = Qt::UserRole + 1;

enum Column : uint8_t {
    LabelColumn,
    FilesColumn,
    SizeColumn,
    ColumnCount,
};

TypeFilter filterOf(const QTreeWidgetItem *item) {
    const auto kind = static_cast<TypeFilter::Kind>(item->data(LabelColumn, kKindRole).toInt());
    const auto value = static_cast<uint16_t>(item->data(LabelColumn, kValueRole).toUInt());
    switch (kind) {
    case TypeFilter::Kind::Category: return TypeFilter::byCategory(static_cast<FileCategory>(value));
    case TypeFilter::Kind::FileType: return TypeFilter::byType(static_cast<FileType>(value));
    case TypeFilter::Kind::None: break;
    }
    return TypeFilter::none();
}

QTreeWidgetItem *makeRow(const QString &label, TypeFilter filter) {
    auto *item = new QTreeWidgetItem;
    item->setText(LabelColumn, label);
    item->setData(LabelColumn, kKindRole, static_cast<int>(filter.kind));
    const auto value = filter.kind == TypeFilter::Kind::FileType ? static_cast<uint16_t>(filter.fileType)
                                                                 : static_cast<uint16_t>(filter.category);
    item->setData(LabelColumn, kValueRole, value);
    return item;
}

void setTotals(QTreeWidgetItem *item, uint64_t count, uint64_t bytes) {
    item->setText(FilesColumn, QLocale().toString(static_cast<qulonglong>(count)));
    item->setText(SizeColumn, formatSizePrecise(bytes));
    item->setTextAlignment(FilesColumn, Qt::AlignRight | Qt::AlignVCenter);
    item->setTextAlignment(SizeColumn, Qt::AlignRight | Qt::AlignVCenter);
}

// Largest first, then by label: the order of the File Category Statistics dialog.
template<typename Item, typename LabelFn> void sortBySize(std::vector<Item> &items, LabelFn label) {
    std::sort(items.begin(), items.end(), [&label](const Item &lhs, const Item &rhs) {
        if (lhs.totalSize != rhs.totalSize) return lhs.totalSize > rhs.totalSize;
        return label(lhs) < label(rhs);
    });
}

QString categoryLabel(FileCategory category) {
    return QString::fromUtf8(FileCategorizer::displayCategoryName(category));
}

} // namespace

FileTypePicker::FileTypePicker(QWidget *parent)
    : QWidget(parent) {
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(6, 6, 6, 6);

    search_ = new QLineEdit(this);
    search_->setClearButtonEnabled(true);
    search_->setPlaceholderText(tr("Find a category or file type"));
    layout->addWidget(search_);

    tree_ = new QTreeWidget(this);
    tree_->setColumnCount(ColumnCount);
    tree_->setHeaderLabels({tr("Category / File Type"), tr("Files"), tr("Size")});
    tree_->headerItem()->setTextAlignment(FilesColumn, Qt::AlignRight | Qt::AlignVCenter);
    tree_->headerItem()->setTextAlignment(SizeColumn, Qt::AlignRight | Qt::AlignVCenter);
    tree_->setSelectionMode(QAbstractItemView::SingleSelection);
    tree_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tree_->setAllColumnsShowFocus(true);
    tree_->setUniformRowHeights(true);
    tree_->setExpandsOnDoubleClick(false);
    QHeaderView *header = tree_->header();
    header->setSectionsClickable(false);
    header->setStretchLastSection(false);
    header->setSectionResizeMode(LabelColumn, QHeaderView::Stretch);
    header->setSectionResizeMode(FilesColumn, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(SizeColumn, QHeaderView::ResizeToContents);
    layout->addWidget(tree_, 1);

    // The menu sizes itself to this; about 60 characters by 24 rows.
    const QFontMetrics metrics = fontMetrics();
    setMinimumSize(metrics.averageCharWidth() * 60, metrics.height() * 24);
    setFocusProxy(search_);

    search_->installEventFilter(this);
    tree_->installEventFilter(this);
    connect(search_, &QLineEdit::textChanged, this, &FileTypePicker::applySearch);
    // A click on a branch arrow only expands or collapses, without itemClicked.
    connect(tree_, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem *item) { pick(item); });
}

void FileTypePicker::setCounts(const FileCategoryCounter::Items &items,
                               const FileCategoryCounter::TypeItems &typeItems,
                               const ThemeColors &colors) {
    tree_->clear();

    anyItem_ = makeRow(tr("Any type"), TypeFilter::none());
    anyItem_->setToolTip(LabelColumn, tr("No type filter: every file, links and special files included"));
    tree_->addTopLevelItem(anyItem_);

    std::vector<FileCategoryCounter::Item> categories;
    for (const FileCategoryCounter::Item &item : items) {
        if (item.count > 0) categories.push_back(item);
    }
    sortBySize(categories, [](const FileCategoryCounter::Item &item) { return categoryLabel(item.category); });

    std::array<std::vector<FileCategoryCounter::TypeItem>, FileCategorizer::kCategoryCount> typesByCategory;
    for (const FileCategoryCounter::TypeItem &item : typeItems) {
        if (item.count > 0)
            typesByCategory[FileCategorizer::categoryIndex(FileCategorizer::categoryForType(item.type))].push_back(item);
    }

    const QColor border = palette().color(QPalette::Mid);
    for (const FileCategoryCounter::Item &category : categories) {
        const QString label = categoryLabel(category.category);
        QTreeWidgetItem *row = makeRow(label, TypeFilter::byCategory(category.category));
        setTotals(row, category.count, category.totalSize);
        row->setIcon(LabelColumn, colorSwatchIcon(colors.colorForFileCategory(category.category), border, devicePixelRatioF()));
        row->setToolTip(LabelColumn, tr("Every file type of the %1 category").arg(label));
        tree_->addTopLevelItem(row);

        std::vector<FileCategoryCounter::TypeItem> &types = typesByCategory[FileCategorizer::categoryIndex(category.category)];
        sortBySize(types, [](const FileCategoryCounter::TypeItem &item) { return formatFileTypeLabel(item.type); });
        for (const FileCategoryCounter::TypeItem &type : types) {
            const QString typeLabel = formatFileTypeLabel(type.type);
            QTreeWidgetItem *child = makeRow(typeLabel, TypeFilter::byType(type.type));
            setTotals(child, type.count, type.totalSize);
            child->setToolTip(LabelColumn, typeLabel);
            row->addChild(child);
        }
    }
    hasCounts_ = true;
}

void FileTypePicker::reset(TypeFilter current) {
    current_ = current;
    {
        const QSignalBlocker blocker(search_);
        search_->clear();
    }
    applySearch({});
    // After the menu shows: the popup hands focus to its focus widget only once it is open.
    QTimer::singleShot(0, search_, [this]() { search_->setFocus(Qt::PopupFocusReason); });
}

void FileTypePicker::applySearch(const QString &text) {
    const QString needle = text.trimmed();
    const bool searching = !needle.isEmpty();
    const auto matches = [&needle](const QTreeWidgetItem *item) {
        return item->text(LabelColumn).contains(needle, Qt::CaseInsensitive);
    };

    QTreeWidgetItem *firstMatch = nullptr;
    for (int i = 0; i < tree_->topLevelItemCount(); ++i) {
        QTreeWidgetItem *category = tree_->topLevelItem(i);
        if (category == anyItem_) {
            category->setHidden(searching);
            continue;
        }
        const bool categoryMatches = !searching || matches(category);
        QTreeWidgetItem *firstTypeMatch = nullptr;
        for (int j = 0; j < category->childCount(); ++j) {
            QTreeWidgetItem *type = category->child(j);
            const bool typeMatches = searching && matches(type);
            // A matching category keeps all its types, collapsed unless one of them matches too.
            type->setHidden(searching && !typeMatches && !categoryMatches);
            if (typeMatches && !firstTypeMatch) firstTypeMatch = type;
        }
        category->setHidden(!categoryMatches && !firstTypeMatch);
        category->setExpanded(firstTypeMatch != nullptr);
        if (searching && !firstMatch) firstMatch = categoryMatches ? category : firstTypeMatch;
    }

    if (!searching) {
        selectCurrent();
        return;
    }
    // Enter picks the first match; nothing when nothing matches.
    tree_->setCurrentItem(firstMatch);
    if (firstMatch) tree_->scrollToItem(firstMatch);
}

void FileTypePicker::selectCurrent() {
    QTreeWidgetItem *found = anyItem_;
    for (QTreeWidgetItemIterator it(tree_); *it; ++it) {
        if (filterOf(*it) == current_) {
            found = *it;
            break;
        }
    }
    if (!found) return;
    if (found->parent()) found->parent()->setExpanded(true);
    tree_->setCurrentItem(found);
    tree_->scrollToItem(found);
}

void FileTypePicker::pick(QTreeWidgetItem *item) {
    if (!item || item->isHidden()) return;
    emit picked(filterOf(item));
}

bool FileTypePicker::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() != QEvent::KeyPress) return QWidget::eventFilter(watched, event);

    auto *keyEvent = static_cast<QKeyEvent *>(event);
    const int key = keyEvent->key();
    if (key == Qt::Key_Return || key == Qt::Key_Enter) {
        pick(tree_->currentItem());
        return true;
    }
    // QMenu turns Tab into its own action navigation: move between the two widgets here.
    if (key == Qt::Key_Tab || key == Qt::Key_Backtab) {
        if (watched == search_)
            tree_->setFocus(Qt::TabFocusReason);
        else
            search_->setFocus(Qt::BacktabFocusReason);
        return true;
    }
    if (watched == search_) {
        // Arrows and paging in the search field move through the tree.
        if (key == Qt::Key_Up || key == Qt::Key_Down || key == Qt::Key_PageUp || key == Qt::Key_PageDown) {
            QCoreApplication::sendEvent(tree_, event);
            return true;
        }
    } else if (watched == tree_) {
        // Typing in the tree continues the search.
        const QString text = keyEvent->text();
        const bool typed = !text.isEmpty() && text.front().isPrint()
                           && (keyEvent->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) == 0;
        if (typed) {
            search_->setFocus(Qt::OtherFocusReason);
            QCoreApplication::sendEvent(search_, event);
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void FileTypePicker::mousePressEvent(QMouseEvent *event) {
    event->accept();
}

void FileTypePicker::mouseReleaseEvent(QMouseEvent *event) {
    event->accept();
}

} // namespace ldirstat
