#pragma once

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
    // Reloads the Recents menu from the app settings. An empty menu disables the button.
    void refreshRecentDirectories();
    void setBusy(bool busy, const QString &status = {});
    // Disables Saved Scan and shows the reason as its tooltip. Empty enables it, unless the widget is busy.
    void setOpenSavedScanBlocked(const QString &reason);
    // Focuses the entry that started the last action, or Home if it is unavailable. Call it after the lists are refreshed.
    void focusInitiator();
    void clearInitiator() { initiator_ = {}; }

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
    void refreshAfterRemoval();
    bool eventFilter(QObject *watched, QEvent *event) override;

    QScrollArea *scrollArea_ = nullptr;
    QVBoxLayout *fsLayout_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QPushButton *homeButton_ = nullptr;
    QPushButton *savedScanButton_ = nullptr;
    QPushButton *recentsButton_ = nullptr;
    bool busy_ = false;
    QString busyStatus_;

    // Every refresh replaces the filesystem buttons, so an entry is remembered by its device and mount point.
    struct Initiator {
        QPushButton *quickAction = nullptr;
        QString device;
        QString mountPoint;
    };
    Initiator initiator_;
};

} // namespace ldirstat
