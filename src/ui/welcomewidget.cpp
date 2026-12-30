#include "welcomewidget.h"
#include "appsettings.h"
#include "capacityformat.h"
#include "filesystem.h"
#include "iconutil.h"
#include "recentdirectories.h"

#include <QAccessible>
#include <QContextMenuEvent>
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
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QStyle>
#include <QStyleOptionButton>
#include <QStyleOptionMenuItem>
#include <QStylePainter>
#include <QTextLayout>
#include <QTextOption>
#include <QToolTip>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <set>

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

// A '&' in a button text marks a mnemonic; a folder name such as "R&D" must show the '&' itself.
QString escapeMnemonics(QString text) {
    return text.replace(QLatin1Char('&'), QStringLiteral("&&"));
}

// Compare complete components across the whole history, including entries in More.
QString recentLabel(const QString &path, const QStringList &paths) {
    auto slash = path.lastIndexOf('/');
    while (slash >= 0) {
        const auto suffix = QStringView(path).sliced(slash);
        const auto matches = [&](const QString &other) {
            return other != path && other.endsWith(suffix);
        };
        if (std::none_of(paths.begin(), paths.end(), matches)) return path.mid(slash + 1);
        if (slash == 0) break;
        slash = path.lastIndexOf('/', slash - 1);
    }
    return path;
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

QString menuLabel(const QString &label, const QFontMetrics &metrics, int width) {
    const auto slash = label.indexOf('/');
    if (slash <= 0 || metrics.horizontalAdvance(label) <= width) return metrics.elidedText(label, Qt::ElideMiddle, width);

    // The first component distinguishes same-named folders. Keep both ends of it
    // even when a long common suffix would otherwise hide the difference.
    const auto parent = metrics.elidedText(label.left(slash), Qt::ElideMiddle, width / 2);
    return parent + metrics.elidedText(label.mid(slash), Qt::ElideMiddle, width - metrics.horizontalAdvance(parent));
}

QStringList menuLabels(const QStringList &labels, const QFontMetrics &metrics, int width) {
    QStringList shortened;
    for (const auto &label : labels)
        shortened.append(menuLabel(label, metrics, width));

    // For labels that still look alike, keep the first difference from each peer.
    // Compare the original shortened labels so both sides of a collision are updated.
    QStringList result = shortened;
    for (qsizetype i = 0; i < labels.size(); ++i) {
        const auto &label = labels.at(i);
        std::set<qsizetype, std::greater<>> differences;
        for (qsizetype j = 0; j < labels.size(); ++j) {
            if (i == j || shortened.at(i) != shortened.at(j)) continue;
            const auto &other = labels.at(j);
            const auto mismatch = std::mismatch(label.begin(), label.end(), other.begin(), other.end());
            qsizetype offset = mismatch.first - label.begin();
            if (offset > 0 && label.at(offset - 1).isHighSurrogate()) --offset;
            differences.insert(offset);
        }
        if (differences.empty()) continue;

        // Each piece starts at a distinguishing character. Shorten its middle,
        // then use any remaining room for context from the common prefix.
        const int pieceWidth = width * 3 / 4 / static_cast<int>(differences.size());
        QString text;
        auto end = label.size();
        for (auto start : differences) {
            text.prepend(metrics.elidedText(label.sliced(start, end - start), Qt::ElideMiddle, pieceWidth));
            end = start;
        }
        result[i] = metrics.elidedText(label.left(end), Qt::ElideLeft, width - metrics.horizontalAdvance(text)) + text;
    }
    return result;
}

// Qt uses QAction::text() as the accessible name of a menu item. Leave the
// full path there and use its short label only for sizing and painting.
class RecentMenu final : public QMenu {
public:
    using QMenu::QMenu;

protected:
    void initStyleOption(QStyleOptionMenuItem *option, const QAction *action) const override {
        QMenu::initStyleOption(option, action);
        option->text = escapeMnemonics(action->iconText());
    }
};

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

class WelcomeWidget::RecentRow final : public QWidget {
public:
    RecentRow(WelcomeWidget *welcome, QScrollArea *scroll, QWidget *parent)
        : QWidget(parent),
          welcome_(welcome),
          scroll_(scroll) {
        // The visible buttons must not increase the minimum width of the page.
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setMinimumWidth(1);
        auto *row = new QHBoxLayout(this);
        row->setAlignment(Qt::AlignHCenter);
        label_ = new QLabel(WelcomeWidget::tr("Recent"), this);
        row->addWidget(label_);
        const auto icon = themedIcon(this, QStringLiteral("folder-symbolic"), QStyle::SP_DirIcon);
        // Keep the tab order stable even when history is refreshed after the filesystems.
        for (qsizetype i = 0; i < kMaxRecentDirectories; ++i) {
            auto *button = new QPushButton(icon, {}, this);
            button->installEventFilter(this);
            connect(button, &QPushButton::clicked, this, [this, i] {
                if (i < visibleCount_) welcome_->openRecentDirectory(paths_.value(i));
            });
            row->addWidget(button);
            buttons_.append(button);
            button->hide();
        }
        more_ = new QPushButton(WelcomeWidget::tr("More"), this);
        more_->setAccessibleName(WelcomeWidget::tr("More recent directories"));
        more_->installEventFilter(this);
        row->addWidget(more_);
        menu_ = new RecentMenu(more_);
        menu_->setAttribute(Qt::WA_WindowPropagation);
        menu_->setToolTipsVisible(true);
        menu_->installEventFilter(this);
        more_->setMenu(menu_);
        connect(menu_, &QMenu::triggered, this, [this](QAction *action) {
            if (isEnabled()) welcome_->openRecentDirectory(action->data().toString());
        });
        connect(menu_, &QMenu::hovered, this, [this](QAction *action) { focusPath_ = action->data().toString(); });
        connect(menu_, &QMenu::aboutToShow, this, [this] {
            for (auto *action : menu_->actions()) {
                if (action->data().toString() == focusPath_) menu_->setActiveAction(action);
            }
        });
        scroll_->viewport()->installEventFilter(this);
        hide();
    }

    void setPaths(const QStringList &paths) {
        if (paths == paths_) return;
        menu_->close();
        const auto previousCount = paths_.size();
        paths_ = paths;
        focusPath_.clear();
        for (qsizetype i = 0; i < std::max(previousCount, paths_.size()); ++i) {
            const auto path = paths_.value(i);
            auto *button = buttons_.at(i);
            const auto label = singleLinePath(recentLabel(path, paths_));
            button->setText(escapeMnemonics(label));
            button->setAccessibleName(label);
            button->setAccessibleDescription(path);
            button->setToolTip(singleLinePath(path));
        }
        reflow(true);
        setVisible(!paths_.isEmpty());
    }

    QString nextPath(const QString &path) const {
        const auto index = paths_.indexOf(path);
        if (index < 0) return {};
        if (index > 0 && index + 1 == paths_.size()) return paths_.at(index - 1);
        return paths_.value(index + 1);
    }

    void focusEntry(const QString &path) {
        const auto index = paths_.indexOf(path);
        auto *target = welcome_->homeButton_;
        if (index >= 0 && index < visibleCount_) {
            target = buttons_.at(index);
        } else if (visibleCount_ < paths_.size()) {
            focusPath_ = path;
            target = more_;
        }
        layout()->activate();
        target->setFocus(Qt::OtherFocusReason);
        scroll_->ensureWidgetVisible(target, 0, 50);
    }

protected:
    void resizeEvent(QResizeEvent *event) override {
        QWidget::resizeEvent(event);
        reflow();
    }

    void changeEvent(QEvent *event) override {
        QWidget::changeEvent(event);
        if (event->type() == QEvent::EnabledChange && !isEnabled()) menu_->close();
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) reflow(true);
    }

    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watched == scroll_->viewport()) {
            if (event->type() == QEvent::Resize) reflow();
            return false;
        }
        auto *button = qobject_cast<QPushButton *>(watched);
        // A refresh can give a focused button a new path without another FocusIn.
        if (button && button != more_
            && (event->type() == QEvent::FocusIn || (event->type() == QEvent::ToolTipChange && button->hasFocus()))) {
            // Qt dismisses existing tooltips while changing focus. Read the current path afterwards.
            QMetaObject::invokeMethod(button, [button] {
                if (button->hasFocus() && button->isVisible())
                    QToolTip::showText(button->mapToGlobal(button->rect().bottomLeft()), button->toolTip(), button);
            }, Qt::QueuedConnection);
        }
        if (event->type() == QEvent::KeyPress) {
            const auto *key = static_cast<QKeyEvent *>(event);
            if (button && (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter)) {
                if (!key->isAutoRepeat()) button->click();
                return true;
            }
            if (key->key() == Qt::Key_Menu || (key->key() == Qt::Key_F10 && key->modifiers() == Qt::ShiftModifier)) {
                contextMenu(button, {});
                return true;
            }
        }
        if (event->type() == QEvent::ContextMenu) {
            const auto *context = static_cast<QContextMenuEvent *>(event);
            if (context->reason() == QContextMenuEvent::Keyboard)
                contextMenu(button, {});
            else
                contextMenu(button, context->pos());
            return true;
        }
        if (watched == menu_ && event->type() == QEvent::MouseButtonRelease) {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() == Qt::RightButton) {
                contextMenu(nullptr, mouse->pos());
                return true;
            }
        }
        if (watched == menu_ && event->type() == QEvent::KeyRelease && menu_->isVisible() && menu_->activeAction()) {
            auto *action = menu_->activeAction();
            QToolTip::showText(menu_->mapToGlobal(menu_->actionGeometry(action).bottomLeft()), action->toolTip(), menu_);
        }
        return false;
    }

