#pragma once

#include <QDialog>

#include "direntry.h"
#include "direntrystore.h"
#include "filelist/filequery.h"
#include "namestore.h"
#include "themecolors.h"

class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace ldirstat {

class FileCategoryStatsDialog : public QDialog {
    Q_OBJECT

public:
    explicit FileCategoryStatsDialog(const DirEntryStore &store,
                                     const NameStore &names,
                                     EntryRef dirRef,
                                     const ThemeColors &themeColors,
                                     QWidget *parent = nullptr);

    // The category or file type chosen with Find Files, or TypeFilter::none() when closed.
    TypeFilter selectedTypeFilter() const { return selectedFilter_; }

private:
    QTreeWidgetItem *selectedRow() const;
    void updateFindFilesButton();
    void launchItem(const QTreeWidgetItem *item);
    void showContextMenu(QPoint pos);

    QTreeWidget *tree_ = nullptr;
    QPushButton *findFilesButton_ = nullptr;
    TypeFilter selectedFilter_ = TypeFilter::none();
};

} // namespace ldirstat
