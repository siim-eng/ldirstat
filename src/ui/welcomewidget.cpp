#include "welcomewidget.h"
#include "appsettings.h"
#include "capacityformat.h"
#include "filesystem.h"
#include "iconutil.h"
#include "recentdirectories.h"

#include <QAbstractButton>
#include <QAccessible>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QStyleOptionButton>
#include <QStylePainter>
#include <QTextDocument>
#include <QTextEdit>
#include <QTextLayout>
#include <QTextOption>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>

namespace ldirstat {

namespace {

void clearLayout(QLayout *layout) {
    while (auto *item = layout->takeAt(0)) {
        delete item->widget();
        delete item;
    }
}

QLabel *makeSectionHeader(const QString &text) {
    auto *header = new QLabel(text);
    QFont headerFont = header->font();
    headerFont.setPointSize(12);
    headerFont.setBold(true);
    header->setFont(headerFont);
    header->setAlignment(Qt::AlignCenter);
    return header;
}

// Qt treats '&' as a mnemonic in buttons and menus. Show the literal '&' in names like "R&D".
QString escapeMnemonics(QString text) {
    return text.replace(QLatin1Char('&'), QStringLiteral("&&"));
}

QString singleLinePath(const QString &path) {
    QString text;
    for (QChar ch : path) {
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

QString volumeTitle(const VolumeInfo &volume) {
    const QString label = QString::fromStdString(volume.label);
    const QString fsType = QString::fromStdString(volume.fsType);
    if (!label.isEmpty()) return QString("%1 (%2)").arg(label, fsType);
    return fsType;
}

struct DriveText {
    QString title;
    QString details;
};

QString detailRow(const QString &key, const QString &value) {
    if (value.isEmpty()) return {};
    return QStringLiteral("<tr><td style='padding-right: 12px'>%1</td><td>%2</td></tr>")
        .arg(key.toHtmlEscaped(), value.toHtmlEscaped());
}

QString fileSystemDetails(const std::vector<const VolumeInfo *> &volumes) {
    if (volumes.empty()) return {};
    QString details =
        QStringLiteral("<p><b>%1</b></p><table cellspacing='4'>").arg(WelcomeWidget::tr("Filesystems").toHtmlEscaped());
    for (const auto *volume : volumes) {
        const auto point =
            volume->mounted ? singleLinePath(QString::fromStdString(volume->mountPoint)) : WelcomeWidget::tr("Not mounted");
        details += detailRow(singleLinePath(QString::fromStdString(volume->devicePath)), point);
    }
    return details + "</table>";
}

DriveText describeDrive(const DriveInfo &drive, bool repeatedModel) {
    using Widget = WelcomeWidget;
    const auto text = [](const std::string &value) {
        return singleLinePath(QString::fromStdString(value));
    };
    const auto device = text(drive.devicePath);
    const auto vendor = text(drive.vendor);
    auto transport = text(drive.transport).toUpper();
    if (transport == "NVME") transport = QStringLiteral("NVMe");
    QString name = text(drive.model);
    // Some devices report the bus as the vendor.
    if (!vendor.isEmpty() && vendor != "ATA" && vendor != "USB" && vendor.compare(transport, Qt::CaseInsensitive) != 0
        && !name.startsWith(vendor, Qt::CaseInsensitive))
        name = name.isEmpty() ? vendor : vendor + ' ' + name;

    QStringList title;
    if (drive.model.empty()) title << device;
    if (!name.isEmpty()) title << name;
    if (repeatedModel && !drive.model.empty()) title << device;
    const auto capacity = drive.sizeBytes ? formatCapacity(drive.sizeBytes) : QString{};
    QString media;
    // USB bridges and flash drives can report either rotation flag.
    if (drive.rotational && (transport == "SATA" || transport == "SAS" || transport == "ATA"))
        media = *drive.rotational ? QStringLiteral("HDD") : QStringLiteral("SSD");
    else if (transport == "NVMe" && drive.rotational == false)
        media = QStringLiteral("SSD");
    if (!capacity.isEmpty()) title << capacity;
    if (!transport.isEmpty()) title << transport;
    if (!media.isEmpty()) title << media;

    QString details = QStringLiteral("<b>%1</b><table cellspacing='4'>")
                          .arg((name.isEmpty() ? Widget::tr("Drive information") : name).toHtmlEscaped());
    const auto yesNo = [](bool value) {
        return value ? Widget::tr("Yes") : Widget::tr("No");
    };
    details += detailRow(Widget::tr("Capacity"), capacity);
    details += detailRow(Widget::tr("Transport"), transport);
    details += detailRow(Widget::tr("Media type"), media);
    if (media.isEmpty() && drive.rotational) details += detailRow(Widget::tr("Reported as rotational"), yesNo(*drive.rotational));
    details += detailRow(Widget::tr("Device"), device);
    if (drive.removable) details += detailRow(Widget::tr("Removable"), yesNo(*drive.removable));
    details += "</table>";
    return {title.join(QStringLiteral(" · ")), details};
}

// A wrapping QLabel normally asks for a narrow column even when the whole title fits on one line.
class StorageHeading final : public QLabel {
public:
    explicit StorageHeading(const QString &title)
        : QLabel(title) {
        setTextFormat(Qt::PlainText);
        setAlignment(Qt::AlignCenter);
        setWordWrap(true);
        QFont headingFont = font();
        headingFont.setPointSize(11);
        setFont(headingFont);
    }

    QSize sizeHint() const override { return fontMetrics().size(Qt::TextSingleLine, text()); }
};

QTextEdit *storageDetailsView(QMenu *menu, const QString &details, const QSize &limit) {
    auto *view = new QTextEdit(menu);
    view->setReadOnly(true);
    view->setFrameShape(QFrame::NoFrame);
    // Measure before attaching the document. Otherwise the editor's initial viewport constrains the table.
    auto *document = new QTextDocument(view);
    document->setDefaultFont(view->font());
    document->setDocumentMargin(10);
    document->setHtml(QStringLiteral("<style>td, b { white-space: pre-wrap; }</style>") + details);
    document->setTextWidth(limit.width());
    // Leave room around both columns, even while the editor is laying out its scroll bars.
    const int width = std::min(limit.width(), qCeil(document->idealWidth()) + 2 * view->fontMetrics().height());
    document->setTextWidth(width);
    const int height = qCeil(document->size().height());
    const int extra = height > limit.height() ? view->verticalScrollBar()->sizeHint().width() : 0;
    view->setFixedSize(width + extra, std::min(height, limit.height()));
    view->setDocument(document);
    return view;
}

class StorageInfoButton final : public QToolButton {
public:
    StorageInfoButton(const QString &title, const QString &details, bool pool, QScrollArea *area) {
        setIcon(themedIcon(this, QStringLiteral("dialog-information-symbolic"), QStyle::SP_MessageBoxInformation));
        setAutoRaise(true);
        setFocusPolicy(Qt::StrongFocus);
        setAccessibleName(
            (pool ? WelcomeWidget::tr("Pool information for %1") : WelcomeWidget::tr("Drive information for %1")).arg(title));
        setToolTip(pool ? WelcomeWidget::tr("Pool information") : WelcomeWidget::tr("Drive information"));
        connect(this, &QToolButton::clicked, this, [this, details, area] {
            auto *menu = new QMenu(this);
            menu->setAttribute(Qt::WA_DeleteOnClose);
            auto *content = new QWidgetAction(menu);
            auto *view = storageDetailsView(menu, details, screen()->availableGeometry().size() * 0.8);
            view->setAccessibleName(accessibleName());
            content->setDefaultWidget(view);
            menu->addAction(content);
            auto *scroll = area->verticalScrollBar();
            connect(menu, &QMenu::aboutToHide, this, [this, menu, scroll, position = scroll->value()] {
                // Dismissing over a filesystem must not also activate it.
                menu->setAttribute(Qt::WA_NoMouseReplay);
                if (!isEnabled() || !isVisible()) return;
                setFocus(Qt::PopupFocusReason);
                scroll->setValue(position);
            });
            menu->popup(mapToGlobal(QPoint(width() - menu->sizeHint().width(), height())));
            view->setFocus(Qt::PopupFocusReason);
        });
    }

protected:
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (!event->isAutoRepeat()) click();
            return;
        }
        QToolButton::keyPressEvent(event);
    }
};

QIcon volumeIcon(const QWidget *widget, const VolumeInfo &volume) {
    if (volume.kind == FileSystemType::Network)
        return themedIcon(widget, QStringLiteral("network-server-symbolic"), QStyle::SP_DriveNetIcon);
    if (volume.removable || volume.hotplug)
        return themedIcon(widget, QStringLiteral("drive-removable-media-symbolic"), QStyle::SP_DriveFDIcon);
    return themedIcon(widget, QStringLiteral("drive-harddisk-symbolic"), QStyle::SP_DriveHDIcon);
}

struct VolumeCapacity {
    QString text;
    std::optional<double> fill;
};

VolumeCapacity volumeCapacity(const VolumeInfo &volume) {
    if (!volume.mounted) return {volume.sizeBytes ? formatCapacity(volume.sizeBytes) : WelcomeWidget::tr("Size unavailable"), {}};
    const auto total = volume.totalBytes;
    const auto available = volume.availBytes;
    const bool zfs = volume.fsType == "zfs";
    const bool measured = total > 0 ? available <= total : zfs && available > 0;
    if (volume.kind != FileSystemType::Real || !measured) return {WelcomeWidget::tr("Mounted"), {}};

    const auto text = formatAvailableSpace(volume.fsType, available, total);
    if (zfs) return {text, {}};
    // The part unavailable to this user includes blocks reserved for privileged users.
    return {text, static_cast<double>(total - available) / total};
}

QColor capacityTrackColor(const QPalette &palette) {
    // Mid can be almost the same as the button face in dark themes.
    const QColor base = palette.button().color();
    const QColor text = palette.buttonText().color();
    const auto blend = [](int background, int foreground) {
        return (3 * background + foreground) / 4;
    };
    return {blend(base.red(), text.red()), blend(base.green(), text.green()), blend(base.blue(), text.blue())};
}

int wrapText(QTextLayout &text,
             int width,
             Qt::Alignment alignment,
             QTextOption::WrapMode mode = QTextOption::WrapAtWordBoundaryOrAnywhere) {
    QTextOption option(alignment);
    option.setWrapMode(mode);
    text.setTextOption(option);
    text.beginLayout();
    qreal height = 0;
    for (auto line = text.createLine(); line.isValid(); line = text.createLine()) {
        line.setLineWidth(std::max(1, width));
        line.setPosition({0, height});
        height += line.height();
    }
    text.endLayout();
    return qCeil(height);
}

class FileSystemButton final : public QPushButton {
public:
    explicit FileSystemButton(const VolumeInfo &volume)
        : device_(QString::fromStdString(volume.devicePath)),
          mountPoint_(QString::fromStdString(volume.mountPoint)),
          capacity_(volumeCapacity(volume)) {
        QString state = volume.mounted ? mountPoint_ : WelcomeWidget::tr("Not mounted");
        if (!volume.mounted && volume.readOnly) state += WelcomeWidget::tr(" (read-only)");
        const auto title = volumeTitle(volume);
        details_ = QStringLiteral("%1\n%2\n%3").arg(title, device_, state);
        auto description = volume.mounted ? WelcomeWidget::tr("Scan %1. %2").arg(mountPoint_, capacity_.text)
                                          : WelcomeWidget::tr("Mount and scan %1. %2. %3").arg(device_, state, capacity_.text);
        QStringList layers;
        if (volume.encrypted) layers << WelcomeWidget::tr("Encrypted");
        if (volume.lvm) layers << WelcomeWidget::tr("LVM");
        if (!layers.isEmpty()) {
            const auto text = layers.join(QStringLiteral(" · "));
            details_ += '\n' + text;
            description += QStringLiteral(". ") + text;
        }
        setAccessibleName(title + ' ' + device_);
        setAccessibleDescription(description);
        if (!volume.mounted) capacity_.text += '\n' + WelcomeWidget::tr("Mount and Scan");
        setText(escapeMnemonics(details_ + '\n' + capacity_.text));
        // QTextLayout takes a single paragraph with explicit line separators.
        details_.replace('\n', QChar::LineSeparator);
        capacity_.text.replace('\n', QChar::LineSeparator);
        // Keep the percentage with its label when the caption wraps.
        capacity_.text.replace(QStringLiteral("% "), QStringLiteral("%\u00a0"));
        setIcon(volumeIcon(this, volume));
        setIconSize(QSize(32, 32));
        QSizePolicy policy(QSizePolicy::Preferred, QSizePolicy::Preferred, QSizePolicy::PushButton);
        policy.setHeightForWidth(true);
        setSizePolicy(policy);
    }

