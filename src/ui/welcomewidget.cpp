#include "welcomewidget.h"
#include "appsettings.h"
#include "capacityformat.h"
#include "filesystem.h"
#include "iconutil.h"
#include "recentdirectories.h"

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
#include <QPushButton>
#include <QScrollArea>
#include <QStyle>
#include <QStyleOptionButton>
#include <QStylePainter>
#include <QTextLayout>
#include <QTextOption>
#include <QVBoxLayout>

#include <algorithm>
#include <memory>
#include <optional>

namespace ldirstat {

namespace {

constexpr int kRecentColumnCount = 4;
constexpr int kRecentPathWidth = 200; // longer paths are elided in the middle; the tooltip has the full path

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

// A '&' in a button text marks a mnemonic; a folder name such as "R&D" must show the '&' itself.
QString escapeMnemonics(QString text) {
    return text.replace(QLatin1Char('&'), QStringLiteral("&&"));
}

QString volumeTitle(const VolumeInfo &volume) {
    const QString label = QString::fromStdString(volume.label);
    const QString fsType = QString::fromStdString(volume.fsType);
    if (!label.isEmpty()) return QString("%1 (%2)").arg(label, fsType);
    return fsType;
}

QString driveTitle(const DriveInfo &drive) {
    const QString name = QString::fromStdString(drive.model.empty() ? drive.devicePath : drive.model);
    return drive.sizeBytes > 0 ? QStringLiteral("%1 · %2").arg(name, formatCapacity(drive.sizeBytes)) : name;
}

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
        : capacity_(volumeCapacity(volume)) {
        const auto device = QString::fromStdString(volume.devicePath);
        const auto mount = QString::fromStdString(volume.mountPoint);
        QString state = volume.mounted ? mount : WelcomeWidget::tr("Not mounted");
        if (!volume.mounted && volume.readOnly) state += WelcomeWidget::tr(" (read-only)");
        const auto title = volumeTitle(volume);
        details_ = QStringLiteral("%1\n%2\n%3").arg(title, device, state);
        setText(escapeMnemonics(details_ + '\n' + capacity_.text));
        setAccessibleName(title + ' ' + device);
        setAccessibleDescription(volume.mounted
                                     ? WelcomeWidget::tr("Scan %1. %2").arg(mount, capacity_.text)
                                     : WelcomeWidget::tr("Mount and scan %1. %2. %3").arg(device, state, capacity_.text));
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

    QString details_;
    VolumeCapacity capacity_;
};

} // namespace

WelcomeWidget::WelcomeWidget(QWidget *parent)
    : QWidget(parent) {
    auto *outerLayout = new QVBoxLayout(this);
    outerLayout->setContentsMargins(0, 0, 0, 0);

    auto *scrollArea = new QScrollArea(this);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);

    auto *container = new QWidget(scrollArea);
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
        btn->setMinimumWidth(180);
        return btn;
    };

    auto *homeBtn = makeButton(tr("Open Home"), QStringLiteral("go-home-symbolic"), QStyle::SP_DirHomeIcon);
    connect(homeBtn, &QPushButton::clicked, this, [this]() { emit scanRequested(QDir::homePath()); });
    actionRow->addWidget(homeBtn);

    auto *rootBtn = makeButton(tr("Open Root"), QStringLiteral("drive-harddisk-system-symbolic"), QStyle::SP_DirOpenIcon);
    connect(rootBtn, &QPushButton::clicked, this, [this]() { emit scanRequested(QStringLiteral("/")); });
    actionRow->addWidget(rootBtn);

    auto *otherBtn = makeButton(tr("Open Other Directory..."), QStringLiteral("folder-open-symbolic"), QStyle::SP_DirIcon);
    connect(otherBtn, &QPushButton::clicked, this, [this]() { emit openDirectoryRequested(); });
    actionRow->addWidget(otherBtn);

    savedScanButton_ = makeButton(tr("Open Saved Scan…"), QStringLiteral("document-open-symbolic"), QStyle::SP_DialogOpenButton);
    connect(savedScanButton_, &QPushButton::clicked, this, &WelcomeWidget::openSavedScanRequested);
    actionRow->addWidget(savedScanButton_);

    layout->addLayout(actionRow);

    layout->addSpacing(24);

    recentSection_ = new QWidget(container);
    auto *recentSectionLayout = new QVBoxLayout(recentSection_);
    recentSectionLayout->setContentsMargins(0, 0, 0, 0);
    recentSectionLayout->addWidget(makeSectionHeader(tr("Recent Directories")));
    recentSectionLayout->addSpacing(8);
    recentLayout_ = new QGridLayout();
    recentLayout_->setAlignment(Qt::AlignCenter);
    recentSectionLayout->addLayout(recentLayout_);
    recentSectionLayout->addSpacing(24);
    recentSection_->setVisible(false);
    layout->addWidget(recentSection_);

    layout->addWidget(makeSectionHeader(tr("Open a File System")));

    layout->addSpacing(8);

    statusLabel_ = new QLabel(container);
    statusLabel_->setAlignment(Qt::AlignCenter);
    statusLabel_->setWordWrap(true);
    statusLabel_->setVisible(false);
    layout->addWidget(statusLabel_);

    layout->addSpacing(8);

    fsLayout_ = new QVBoxLayout();
    fsLayout_->setSpacing(16);
    layout->addLayout(fsLayout_);

    layout->addStretch();

    scrollArea->setWidget(container);
    outerLayout->addWidget(scrollArea);
}

