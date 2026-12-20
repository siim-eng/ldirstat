#pragma once

#include <QWidget>

class QLabel;

namespace ldirstat {

struct MountInfo;

class MountSpaceBar final : public QWidget {
    Q_OBJECT

public:
    explicit MountSpaceBar(QWidget *parent = nullptr);
    void setMount(const MountInfo *mount);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void elideMount();

    QLabel *mountLabel_;
    QLabel *spaceLabel_;
    QString mountText_;
};

} // namespace ldirstat
