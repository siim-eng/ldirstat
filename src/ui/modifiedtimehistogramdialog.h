#pragma once

#include <QDialog>
#include <QString>

#include <cstdint>

#include "direntry.h"
#include "direntrystore.h"
#include "filelist/filequery.h"
#include "namestore.h"
#include "themecolors.h"

namespace ldirstat {

// Formats the per-bin duration for a 24-bin histogram spanning `spanMinutes` using days, hours, and minutes.
QString formatHistogramBucketDuration(uint64_t spanMinutes);

class ModifiedTimeHistogramDialog : public QDialog {
    Q_OBJECT

public:
    explicit ModifiedTimeHistogramDialog(const DirEntryStore &store,
                                         const NameStore &names,
                                         EntryRef dirRef,
                                         const ThemeColors &themeColors,
                                         bool hasCreationTimes = true, // ScanInfo::hasCreationTimes()
                                         QWidget *parent = nullptr);

signals:
    void findFilesRequested(ModifiedTimeRange range);
};

} // namespace ldirstat