    const QString &device() const { return device_; }
    const QString &mountPoint() const { return mountPoint_; }

    QSize minimumSizeHint() const override { return {220, 90}; }

    QSize sizeHint() const override {
        ensurePolished();
        const auto metrics = fontMetrics();
        const int header = iconSpace() + metrics.size(0, details_).width();
        const int caption = metrics.size(0, capacity_.text).width();
        const int width = std::clamp(std::max(header, caption) + 2 * contentMargin(), minimumSizeHint().width(), 360);
        return {width, heightForWidth(width)};
    }

    int heightForWidth(int width) const override {
        const Layout layout(*this, width);
        return std::max(minimumSizeHint().height(), layout.height + 2 * layout.margin);
    }

protected:
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (!event->isAutoRepeat()) click();
            return;
        }
        QPushButton::keyPressEvent(event);
    }

    void paintEvent(QPaintEvent *) override {
        QStylePainter painter(this);
        QStyleOptionButton option;
        initStyleOption(&option);
        option.text.clear();
        option.icon = {};
        painter.drawControl(QStyle::CE_PushButton, option);

        const Layout layout(*this, width());
        int y = (height() - layout.height) / 2;
        const QRect header(layout.margin, y, width() - 2 * layout.margin, layout.headerHeight);
        const QRect iconArea(header.topLeft(), QSize(iconSize().width(), header.height()));
        icon().paint(&painter,
                     QStyle::visualRect(layoutDirection(), header, iconArea),
                     Qt::AlignCenter,
                     isEnabled() ? QIcon::Normal : QIcon::Disabled);
        painter.setPen(option.palette.buttonText().color());
        const auto label = QStyle::visualRect(layoutDirection(), header, header.adjusted(iconSpace(), 0, 0, 0));
        layout.details.draw(&painter, label.topLeft());
        y += layout.headerHeight + kGap;
        if (capacity_.fill) {
            const QRect track(header.left(), y, header.width(), kBarHeight);
            painter.fillRect(track, capacityTrackColor(option.palette));
            const QRect fill(track.topLeft(), QSize(qRound(track.width() * *capacity_.fill), kBarHeight));
            painter.fillRect(QStyle::visualRect(layoutDirection(), track, fill), option.palette.highlight());
            y += kBarHeight + kGap;
        }
        layout.caption.draw(&painter, QPoint(header.left(), y));
    }

private:
    static constexpr int kBarHeight = 8;
    static constexpr int kGap = 6;