private:
    void contextMenu(QPushButton *button, std::optional<QPoint> pos) {
        if (button == more_ || !isEnabled()) return;
        if (button) {
            const auto global = button->mapToGlobal(pos.value_or(button->rect().center()));
            welcome_->showRecentDirectoryMenu(paths_.value(buttons_.indexOf(button)), global);
            return;
        }
        auto *action = pos ? menu_->actionAt(*pos) : menu_->activeAction();
        if (!action) return;
        const QString path = action->data().toString();
        const auto global = menu_->mapToGlobal(pos.value_or(menu_->actionGeometry(action).center()));
        menu_->close();
        welcome_->showRecentDirectoryMenu(path, global);
    }

    qsizetype fittingCount(int width) const {
        const int gap = layout()->spacing();
        int remaining = width - label_->sizeHint().width();
        qsizetype count = 0;
        for (; count < paths_.size(); ++count) {
            const int needed = gap + buttons_.at(count)->sizeHint().width();
            if (needed > remaining) break;
            remaining -= needed;
        }
        if (count < paths_.size()) {
            while (count > 0 && remaining < gap + more_->sizeHint().width())
                remaining += gap + buttons_.at(--count)->sizeHint().width();
        }
        return count;
    }

    void reflow(bool refresh = false) {
        const auto margins = parentWidget()->layout()->contentsMargins();
        const int available = std::min(width(), scroll_->viewport()->width() - margins.left() - margins.right());
        // Center in the visible width even when other sections make the page wider.
        layout()->setContentsMargins(0, 0, width() - available, 24);
        const auto count = fittingCount(available);
        label_->setVisible(count > 0
                           || label_->sizeHint().width() + layout()->spacing() + more_->sizeHint().width() <= available);
        if (!refresh && count == visibleCount_) return;

        QString focused;
        if (menu_->isVisible() && menu_->activeAction())
            focused = menu_->activeAction()->data().toString();
        else if (menu_->isVisible() || more_->hasFocus())
            focused = focusPath_.isEmpty() ? paths_.value(visibleCount_) : focusPath_;
        else if (auto *button = qobject_cast<QPushButton *>(focusWidget()); button && button->hasFocus())
            focused = paths_.value(buttons_.indexOf(button));

        menu_->close();
        menu_->clear();
        visibleCount_ = count;
        for (qsizetype i = 0; i < buttons_.size(); ++i)
            buttons_.at(i)->setVisible(i < count);

        QStringList labels;
        for (qsizetype i = count; i < paths_.size(); ++i)
            labels.append(buttons_.at(i)->accessibleName());
        const auto texts = menuLabels(labels, menu_->fontMetrics(), screen()->availableGeometry().width() * 3 / 4);
        for (qsizetype i = count; i < paths_.size(); ++i) {
            const auto *button = buttons_.at(i);
            auto *action = menu_->addAction(escapeMnemonics(button->toolTip()));
            action->setIconText(texts.at(i - count));
            action->setData(paths_.at(i));
            action->setToolTip(button->toolTip());
        }
        more_->setVisible(count < paths_.size());
        if (!focused.isEmpty()) focusEntry(focused);
    }

    WelcomeWidget *welcome_;
    QScrollArea *scroll_;
    QLabel *label_;
    QList<QPushButton *> buttons_;
    QPushButton *more_;
    QMenu *menu_;
    QStringList paths_;
    QString focusPath_;
    qsizetype visibleCount_ = 0;
};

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
        btn->setMinimumWidth(180);
        connect(btn, &QPushButton::clicked, this, [this, btn] { setInitiator(btn); });
        return btn;
    };

    homeButton_ = makeButton(tr("Open Home"), QStringLiteral("go-home-symbolic"), QStyle::SP_DirHomeIcon);
    connect(homeButton_, &QPushButton::clicked, this, [this]() { emit scanRequested(QDir::homePath()); });
    actionRow->addWidget(homeButton_);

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

    recentRow_ = new RecentRow(this, scrollArea_, container);
    layout->addWidget(recentRow_);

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
        connect(btn, &QPushButton::clicked, this, [this, btn] { setInitiator(btn); });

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
    AppSettings settings;
    recentRow_->setPaths(recentDirectories(settings));
    setBusy(busy_, busyStatus_);
}

