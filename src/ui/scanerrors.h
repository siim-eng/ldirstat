#pragma once

#include "direntry.h"
#include <QPointer>
#include <QWidget>

class QAction;
class QLabel;
class QDialog;

namespace ldirstat {

class DirEntryStore;
class FileListHub;
struct ScanProblems;

QString errnoMessage(int err);
QString scanProblemLabel(const DirEntry &entry);
QString scanReason(const DirEntry &entry);
QString scanSummary(const DirEntryStore &store, const ScanProblems &problems);
QString coverageWarning();
QString percentageCoverageNote();

class ScanErrorBar : public QWidget {
public:
    ScanErrorBar(FileListHub &hub, const ScanProblems &problems, QWidget *parent);

    QAction *action() const { return action_; }
    void reset();
    void refresh(bool reveal = true);

private:
    void showDetails();

    FileListHub &hub_;
    const ScanProblems &problems_;
    QAction *action_;
    QLabel *summary_;
    QPointer<QDialog> dialog_;
};

} // namespace ldirstat
