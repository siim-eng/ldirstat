#pragma once

#include <QWidget>

class QGridLayout;
class QLabel;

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

signals:
    void scanRequested(const QString &path);
    void mountAndScanRequested(const QString &devicePath);
    void openDirectoryRequested();

private:
    void openRecentDirectory(const QString &path);
    void showRecentDirectoryMenu(const QString &path, const QPoint &globalPos);

    QWidget *recentSection_ = nullptr;
    QGridLayout *recentLayout_ = nullptr;
    QGridLayout *fsLayout_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    bool busy_ = false;
    QString busyStatus_;
};

} // namespace ldirstat