void WelcomeWidget::openRecentDirectory(const QString &path) {
    if (QFileInfo(path).isDir()) {
        setInitiator(nullptr, path);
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
    refreshAfterRemoval(path);
}

void WelcomeWidget::showRecentDirectoryMenu(const QString &path, const QPoint &globalPos) {
    QMenu menu(this);
    const QAction *removeAction = menu.addAction(tr("Remove from Recent Directories"));
    const QAction *clearAction = menu.addAction(tr("Clear Recent Directories"));
    const QAction *chosen = menu.exec(globalPos);
    if (!chosen) return;

    AppSettings settings;
    if (chosen == removeAction) {
        removeRecentDirectory(settings, path);
        refreshAfterRemoval(path);
    } else if (chosen == clearAction) {
        clearRecentDirectories(settings);
        refreshAfterRemoval({});
    }
}

void WelcomeWidget::refreshAfterRemoval(const QString &path) {
    // Let the menu or button finish handling input before changing its contents and focus.
    QMetaObject::invokeMethod(this, [this, next = recentRow_->nextPath(path)] {
        refreshRecentDirectories();
        recentRow_->focusEntry(next);
    }, Qt::QueuedConnection);
}

void WelcomeWidget::setInitiator(QPushButton *button, const QString &recentPath) {
    initiator_ = button;
    recentInitiator_ = recentPath;
}

void WelcomeWidget::focusInitiator() {
    if (!recentInitiator_.isEmpty()) {
        recentRow_->focusEntry(recentInitiator_);
        return;
    }
    auto *target = initiator_ ? initiator_.data() : homeButton_;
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

    recentRow_->setEnabled(!busy_);
    for (auto *button : findChildren<QPushButton *>())
        button->setEnabled(!busy_);
    if (!savedScanButton_->toolTip().isEmpty()) savedScanButton_->setEnabled(false);
}

void WelcomeWidget::setOpenSavedScanBlocked(const QString &reason) {
    savedScanButton_->setToolTip(reason);
    savedScanButton_->setEnabled(!busy_ && reason.isEmpty());
}

} // namespace ldirstat
