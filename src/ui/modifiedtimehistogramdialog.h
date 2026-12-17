#pragma once

#include <QDialog>
#include <QString>

#include <cstdint>
#include <optional>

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
                                         QWidget *parent = nullptr);

    // The exact inclusive minute range chosen with a row's Find Files button, or nullopt when closed.
    std::optional<ModifiedTimeRange> selectedModifiedRange() const { return selectedModifiedRange_; }

private:
    void acceptBinRange(ModifiedTimeRange range);

    std::optional<ModifiedTimeRange> selectedModifiedRange_;
};

} // namespace ldirstat
