#pragma once

#include <QWidget>

#include "filecategorizer.h"
#include "filelist/filequery.h"

class QLineEdit;
class QTreeWidget;
class QTreeWidgetItem;

namespace ldirstat {

struct ThemeColors;

// Contents of the File List's Type menu: a search field over the categories and file types of the regular
// files under the window's root, with their file counts and sizes (the File Category Statistics numbers).
// Click or Enter on a row emits picked(); the menu closes then. The tree starts empty, see setCounts().
class FileTypePicker : public QWidget {
    Q_OBJECT

public:
    explicit FileTypePicker(QWidget *parent);

    void invalidateCounts() { hasCounts_ = false; }
    bool hasCounts() const { return hasCounts_; }
    // Fills the tree once: categories and types with files, largest first, after an "Any type" row.
    void setCounts(const FileCategoryCounter::Items &items,
                   const FileCategoryCounter::TypeItems &typeItems,
                   const ThemeColors &colors);
    // Clears the search and selects the row of `current`. Call before the menu shows.
    void reset(TypeFilter current);

signals:
    void picked(TypeFilter filter);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    // Accepted, so a click on the margins does not trigger the menu's widget action and close the menu.
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;

private:
    void applySearch(const QString &text);
    void selectCurrent();
    void pick(QTreeWidgetItem *item);

    QLineEdit *search_ = nullptr;
    QTreeWidget *tree_ = nullptr;
    QTreeWidgetItem *anyItem_ = nullptr;
    TypeFilter current_;
    bool hasCounts_ = false;
};

} // namespace ldirstat