    struct Layout {
        QTextLayout details;
        QTextLayout caption;
        int margin;
        int headerHeight;
        int height;

        Layout(const FileSystemButton &button, int width)
            : details(button.details_, button.font(), &button),
              caption(button.capacity_.text, button.font(), &button),
              margin(button.contentMargin()) {
            const int inner = width - 2 * margin;
            const int textHeight = wrapText(details, inner - button.iconSpace(), Qt::AlignLeading);
            headerHeight = std::max(button.iconSize().height(), textHeight);
            int captionHeight = wrapText(caption, inner, Qt::AlignHCenter, QTextOption::WordWrap);
            if (caption.minimumWidth() > inner) {
                // Allow a break after the percentage before splitting any oversized word.
                caption.setText(caption.text().replace(QStringLiteral("%\u00a0"), QStringLiteral("% ")));
                captionHeight = wrapText(caption, inner, Qt::AlignHCenter);
            }
            height = headerHeight + kGap + captionHeight;
            if (button.capacity_.fill) height += kBarHeight + kGap;
        }
    };

    int contentMargin() const { return style()->pixelMetric(QStyle::PM_ButtonMargin, nullptr, this) + 4; }
    int iconSpace() const { return iconSize().width() + kGap; }

    QString device_;
    QString mountPoint_;
    QString details_;
    VolumeCapacity capacity_;
};

} // namespace

