#include "modifiedrangedialog.h"

#include "filelistfilters.h"

#include <QCheckBox>
#include <QDate>
#include <QDateTimeEdit>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QPushButton>
#include <QTime>
#include <QVBoxLayout>

namespace ldirstat {

namespace {

QDateTimeEdit *makeEdit(QWidget *parent) {
    auto *edit = new QDateTimeEdit(parent);
    edit->setDisplayFormat(QStringLiteral("yyyy-MM-dd HH:mm"));
    edit->setCalendarPopup(true);
    edit->setMinimumDateTime(QDateTime(QDate(1970, 1, 1), QTime(0, 0)));
    return edit;
}

} // namespace

ModifiedRangeDialog::ModifiedRangeDialog(const std::optional<ModifiedTimeRange> &current, bool hasCreationTimes, QWidget *parent)
    : QDialog(parent) {
    setWindowTitle(tr("Modified Time Range"));

    auto *layout = new QVBoxLayout(this);
    auto *grid = new QGridLayout;
    fromCheck_ = new QCheckBox(tr("&From"), this);
    fromEdit_ = makeEdit(this);
    throughCheck_ = new QCheckBox(tr("&Through"), this);
    throughEdit_ = makeEdit(this);
    grid->addWidget(fromCheck_, 0, 0);
    grid->addWidget(fromEdit_, 0, 1);
    grid->addWidget(throughCheck_, 1, 0);
    grid->addWidget(throughEdit_, 1, 1);
    grid->setColumnStretch(1, 1);
    layout->addLayout(grid);

    const QString rule = hasCreationTimes ? tr("Modified is the later of the modification and creation time.")
                                          : tr("Modified is the modification time, as saved in the file.");
    auto *note = new QLabel(tr("Both minutes are included. An unchecked end is open.") + '\n' + rule, this);
    layout->addWidget(note);

    errorLabel_ = new QLabel(this);
    errorLabel_->setVisible(false);
    layout->addWidget(errorLabel_);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    okButton_ = buttons->button(QDialogButtonBox::Ok);
    layout->addWidget(buttons);

    // Without a current range: the last 30 days, as whole days.
    const QDate today = QDate::currentDate();
    const bool hasStart = !current || current->minMinutes != kOpenStartMinutes;
    const bool hasEnd = !current || current->maxMinutes != kOpenEndMinutes;
    fromEdit_->setDateTime(current && hasStart ? localTimeOfMinutes(current->minMinutes)
                                               : QDateTime(today.addDays(-30), QTime(0, 0)));
    throughEdit_->setDateTime(current && hasEnd ? localTimeOfMinutes(current->maxMinutes) : QDateTime(today, QTime(23, 59)));
    fromCheck_->setChecked(hasStart);
    throughCheck_->setChecked(hasEnd);
    fromEdit_->setEnabled(hasStart);
    throughEdit_->setEnabled(hasEnd);

    connect(fromCheck_, &QCheckBox::toggled, fromEdit_, &QWidget::setEnabled);
    connect(throughCheck_, &QCheckBox::toggled, throughEdit_, &QWidget::setEnabled);
    connect(fromCheck_, &QCheckBox::toggled, this, &ModifiedRangeDialog::validate);
    connect(throughCheck_, &QCheckBox::toggled, this, &ModifiedRangeDialog::validate);
    connect(fromEdit_, &QDateTimeEdit::dateTimeChanged, this, &ModifiedRangeDialog::validate);
    connect(throughEdit_, &QDateTimeEdit::dateTimeChanged, this, &ModifiedRangeDialog::validate);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    validate();
    (hasStart ? fromEdit_ : throughEdit_)->setFocus();
}

ModifiedTimeRange ModifiedRangeDialog::range() const {
    return {fromCheck_->isChecked() ? epochMinutes(fromEdit_->dateTime()) : kOpenStartMinutes,
            throughCheck_->isChecked() ? epochMinutes(throughEdit_->dateTime()) : kOpenEndMinutes};
}

void ModifiedRangeDialog::validate() {
    QString error;
    if (!fromCheck_->isChecked() && !throughCheck_->isChecked())
        error = tr("Check From, Through or both.");
    else if (range().minMinutes > range().maxMinutes)
        error = tr("From is after Through.");
    errorLabel_->setText(error);
    errorLabel_->setVisible(!error.isEmpty());
    okButton_->setEnabled(error.isEmpty());
}

} // namespace ldirstat
