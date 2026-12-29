#pragma once

#include <QDialog>

#include <optional>

#include "filelist/filequery.h"

class QCheckBox;
class QDateTimeEdit;
class QLabel;
class QPushButton;

namespace ldirstat {

// "Custom range…" of the File List's Modified filter: From and Through in local time, both minutes included.
// Either end can be left open by unchecking it, but not both.
class ModifiedRangeDialog : public QDialog {
    Q_OBJECT

public:
    // Starts from `current`, or from the last 30 days without one. `hasCreationTimes` is ScanInfo::hasCreationTimes().
    ModifiedRangeDialog(const std::optional<ModifiedTimeRange> &current, bool hasCreationTimes, QWidget *parent);

    // The accepted range; an unchecked end is open (kOpenStartMinutes / kOpenEndMinutes).
    ModifiedTimeRange range() const;

private:
    void validate();

    QCheckBox *fromCheck_ = nullptr;
    QDateTimeEdit *fromEdit_ = nullptr;
    QCheckBox *throughCheck_ = nullptr;
    QDateTimeEdit *throughEdit_ = nullptr;
    QLabel *errorLabel_ = nullptr;
    QPushButton *okButton_ = nullptr;
};

} // namespace ldirstat
