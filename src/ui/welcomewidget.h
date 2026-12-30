#pragma once

#include <QPointer>
#include <QWidget>

#include <functional>
#include <vector>

class QLabel;
class QPushButton;
class QScrollArea;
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
    // Focuses the entry that started the last action, or Open Home if it is gone. Call it after the lists are refreshed.
    void focusInitiator();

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
    void setInitiator(QPushButton *button, const QString &recentPath = {});

    class RecentRow;
    RecentRow *recentRow_ = nullptr;
    QScrollArea *scrollArea_ = nullptr;
    QVBoxLayout *fsLayout_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QPushButton *homeButton_ = nullptr;
    QPushButton *savedScanButton_ = nullptr;
    bool busy_ = false;
    QString busyStatus_;
    QPointer<QPushButton> initiator_;
    QString recentInitiator_; // a path, because recent directories can move into More
};

} // namespace ldirstat