WelcomeWidget::WelcomeWidget(QWidget *parent)
    : QWidget(parent) {
    auto *outerLayout = new QVBoxLayout(this);
    outerLayout->setContentsMargins(0, 0, 0, 0);

    scrollArea_ = new QScrollArea(this);
    scrollArea_->setWidgetResizable(true);
    scrollArea_->setFrameShape(QFrame::NoFrame);

    auto *container = new QWidget(scrollArea_);
    auto *layout = new QVBoxLayout(container);
    layout->setAlignment(Qt::AlignHCenter);

    layout->addStretch();

    auto *title = new QLabel(tr("Devices and Locations"));
    QFont titleFont = title->font();
    titleFont.setPointSize(24);
    titleFont.setBold(true);
    title->setFont(titleFont);
    title->setAlignment(Qt::AlignCenter);
    layout->addWidget(title);

    auto *subtitle = new QLabel(tr("LDirStat analyzes disk usage statistics so you can see what is using lots of space."));
    QFont subtitleFont = subtitle->font();
    subtitleFont.setPointSize(14);
    subtitle->setFont(subtitleFont);
    subtitle->setAlignment(Qt::AlignCenter);
    layout->addWidget(subtitle);

    layout->addSpacing(24);

    auto *actionRow = new QHBoxLayout();
    actionRow->setAlignment(Qt::AlignCenter);

    QFont actionFont = font();
    actionFont.setPointSize(12);
    const QSize iconSize(32, 32);

    auto makeButton = [&](const QString &text, const QString &themeName, QStyle::StandardPixmap fallback) {
        auto *btn = new QPushButton(text);
        btn->setFont(actionFont);
        btn->setIcon(themedIcon(this, themeName, fallback));
        btn->setIconSize(iconSize);
        btn->setMinimumHeight(60);
        btn->setAutoDefault(true);
        connect(btn, &QPushButton::clicked, this, [this, btn] { initiator_ = {.quickAction = btn}; });
        actionRow->addWidget(btn);
        return btn;
    };

    auto *rootBtn = makeButton(tr("Root"), QStringLiteral("drive-harddisk-system-symbolic"), QStyle::SP_DirOpenIcon);
    connect(rootBtn, &QPushButton::clicked, this, [this] { emit scanRequested(QStringLiteral("/")); });

    homeButton_ = makeButton(tr("Home"), QStringLiteral("go-home-symbolic"), QStyle::SP_DirHomeIcon);
    connect(homeButton_, &QPushButton::clicked, this, [this] { emit scanRequested(QDir::homePath()); });

    auto *otherBtn = makeButton(tr("Other Directory..."), QStringLiteral("folder-open-symbolic"), QStyle::SP_DirIcon);
    connect(otherBtn, &QPushButton::clicked, this, &WelcomeWidget::openDirectoryRequested);

    savedScanButton_ = makeButton(tr("Saved Scan…"), QStringLiteral("document-open-symbolic"), QStyle::SP_DialogOpenButton);
    connect(savedScanButton_, &QPushButton::clicked, this, &WelcomeWidget::openSavedScanRequested);

    recentsButton_ =
        makeButton(tr("Recents"), QStringLiteral("document-open-recent-symbolic"), QStyle::SP_FileDialogContentsView);
    auto *menu = new QMenu(recentsButton_);
    menu->setToolTipsVisible(true);
    menu->installEventFilter(this);
    recentsButton_->setMenu(menu);
    recentsButton_->setEnabled(false);
    connect(menu, &QMenu::triggered, this, [this](QAction *action) {
        if (!busy_) openRecentDirectory(action->data().toString());
    });

    layout->addLayout(actionRow);
    // Measure after attaching the menu so the shared width includes its arrow.
    const auto matchingButtons = {rootBtn, homeButton_, savedScanButton_, recentsButton_};
    int commonWidth = 0;
    for (const auto *button : matchingButtons)
        commonWidth = std::max(commonWidth, button->sizeHint().width());
    for (auto *button : matchingButtons)
        button->setFixedWidth(commonWidth);

    layout->addSpacing(24);

    layout->addWidget(makeSectionHeader(tr("Open a File System")));

    layout->addSpacing(16);

    fsLayout_ = new QVBoxLayout();
    fsLayout_->setSpacing(16);
    layout->addLayout(fsLayout_);

    layout->addStretch();

    scrollArea_->setWidget(container);
    outerLayout->addWidget(scrollArea_);

    // Below the scroll area, so that it is visible next to every entry.
    statusLabel_ = new QLabel(this);
    statusLabel_->setAlignment(Qt::AlignCenter);
    statusLabel_->setMargin(8);
    statusLabel_->setWordWrap(true);
    statusLabel_->setVisible(false);
    outerLayout->addWidget(statusLabel_);
}

