#pragma once

#include <QWidget>

class QLabel;
class QToolButton;

namespace ldirstat {

struct MountInfo;

class MountSpaceBar final : public QWidget {
    Q_OBJECT

public:
    explicit MountSpaceBar(QWidget *parent = nullptr);
    void setMount(const MountInfo *mount);
    const QString &details() const { return details_; }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void elideMount();
    void showDetails();

    QLabel *mountLabel_;
    QLabel *spaceLabel_;
    QToolButton *infoButton_;
    QString mountText_;
    QString details_;
};

} // namespace ldirstat
