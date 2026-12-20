#include "mountspacebar.h"

#include "capacityformat.h"
#include "filesystem.h"

#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QVBoxLayout>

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

QString mountTooltip(const MountInfo &mount, const QString &point, const QString &type) {
    using Bar = MountSpaceBar;
    QString tip = "<table>";
    const auto row = [&tip](const QString &key, const QString &value) {
        tip += QStringLiteral("<tr><td>%1</td><td>%2</td></tr>").arg(key.toHtmlEscaped(), value.toHtmlEscaped());
    };
    row(Bar::tr("Mount point"), point);
    row(Bar::tr("Device"), singleLine(mount.device));
    row(Bar::tr("Filesystem"), type);
    row(Bar::tr("Read-only"), mount.readOnly ? Bar::tr("Yes") : Bar::tr("No"));
    if (mount.isLocal() && mount.hasSpace()) {
        const auto bytes = [](uint64_t value) {
            return Bar::tr("%1 bytes").arg(value);
        };
        row(Bar::tr("Total"), bytes(mount.totalBytes));
        row(Bar::tr("Used"), bytes(mount.usedBytes()));
        row(Bar::tr("Free"), bytes(mount.freeBytes));
        row(Bar::tr("Available"), bytes(mount.availBytes));
        if (mount.reservedBytes() > 0) row(Bar::tr("Reserved"), bytes(mount.reservedBytes()));
    }
    return tip + "</table>";
}

} // namespace

MountSpaceBar::MountSpaceBar(QWidget *parent)
    : QWidget(parent),
      mountLabel_(new QLabel(this)),
      spaceLabel_(new QLabel(this)) {
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto *divider = new QFrame(this);
    divider->setFrameShape(QFrame::HLine);
    divider->setFrameShadow(QFrame::Sunken);
    layout->addWidget(divider);

    auto *labels = new QHBoxLayout;
    labels->setContentsMargins(8, 2, 8, 3);
    mountLabel_->setTextFormat(Qt::PlainText);
    mountLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    mountLabel_->installEventFilter(this);
    spaceLabel_->setTextFormat(Qt::PlainText);
    spaceLabel_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    labels->addWidget(mountLabel_, 1);
    labels->addWidget(spaceLabel_);
    layout->addLayout(labels);
}

void MountSpaceBar::setMount(const MountInfo *mount) {
    if (!mount) {
        mountText_.clear();
        mountLabel_->clear();
        spaceLabel_->clear();
        setToolTip({});
        return;
    }

    const QString point = singleLine(mount->mountPoint);
    const QString type = singleLine(mount->fsType);
    mountText_ = point.isEmpty() ? QString{} : QStringLiteral("%1 (%2)").arg(point, type);
    elideMount();

    QString space;
    if (mount->isLocal() && mount->hasSpace())
        space = tr("%1 available of %2 (%3 free)")
                    .arg(formatCapacity(mount->availBytes),
                         formatCapacity(mount->totalBytes),
                         formatFreePercent(mount->availBytes, mount->totalBytes));
    else if (mount->kind == FileSystemType::Network || mount->fsType == "fuse.gvfsd-fuse")
        space = tr("Network drive");
    else
        space = tr("Space unavailable");
    if (mount->readOnly) space += tr(" · Read-only");
    spaceLabel_->setText(space);
    setToolTip(point.isEmpty() ? QString{} : mountTooltip(*mount, point, type));
}

bool MountSpaceBar::eventFilter(QObject *watched, QEvent *event) {
    if (watched == mountLabel_ && (event->type() == QEvent::Resize || event->type() == QEvent::FontChange)) elideMount();
    return QWidget::eventFilter(watched, event);
}

void MountSpaceBar::elideMount() {
    mountLabel_->setText(mountLabel_->fontMetrics().elidedText(mountText_, Qt::ElideMiddle, mountLabel_->contentsRect().width()));
}

} // namespace ldirstat