void WelcomeWidget::populate(const std::vector<VolumeInfo> &volumes, const std::vector<DriveInfo> &drives) {
    clearLayout(fsLayout_);

    // The popup and the scan buttons must describe the same set of volumes.
    using Volumes = std::vector<const VolumeInfo *>;
    struct Pool {
        Volumes datasets;
        QStringList driveDetails;
        bool complete = true;
    };
    std::map<std::string_view, Pool> pools;
    std::unordered_map<std::string_view, Volumes> byDrive;
    for (const auto &drive : drives)
        byDrive.try_emplace(drive.devicePath);
    Volumes other, network;
    bool hasTargets = false;
    for (const auto &volume : volumes) {
        if (volume.kind != FileSystemType::Real && volume.kind != FileSystemType::Network) continue;
        hasTargets = true;
        if (const auto name = volume.zfsPoolName(); !name.empty()) {
            pools[name].datasets.push_back(&volume);
        } else if (drives.empty()) {
            other.push_back(&volume);
        } else if (volume.kind == FileSystemType::Network) {
            network.push_back(&volume);
        } else if (auto it = byDrive.find(volume.drivePath); it != byDrive.end()) {
            it->second.push_back(&volume);
        } else {
            other.push_back(&volume);
        }
    }

    for (const auto &drive : drives) {
        const auto &entries = byDrive.at(drive.devicePath);
        const bool repeated = std::ranges::count(drives, drive.model, &DriveInfo::model) > 1;
        const auto text = describeDrive(drive, repeated);
        QStringList notes;
        for (const auto &membership : drive.zfsPools) {
            const auto it = pools.find(membership.name);
            if (it == pools.end()) continue;
            it->second.driveDetails << text.details;
            it->second.complete &= membership.complete;
            notes << tr("Member of ZFS pool %1").arg(singleLinePath(QString::fromStdString(membership.name)));
        }
        if (entries.empty() && drive.hasUnassignedFileSystem) notes << tr("Filesystem listed under Other File Systems");
        if (entries.empty() && notes.isEmpty()) notes << tr("No recognized filesystem");
        addFileSystemSection({text.title, text.details + fileSystemDetails(entries), notes.join('\n')}, entries);
    }
    for (const auto &[name, pool] : pools) {
        auto title = tr("ZFS pool · %1").arg(singleLinePath(QString::fromStdString(std::string(name))));
        const auto count = pool.driveDetails.size();
        if (count && pool.complete) title += QStringLiteral(" · ") + (count == 1 ? tr("1 drive") : tr("%1 drives").arg(count));
        const auto caption = count == 0      ? tr("Backing drives unknown")
                             : pool.complete ? tr("Backing drives")
                                             : tr("Known backing drives");
        const auto details = QStringLiteral("<p><b>%1</b></p>").arg(caption.toHtmlEscaped())
                             + pool.driveDetails.join(QStringLiteral("<br>")) + fileSystemDetails(pool.datasets);
        addFileSystemSection({.title = title, .details = details, .pool = true}, pool.datasets);
    }
    if (!other.empty()) addFileSystemSection({drives.empty() ? QString{} : tr("Other File Systems")}, other);
    if (!network.empty()) addFileSystemSection({tr("Network Locations")}, network);
    if (!hasTargets) {
        fsLayout_->addWidget(new QLabel(tr("No file systems found")), 0, Qt::AlignHCenter);
    }

    setBusy(busy_, busyStatus_);
}

