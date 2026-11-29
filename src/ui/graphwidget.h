#pragma once

#include <QPainter>
#include <QRect>
#include <QWidget>

#include "direntry.h"
#include "direntrystore.h"
#include "namestore.h"
#include "themecolors.h"

namespace ldirstat {

class GraphWidget : public QWidget {
    Q_OBJECT

public:
    explicit GraphWidget(QWidget *parent = nullptr)
        : QWidget(parent) {}
    ~GraphWidget() override = default;

    virtual void setStores(const DirEntryStore *store, const NameStore *names) = 0;
    virtual void setDirectory(EntryRef dir) = 0;
    virtual void setSelectedEntry(EntryRef ref) = 0;
    virtual void setThemeColors(const ThemeColors &colors) = 0;

protected:
    // Graphs lay out allocated bytes. When the focused entry has apparent bytes but nothing
    // drawable (inline-data files, filesystems that report no blocks), say so instead of
    // drawing an empty graph.
    void paintNoAllocatedData(QPainter &painter, const QRect &area, const DirEntry &focus) const;

signals:
    void entrySelected(ldirstat::EntryRef ref);
    void contextMenuRequested(ldirstat::EntryRef ref, QPoint globalPos);
};

} // namespace ldirstat
