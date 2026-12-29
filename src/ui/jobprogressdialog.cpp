#include "jobprogressdialog.h"

#include <QLabel>
#include <QLocale>
#include <QProgressBar>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <limits>
#include <utility>

namespace ldirstat {

JobProgressDialog::JobProgressDialog(QWidget *parent,
                                     const QString &title,
                                     std::function<JobProgress()> poll,
                                     std::function<void()> stop)
    : QDialog(parent),
      poll_(std::move(poll)),
      stop_(std::move(stop)),
      statusLabel_(new QLabel(this)),
      bar_(new QProgressBar(this)),
      detailsLabel_(new QLabel(this)),
      stopButton_(new QPushButton(tr("Stop"), this)) {
    setWindowTitle(title);
    setWindowModality(Qt::ApplicationModal);
    statusLabel_->setTextFormat(Qt::PlainText);
    detailsLabel_->setTextFormat(Qt::PlainText);

    auto *layout = new QVBoxLayout(this);
    layout->addWidget(statusLabel_);
    layout->addWidget(bar_);
    layout->addWidget(detailsLabel_);
    layout->addWidget(stopButton_, 0, Qt::AlignRight);
    connect(stopButton_, &QPushButton::clicked, this, &JobProgressDialog::requestStop);

    refresh();
    auto *timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &JobProgressDialog::refresh);
    timer->start(100);
    QTimer::singleShot(300, this, &QWidget::show);
}

void JobProgressDialog::reject() {
    stopButton_->click();
}

void JobProgressDialog::refresh() {
    const JobProgress progress = poll_();
    uint64_t total = progress.total;
    uint64_t done = std::min(progress.done, total);
    const bool complete = done == total;
    // The bar takes int values, but a file can have more bytes. Insert the exact counts before scaling them.
    QLocale locale = bar_->locale();
    locale.setNumberOptions(locale.numberOptions() | QLocale::OmitGroupSeparator); // as QProgressBar does
    QString format = progress.barFormat;
    format.replace(QStringLiteral("%v"), locale.toString(static_cast<qulonglong>(done)));
    format.replace(QStringLiteral("%m"), locale.toString(static_cast<qulonglong>(total)));
    while (total > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
        total /= 2;
        done /= 2;
    }
    if (!complete) done = std::min(done, total - 1); // both can round to the same value
    bar_->setRange(0, static_cast<int>(total));
    bar_->setValue(static_cast<int>(done));
    bar_->setFormat(format);
    detailsLabel_->setText(progress.details);
    detailsLabel_->setVisible(!progress.details.isEmpty());
    if (!progress.canStop) stopButton_->setEnabled(false);
    if (!stopping_) statusLabel_->setText(progress.status);
}

void JobProgressDialog::requestStop() {
    stopButton_->setEnabled(false);
    stop_();
    stopping_ = poll_().canStop;
    if (stopping_)
        statusLabel_->setText(tr("Stopping…"));
    else
        refresh();
}

} // namespace ldirstat