void WelcomeWidget::addFileSystemSection(const Section &heading, const std::vector<const VolumeInfo *> &volumes) {
    auto *section = new QWidget();
    fsLayout_->addWidget(section);
    section->setAccessibleName(heading.title);
    auto *sectionLayout = new QVBoxLayout(section);
    sectionLayout->setContentsMargins(0, 0, 0, 0);
    if (!heading.title.isEmpty()) {
        auto *header = new QHBoxLayout();
        header->addStretch();
        header->addWidget(new StorageHeading(heading.title));
        if (!heading.details.isEmpty())
            header->addWidget(new StorageInfoButton(heading.title, heading.details, heading.pool, scrollArea_));
        header->addStretch();
        sectionLayout->addLayout(header);
    }
    if (!heading.note.isEmpty()) {
        auto *note = new QLabel(heading.note);
        note->setTextFormat(Qt::PlainText);
        note->setAlignment(Qt::AlignCenter);
        note->setWordWrap(true);
        sectionLayout->addWidget(note);
    }
    if (volumes.empty()) return;
    auto *grid = new QGridLayout();
    // Center with stretches so the grid measures wrapped text at its actual width.
    auto *row = new QHBoxLayout();
    row->addStretch();
    row->addLayout(grid);
    row->addStretch();
    sectionLayout->addLayout(row);

    constexpr int kColumnCount = 3;
    int idx = 0;

    QFont fsFont = font();
    fsFont.setPointSize(10);

    for (const auto *volume : volumes) {
        auto *btn = new FileSystemButton(*volume);
        btn->setFont(fsFont);
        connect(btn, &QPushButton::clicked, this, [this, btn] {
            initiator_ = {.device = btn->device(), .mountPoint = btn->mountPoint()};
        });

        if (volume->mounted) {
            const QString mountPoint = QString::fromStdString(volume->mountPoint);
            connect(btn, &QPushButton::clicked, this, [this, mountPoint]() { emit scanRequested(mountPoint); });
        } else {
            const QString devicePath = QString::fromStdString(volume->devicePath);
            connect(btn, &QPushButton::clicked, this, [this, devicePath]() { emit mountAndScanRequested(devicePath); });
        }

        grid->addWidget(btn, idx / kColumnCount, idx % kColumnCount);
        ++idx;
    }
}

