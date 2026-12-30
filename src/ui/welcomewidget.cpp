#include "welcomewidget.h"
#include "appsettings.h"
#include "capacityformat.h"
#include "filesystem.h"
#include "iconutil.h"
#include "recentdirectories.h"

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
#include <QStyle>
#include <QStyleOptionButton>
#include <QStylePainter>
#include <QTextLayout>
#include <QTextOption>
#include <QToolTip>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>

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
        : device_(QString::fromStdString(volume.devicePath)),
          mountPoint_(QString::fromStdString(volume.mountPoint)),
          capacity_(volumeCapacity(volume)) {
        QString state = volume.mounted ? mountPoint_ : WelcomeWidget::tr("Not mounted");
        if (!volume.mounted && volume.readOnly) state += WelcomeWidget::tr(" (read-only)");
        const auto title = volumeTitle(volume);
        details_ = QStringLiteral("%1\n%2\n%3").arg(title, device_, state);
        setAccessibleName(title + ' ' + device_);
        setAccessibleDescription(volume.mounted
                                     ? WelcomeWidget::tr("Scan %1. %2").arg(mountPoint_, capacity_.text)
                                     : WelcomeWidget::tr("Mount and scan %1. %2. %3").arg(device_, state, capacity_.text));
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
        connect(btn, &QPushButton::clicked, this, [this, btn] { initiator_ = btn; });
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
    const auto *previous = dynamic_cast<const FileSystemButton *>(initiator_.data());
    const QString device = previous ? previous->device() : QString();
    const QString mountPoint = previous ? previous->mountPoint() : QString();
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

    if (!device.isEmpty()) {
        for (auto *button : findChildren<QPushButton *>()) {
            const auto *entry = dynamic_cast<const FileSystemButton *>(button);
            if (!entry || entry->device() != device) continue;
            // A share can be mounted twice, so prefer the same mount point. Mounting a device changes it.
            if (!initiator_ || entry->mountPoint() == mountPoint) initiator_ = button;
        }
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
        connect(btn, &QPushButton::clicked, this, [this, btn] { initiator_ = btn; });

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
        initiator_ = recentsButton_;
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
    auto *target = initiator_ && initiator_->isEnabled() ? initiator_.data() : homeButton_;
    target->setFocus(Qt::OtherFocusReason);
    // Refreshed entries are shown and laid out later. Finish that first, or the scroll range is still the old one.
    QMetaObject::invokeMethod(target, [this, target] {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
        scrollArea_->ensureWidgetVisible(target, 0, 50);
    }, Qt::QueuedConnection);
}

void WelcomeWidget::setBusy(bool busy, const QString &status) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    // The refresh repeats the status.
    if (!status.isEmpty() && status != busyStatus_) {
        QAccessibleAnnouncementEvent event(statusLabel_, status);
        QAccessible::updateAccessibility(&event);
    }
#endif
    busy_ = busy;
    busyStatus_ = status;

    statusLabel_->setText(status);
    statusLabel_->setVisible(busy_ && !busyStatus_.isEmpty());

    if (busy_) recentsButton_->menu()->close();
    for (auto *button : findChildren<QPushButton *>())
        button->setEnabled(!busy_);
    if (recentsButton_->menu()->isEmpty()) recentsButton_->setEnabled(false);
    if (!savedScanButton_->toolTip().isEmpty()) savedScanButton_->setEnabled(false);
}

void WelcomeWidget::setOpenSavedScanBlocked(const QString &reason) {
    savedScanButton_->setToolTip(reason);
    savedScanButton_->setEnabled(!busy_ && reason.isEmpty());
}

} // namespace ldirstat
