#pragma once

#include <QDialog>
#include <QString>

#include <cstdint>
#include <functional>

class QLabel;
class QProgressBar;
class QPushButton;

namespace ldirstat {

struct JobProgress {
    QString status;  // what the job does now
    QString details; // counters below the bar, hidden if empty
    uint64_t done = 0;
    uint64_t total = 0;                        // 0 if unknown, for an indeterminate bar
    QString barFormat = QStringLiteral("%p%"); // as in QProgressBar::setFormat(), with exact counts
    bool canStop = true;                       // false for good once the job can only finish
};

// Application-modal progress of a background job. It appears only if the job takes longer than 300 ms.
// Stop, Escape and the title-bar close button all request cancellation. Only the owner dismisses the dialog, by
// deleting it when the job has ended.
class JobProgressDialog final : public QDialog {
public:
    // Calls `poll` now and then every 100 ms, and `stop` at most once, on the GUI thread.
    // If `poll` reports !canStop right after `stop`, the request came too late and the job finishes.
    JobProgressDialog(QWidget *parent, const QString &title, std::function<JobProgress()> poll, std::function<void()> stop);

    void reject() override;

private:
    void refresh();
    void requestStop();

    std::function<JobProgress()> poll_;
    std::function<void()> stop_;
    QLabel *statusLabel_;
    QProgressBar *bar_;
    QLabel *detailsLabel_;
    QPushButton *stopButton_;
    bool stopping_ = false;
};

} // namespace ldirstat