void WelcomeWidget::refreshRecentDirectories() {
    auto *menu = recentsButton_->menu();
    menu->close();
    menu->clear();
    AppSettings settings;
    const int maxWidth = screen()->availableGeometry().width() * 3 / 4;
    for (const auto &path : recentDirectories(settings)) {
        const auto text = singleLinePath(path);
        const auto label = menu->fontMetrics().elidedText(text, Qt::ElideMiddle, maxWidth);
        auto *action = menu->addAction(escapeMnemonics(label));
        action->setToolTip(text);
        action->setData(path);
    }
    recentsButton_->setEnabled(!busy_ && !menu->isEmpty());
}

bool WelcomeWidget::eventFilter(QObject *watched, QEvent *event) {
    auto *menu = qobject_cast<QMenu *>(watched);
    if (!menu) return QWidget::eventFilter(watched, event);

    auto *action = menu->activeAction();
    if (event->type() == QEvent::KeyRelease && menu->isVisible() && action
        && action->text() != escapeMnemonics(action->toolTip()))
        QToolTip::showText(menu->mapToGlobal(menu->actionGeometry(action).bottomLeft()), action->toolTip(), menu);

    // Handle context actions before QMenu can activate the directory.
    if (event->type() == QEvent::MouseButtonRelease) {
        const auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() != Qt::RightButton) return false;
        action = menu->actionAt(mouse->pos());
    } else if (event->type() == QEvent::KeyPress) {
        const auto *key = static_cast<QKeyEvent *>(event);
        if (key->key() != Qt::Key_Menu && key->keyCombination() != (Qt::ShiftModifier | Qt::Key_F10)) return false;
    } else {
        return false;
    }

    if (action && !busy_) {
        const auto path = action->data().toString();
        const auto pos = menu->mapToGlobal(menu->actionGeometry(action).center());
        menu->close();
        showRecentDirectoryMenu(path, pos);
    }
    return true;
}