void WelcomeWidget::populate(const std::vector<VolumeInfo> &volumes, const std::vector<DriveInfo> &drives) {
    clearLayout(fsLayout_);

    const bool grouped =
        std::any_of(volumes.begin(), volumes.end(), [](const VolumeInfo &volume) { return !volume.drivePath.empty(); });
    if (grouped) {
        for (const auto &drive : drives) {
            addFileSystemSection(driveTitle(drive), volumes, [&drive](const VolumeInfo &volume) {
                return volume.drivePath == drive.devicePath;
            });
        }
        addFileSystemSection(tr("Other File Systems"), volumes, [](const VolumeInfo &volume) {
            return volume.drivePath.empty() && volume.kind != FileSystemType::Network;
        });
        addFileSystemSection(tr("Network Locations"), volumes, [](const VolumeInfo &volume) {
            return volume.kind == FileSystemType::Network;
        });
    } else {
        addFileSystemSection({}, volumes, [](const VolumeInfo &) { return true; });
    }

    setBusy(busy_, busyStatus_);
}

void WelcomeWidget::addFileSystemSection(const QString &title,
                                         const std::vector<VolumeInfo> &volumes,
                                         const std::function<bool(const VolumeInfo &)> &belongs) {
    auto section = std::make_unique<QWidget>();
    section->setAccessibleName(title);
    auto *sectionLayout = new QVBoxLayout(section.get());
    sectionLayout->setContentsMargins(0, 0, 0, 0);
    if (!title.isEmpty()) {
        auto *heading = new QLabel(title);
        heading->setTextFormat(Qt::PlainText); // a drive reports its own model name
        heading->setAlignment(Qt::AlignCenter);
        QFont headingFont = heading->font();
        headingFont.setPointSize(11);
        heading->setFont(headingFont);
        sectionLayout->addWidget(heading);
    }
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

    for (const auto &volume : volumes) {
        if (volume.kind != FileSystemType::Real && volume.kind != FileSystemType::Network) {
            continue;
        }
        if (!belongs(volume)) continue;

        auto *btn = new FileSystemButton(volume);
        btn->setFont(fsFont);

        if (volume.mounted) {
            const QString mountPoint = QString::fromStdString(volume.mountPoint);
            connect(btn, &QPushButton::clicked, this, [this, mountPoint]() { emit scanRequested(mountPoint); });
        } else {
            const QString devicePath = QString::fromStdString(volume.devicePath);
            connect(btn, &QPushButton::clicked, this, [this, devicePath]() { emit mountAndScanRequested(devicePath); });
        }

        grid->addWidget(btn, idx / kColumnCount, idx % kColumnCount);
        ++idx;
    }

    if (idx > 0) fsLayout_->addWidget(section.release());
}

void WelcomeWidget::refreshRecentDirectories() {
    clearLayout(recentLayout_);

    AppSettings settings;
    const QStringList paths = recentDirectories(settings);

    QFont buttonFont = font();
    buttonFont.setPointSize(10);
    const QFontMetrics metrics(buttonFont);
    const QIcon icon = themedIcon(this, QStringLiteral("folder-symbolic"), QStyle::SP_DirIcon);

    for (qsizetype i = 0; i < paths.size(); ++i) {
        const QString &path = paths[i];
        // The folder name, then its path ("/" is never listed, so every entry has a name).
        const QString name = QFileInfo(path).fileName(); // string only, no file system access
        const QString text = name + QLatin1Char('\n') + metrics.elidedText(path, Qt::ElideMiddle, kRecentPathWidth);
        auto *btn = new QPushButton(escapeMnemonics(text));
        btn->setFont(buttonFont);
        btn->setIcon(icon);
        btn->setIconSize(QSize(24, 24));
        btn->setMinimumHeight(56);
        btn->setMinimumWidth(220);
        btn->setToolTip(path);
        btn->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(btn, &QPushButton::clicked, this, [this, path]() { openRecentDirectory(path); });
        connect(btn, &QWidget::customContextMenuRequested, this, [this, btn, path](const QPoint &pos) {
            showRecentDirectoryMenu(path, btn->mapToGlobal(pos));
        });

        const int idx = static_cast<int>(i);
        recentLayout_->addWidget(btn, idx / kRecentColumnCount, idx % kRecentColumnCount);
    }

    recentSection_->setVisible(!paths.isEmpty());
    setBusy(busy_, busyStatus_);
}

void WelcomeWidget::openRecentDirectory(const QString &path) {
    if (QFileInfo(path).isDir()) {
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
    QPushButton *removeButton = box.addButton(tr("Remove from List"), QMessageBox::DestructiveRole);
    QPushButton *keepButton = box.addButton(tr("Keep"), QMessageBox::RejectRole);
    box.setDefaultButton(removeButton);
    box.setEscapeButton(keepButton);
    box.exec();
    if (box.clickedButton() != removeButton) return;

    AppSettings settings;
    removeRecentDirectory(settings, path);
    // We are inside the clicked button's signal, and refreshing deletes that button.
    QMetaObject::invokeMethod(this, &WelcomeWidget::refreshRecentDirectories, Qt::QueuedConnection);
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
    // We are inside the button's context menu signal, and refreshing deletes that button.
    QMetaObject::invokeMethod(this, &WelcomeWidget::refreshRecentDirectories, Qt::QueuedConnection);
}

void WelcomeWidget::setBusy(bool busy, const QString &status) {
    busy_ = busy;
    busyStatus_ = status;

    statusLabel_->setText(status);
    statusLabel_->setVisible(busy_ && !busyStatus_.isEmpty());

    for (auto *button : findChildren<QPushButton *>())
        button->setEnabled(!busy_);
    if (!savedScanButton_->toolTip().isEmpty()) savedScanButton_->setEnabled(false);
}

void WelcomeWidget::setOpenSavedScanBlocked(const QString &reason) {
    savedScanButton_->setToolTip(reason);
    savedScanButton_->setEnabled(!busy_ && reason.isEmpty());
}

} // namespace ldirstat
