#pragma once

#include <QWidget>

#include <functional>
#include <vector>

class QLabel;
class QPushButton;
class QVBoxLayout;

namespace ldirstat {

struct DriveInfo;
struct VolumeInfo;

class WelcomeWidget : public QWidget {
    Q_OBJECT

public:
    explicit WelcomeWidget(QWidget *parent = nullptr);

    void populate(const std::vector<VolumeInfo> &volumes, const std::vector<DriveInfo> &drives);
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
    // Adds the volumes that belong to one section below its title. Adds nothing if there are none.
    void addFileSystemSection(const QString &title,
                              const std::vector<VolumeInfo> &volumes,
                              const std::function<bool(const VolumeInfo &)> &belongs);
    void openRecentDirectory(const QString &path);
    void showRecentDirectoryMenu(const QString &path, const QPoint &globalPos);
    void refreshAfterRemoval(const QString &path);

    class RecentRow;
    RecentRow *recentRow_ = nullptr;
    QVBoxLayout *fsLayout_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QPushButton *homeButton_ = nullptr;
    QPushButton *savedScanButton_ = nullptr;
    bool busy_ = false;
    QString busyStatus_;
};

} // namespace ldirstat
