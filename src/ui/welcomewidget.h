#pragma once

#include <QWidget>

class QGridLayout;
class QLabel;
class QPushButton;

namespace ldirstat {

class FileSystems;

class WelcomeWidget : public QWidget {
    Q_OBJECT

public:
    explicit WelcomeWidget(QWidget *parent = nullptr);

    void populate(const FileSystems &fileSystems);
    // Rereads the Recent Directories list from the app settings; the section is hidden while it is empty.
    void refreshRecentDirectories();
    void setBusy(bool busy, const QString &status = {});
    // Disables Open Saved Scan and shows the reason as its tooltip. Empty enables it, unless the widget is busy.
    void setOpenSavedScanBlocked(const QString &reason);

signals:
    void scanRequested(const QString &path);
    void mountAndScanRequested(const QString &devicePath);
    void openDirectoryRequested();
    void openSavedScanRequested();

private:
    void openRecentDirectory(const QString &path);
    void showRecentDirectoryMenu(const QString &path, const QPoint &globalPos);

    QWidget *recentSection_ = nullptr;
    QGridLayout *recentLayout_ = nullptr;
    QGridLayout *fsLayout_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QPushButton *savedScanButton_ = nullptr;
    bool busy_ = false;
    QString busyStatus_;
};

} // namespace ldirstat
