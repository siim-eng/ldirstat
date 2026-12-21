#include "mountspacebar.h"

#include "capacityformat.h"
#include "filesystem.h"
#include "iconutil.h"

#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>

namespace ldirstat {
namespace {

QString singleLine(const std::string &name) {
    QString text;
    for (QChar ch : QString::fromStdString(name)) {
        switch (ch.unicode()) {
        case '\n': text += "\\n"; break;
        case '\r': text += "\\r"; break;
        case '\t': text += "\\t"; break;
        default:
            if (ch.category() == QChar::Other_Control || ch == QChar::LineSeparator || ch == QChar::ParagraphSeparator)
                text += QStringLiteral("\\u%1").arg(static_cast<unsigned>(ch.unicode()), 4, 16, QLatin1Char('0'));
            else
                text += ch;
        }
    }
    return text;
}

enum class InodeStatus {
    Hidden,
    Normal,
    Low
};

InodeStatus inodeStatus(const MountInfo &mount) {
    if (mount.fsType != "ext4" || mount.totalInodes == 0 || mount.freeInodes > mount.totalInodes) return InodeStatus::Hidden;
    // Strictly below 5% without rounding or overflowing freeInodes * 20.
    return mount.freeInodes <= (mount.totalInodes - 1) / 20 ? InodeStatus::Low : InodeStatus::Normal;
}

QString mountDetails(const MountInfo &mount, const QString &point, const QString &type, InodeStatus inodes) {
    using Bar = MountSpaceBar;
    QString tip = "<table>";
    const auto row = [&tip](const QString &key, const QString &value) {
        tip += QStringLiteral("<tr><td>%1</td><td>%2</td></tr>").arg(key.toHtmlEscaped(), value.toHtmlEscaped());
    };
    row(Bar::tr("Mount point"), point);
    const bool zfs = mount.fsType == "zfs";
    const auto source = singleLine(mount.device);
    row(zfs ? Bar::tr("Dataset") : Bar::tr("Device"), source);
    if (zfs && !source.isEmpty()) row(Bar::tr("Pool"), source.section('/', 0, 0).section('@', 0, 0));
    row(Bar::tr("Filesystem"), type);
    row(Bar::tr("Read-only"), mount.readOnly ? Bar::tr("Yes") : Bar::tr("No"));
    if (mount.isLocal() && mount.hasSpace()) {
        const auto bytes = [](uint64_t value) {
            const auto size = formatCapacity(value);
            return value < 1024 ? size : Bar::tr("%1 (%L2 bytes)").arg(size).arg(value);
        };
        if (!zfs) row(Bar::tr("Total"), bytes(mount.totalBytes));
        row(Bar::tr("Used"), bytes(mount.usedBytes()));
        if (!zfs) row(Bar::tr("Free"), bytes(mount.freeBytes));
        row(Bar::tr("Available"), bytes(mount.availBytes));
        if (!zfs && mount.fsType != "btrfs" && mount.reservedBytes() > 0) {
            auto reserved = bytes(mount.reservedBytes());
            if (mount.fsType == "ext4") reserved += Bar::tr(" set aside for privileged users");
            row(Bar::tr("Reserved"), reserved);
        }
    }
    if (inodes != InodeStatus::Hidden) {
        row(Bar::tr("Inodes"),
            Bar::tr("%L1 of %L2 used (%L3 free)")
                .arg(mount.totalInodes - mount.freeInodes)
                .arg(mount.totalInodes)
                .arg(mount.freeInodes));
    }
    tip += "</table>";
    if (inodes == InodeStatus::Low) tip += Bar::tr("Creating files may fail even when disk space is available.").toHtmlEscaped();
    return tip;
}

} // namespace

MountSpaceBar::MountSpaceBar(QWidget *parent)
    : QWidget(parent),
      mountLabel_(new QLabel(this)),
      spaceLabel_(new QLabel(this)),
      infoButton_(new QToolButton(this)) {
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto *divider = new QFrame(this);
    divider->setFrameShape(QFrame::HLine);
    divider->setFrameShadow(QFrame::Sunken);
    layout->addWidget(divider);

    auto *labels = new QHBoxLayout;
    labels->setContentsMargins(8, 0, 8, 0);
    mountLabel_->setTextFormat(Qt::PlainText);
    mountLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    mountLabel_->installEventFilter(this);
    spaceLabel_->setTextFormat(Qt::PlainText);
    spaceLabel_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    labels->addWidget(mountLabel_, 1);
    labels->addWidget(spaceLabel_);
    infoButton_->setIcon(themedIcon(this, QStringLiteral("dialog-information-symbolic"), QStyle::SP_MessageBoxInformation));
    infoButton_->setToolTip(tr("Mount Info"));
    infoButton_->setAccessibleName(tr("Mount Info"));
    infoButton_->setAutoRaise(true);
    infoButton_->setEnabled(false);
    connect(infoButton_, &QToolButton::clicked, this, &MountSpaceBar::showDetails);
    labels->addWidget(infoButton_);
    layout->addLayout(labels);
}

void MountSpaceBar::setMount(const MountInfo *mount) {
    if (!mount) {
        mountText_.clear();
        mountLabel_->clear();
        spaceLabel_->clear();
        details_.clear();
        infoButton_->setEnabled(false);
        return;
    }

    const QString point = singleLine(mount->mountPoint);
    const QString type = singleLine(mount->fsType);
    mountText_ = point.isEmpty() ? QString{} : QStringLiteral("%1 (%2)").arg(point, type);
    elideMount();

    QString space;
    if (mount->isLocal() && mount->hasSpace())
        space = formatAvailableSpace(mount->fsType, mount->availBytes, mount->totalBytes);
    else if (mount->kind == FileSystemType::Network || mount->fsType == "fuse.gvfsd-fuse")
        space = tr("Network drive");
    else
        space = tr("Space unavailable");
    if (mount->readOnly) space += tr(" · Read-only");
    const auto inodes = inodeStatus(*mount);
    if (inodes == InodeStatus::Low) space += tr(" · Low inodes");
    spaceLabel_->setText(space);
    details_ = point.isEmpty() ? QString{} : mountDetails(*mount, point, type, inodes);
    infoButton_->setEnabled(!point.isEmpty());
}

void MountSpaceBar::showDetails() {
    auto *menu = new QMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    auto *label = new QLabel(details_, menu);
    label->setTextFormat(Qt::RichText);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setMargin(8);
    auto *content = new QWidgetAction(menu);
    content->setDefaultWidget(label);
    menu->addAction(content);
    const auto size = menu->sizeHint();
    menu->popup(infoButton_->mapToGlobal(QPoint(infoButton_->width() - size.width(), -size.height())));
}

bool MountSpaceBar::eventFilter(QObject *watched, QEvent *event) {
    if (watched == mountLabel_ && (event->type() == QEvent::Resize || event->type() == QEvent::FontChange)) elideMount();
    return QWidget::eventFilter(watched, event);
}

void MountSpaceBar::elideMount() {
    mountLabel_->setText(mountLabel_->fontMetrics().elidedText(mountText_, Qt::ElideMiddle, mountLabel_->contentsRect().width()));
}

} // namespace ldirstat