void WelcomeWidget::openRecentDirectory(const QString &path) {
    if (QFileInfo(path).isDir()) {
        initiator_ = {.quickAction = recentsButton_};
        emit scanRequested(path);
        return;
    }

    // A removable drive may only be unplugged, so the entry is kept unless the user removes it.
    QMessageBox box(QMessageBox::Warning,
                    tr("Directory Not Found"),
                    tr("\"%1\" can't be found. It may have been moved or deleted, or its drive may not be mounted.\n\n"
                       "Remove it from Recent Directories?")
                        .arg(path),
                    QMessageBox::NoButton,
                    this);
    box.setTextFormat(Qt::PlainText);
    QPushButton *removeButton = box.addButton(tr("Remove from List"), QMessageBox::DestructiveRole);
    QPushButton *keepButton = box.addButton(tr("Keep"), QMessageBox::RejectRole);
    box.setDefaultButton(removeButton);
    box.setEscapeButton(keepButton);
    box.exec();
    if (box.clickedButton() != removeButton) return;

    AppSettings settings;
    removeRecentDirectory(settings, path);
    refreshAfterRemoval();
}

void WelcomeWidget::showRecentDirectoryMenu(const QString &path, const QPoint &globalPos) {
    QMenu menu(this);
    const QAction *removeAction = menu.addAction(tr("Remove from Recent Directories"));
    const QAction *clearAction = menu.addAction(tr("Clear Recent Directories"));
    const QAction *chosen = menu.exec(globalPos);
    if (!chosen) return;

    AppSettings settings;
    if (chosen == removeAction)
        removeRecentDirectory(settings, path);
    else if (chosen == clearAction)
        clearRecentDirectories(settings);
    refreshAfterRemoval();
}

void WelcomeWidget::refreshAfterRemoval() {
    // Let the menu finish handling input before deleting its actions.
    QMetaObject::invokeMethod(this, [this] {
        refreshRecentDirectories();
        auto *target = recentsButton_->isEnabled() ? recentsButton_ : homeButton_;
        target->setFocus(Qt::OtherFocusReason);
    }, Qt::QueuedConnection);
}

void WelcomeWidget::focusInitiator() {
    auto *target = initiator_.quickAction;
    for (auto *button : findChildren<QPushButton *>()) {
        const auto *entry = dynamic_cast<const FileSystemButton *>(button);
        if (!entry || entry->device() != initiator_.device) continue;
        // A share can be mounted twice, so prefer the same mount point. Mounting a device changes it.
        if (!target || entry->mountPoint() == initiator_.mountPoint) target = button;
    }
    if (!target || !target->isEnabled()) target = homeButton_;
    target->setFocus(Qt::OtherFocusReason);
    // Refreshed entries are shown and laid out later. Finish that first, or the scroll range is still the old one.
    QMetaObject::invokeMethod(target, [this, target] {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
        scrollArea_->ensureWidgetVisible(target, 0, 50);
    }, Qt::QueuedConnection);
}

void WelcomeWidget::setBusy(bool busy, const QString &status) {
    // The refresh repeats the status.
    [[maybe_unused]] const bool announce = busy && !status.isEmpty() && status != busyStatus_;
    busy_ = busy;
    busyStatus_ = status;

    statusLabel_->setText(status);
    statusLabel_->setVisible(busy_ && !busyStatus_.isEmpty());
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    if (announce) {
        QAccessibleAnnouncementEvent event(statusLabel_, busyStatus_);
        QAccessible::updateAccessibility(&event);
    }
#endif

    for (auto *button : findChildren<QAbstractButton *>())
        button->setEnabled(!busy_);
    if (busy_) {
        for (auto *menu : findChildren<QMenu *>())
            menu->close();
    }
    if (recentsButton_->menu()->isEmpty()) recentsButton_->setEnabled(false);
    if (!savedScanButton_->toolTip().isEmpty()) savedScanButton_->setEnabled(false);
}

void WelcomeWidget::setOpenSavedScanBlocked(const QString &reason) {
    savedScanButton_->setToolTip(reason);
    savedScanButton_->setEnabled(!busy_ && reason.isEmpty());
}

} // namespace ldirstat
