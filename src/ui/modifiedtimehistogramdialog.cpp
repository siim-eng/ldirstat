#include "modifiedtimehistogramdialog.h"

#include "entrytooltip.h"
#include "iconutil.h"
#include "modifiedtimehistogram.h"
#include "rangeslider.h"

#include <QComboBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QSignalBlocker>
#include <QStringList>
#include <QTimeZone>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace ldirstat {

namespace {

enum class HistogramMetricMode : uint8_t {
    FileCount,
    TotalFileSize,
};

QString formatHistogramSize(uint64_t bytes) {
    auto formatUnit = [](double value, const char *suffix) {
        if (value < 10.0) return QString::number(value, 'f', 1) + ' ' + suffix;
        return QString::number(static_cast<uint64_t>(value)) + ' ' + suffix;
    };

    if (bytes < 1024) return QString::number(bytes) + " B";

    const double kb = bytes / 1024.0;
    if (kb < 1024.0) return formatUnit(kb, "KB");

    const double mb = bytes / (1024.0 * 1024.0);
    if (mb < 1024.0) return formatUnit(mb, "MB");

    const double gb = bytes / (1024.0 * 1024.0 * 1024.0);
    return formatUnit(gb, "GB");
}

QString formatHistogramMinutes(uint32_t minutes) {
    const qint64 seconds = static_cast<qint64>(minutes) * 60;
    return QDateTime::fromSecsSinceEpoch(seconds, QTimeZone::systemTimeZone()).toString(QStringLiteral("yyyy-MM-dd HH:mm"));
}

QString formatHistogramDate(uint32_t minutes) {
    const qint64 seconds = static_cast<qint64>(minutes) * 60;
    return QDateTime::fromSecsSinceEpoch(seconds, QTimeZone::systemTimeZone()).toString(QStringLiteral("yyyy-MM-dd"));
}

uint32_t currentEpochMinutes() {
    const qint64 seconds = QDateTime::currentSecsSinceEpoch();
    if (seconds <= 0) return 0;
    return static_cast<uint32_t>(seconds / 60);
}

QDateTime dateTimeForMinutes(uint32_t minutes) {
    const qint64 seconds = static_cast<qint64>(minutes) * 60;
    return QDateTime::fromSecsSinceEpoch(seconds, QTimeZone::systemTimeZone());
}

uint32_t minutesForDateTime(const QDateTime &dateTime) {
    const qint64 seconds = dateTime.toSecsSinceEpoch();
    if (seconds <= 0) return 0;
    return static_cast<uint32_t>(seconds / 60);
}

uint32_t minutesForDate(const QDate &date) {
    return minutesForDateTime(QDateTime(date, QTime(0, 0), QTimeZone::systemTimeZone()));
}

QDate dateForMinutes(uint32_t minutes) {
    return dateTimeForMinutes(minutes).date();
}

uint32_t defaultLowerMinutes(const ModifiedTimeHistogramBounds &bounds, uint32_t maximumMinutes) {
    if (!bounds.hasKnownFiles) return maximumMinutes;

    const QDate maximumDate = dateForMinutes(maximumMinutes);
    const QDate fiveYearsBack = maximumDate.addYears(-5);
    const uint32_t fiveYearsBackMinutes = minutesForDate(fiveYearsBack);
    return std::max(bounds.earliestMinutes, std::min(fiveYearsBackMinutes, maximumMinutes));
}

QString formatPrimaryMetric(const ModifiedTimeHistogramBin &bin, HistogramMetricMode mode) {
    if (mode == HistogramMetricMode::FileCount) return QObject::tr("%1 files").arg(bin.fileCount);
    return formatHistogramSize(bin.totalSize);
}

QString formatBarMetricLabel(const ModifiedTimeHistogramBin &bin, HistogramMetricMode mode) {
    if (mode == HistogramMetricMode::FileCount) return QString::number(bin.fileCount);
    return formatHistogramSize(bin.totalSize);
}

QString formatBreakdownLine(const ModifiedTimeHistogramCategoryValue &value) {
    return QStringLiteral("%1: %2 files, %3")
        .arg(QString::fromUtf8(FileCategorizer::displayCategoryName(value.category)))
        .arg(value.count)
        .arg(formatHistogramSize(value.totalSize));
}

QString formatSelectedRange(uint32_t lowerMinutes, uint32_t upperMinutes) {
    return QStringLiteral("%1 - %2").arg(formatHistogramDate(lowerMinutes), formatHistogramDate(upperMinutes));
}

uint64_t metricValue(const ModifiedTimeHistogramBin &bin, HistogramMetricMode mode) {
    return mode == HistogramMetricMode::FileCount ? bin.fileCount : bin.totalSize;
}

uint64_t metricValue(const ModifiedTimeHistogramCategoryValue &value, HistogramMetricMode mode) {
    return mode == HistogramMetricMode::FileCount ? value.count : value.totalSize;
}

HistogramMetricMode metricModeForIndex(int index) {
    return index == 0 ? HistogramMetricMode::FileCount : HistogramMetricMode::TotalFileSize;
}

int sliderIntValue(uint32_t minutes) {
    return static_cast<int>(std::min<uint32_t>(minutes, static_cast<uint32_t>(std::numeric_limits<int>::max())));
}

struct HistogramBarSegment {
    FileCategory category = FileCategory::Unknown;
    uint64_t value = 0;
};

int separatorWidthForBar(int filledWidth, int segmentCount) {
    constexpr int kPreferredSeparatorWidth = 1;

    const int separatorCount = std::max(0, segmentCount - 1);
    if (filledWidth <= 0 || separatorCount == 0) return 0;

    int separatorWidth = kPreferredSeparatorWidth;
    while (separatorWidth > 0 && filledWidth - separatorWidth * separatorCount < segmentCount)
        --separatorWidth;
    return separatorWidth;
}

std::vector<int> distributeSegmentWidths(const std::vector<HistogramBarSegment> &segments,
                                         int availableWidth,
                                         uint64_t totalValue) {
    std::vector<int> widths(segments.size(), 0);
    if (segments.empty() || availableWidth <= 0 || totalValue == 0) return widths;

    int extraWidth = availableWidth;
    if (availableWidth >= static_cast<int>(segments.size())) {
        for (int &width : widths)
            width = 1;
        extraWidth -= static_cast<int>(segments.size());
    }

    if (extraWidth <= 0) return widths;

    int allocatedExtraWidth = 0;
    for (size_t i = 0; i + 1 < segments.size(); ++i) {
        const long double exactExtraWidth = static_cast<long double>(segments[i].value) * extraWidth / totalValue;
        const int wholeExtraWidth = static_cast<int>(exactExtraWidth);
        widths[i] += wholeExtraWidth;
        allocatedExtraWidth += wholeExtraWidth;
    }

    widths.back() += extraWidth - allocatedExtraWidth;

    return widths;
}

struct HistogramLayoutMetrics {
    int leftMargin = 0;
    int topMargin = 12;
    int rightMargin = 0;
    int labelWidth = 0;
    int delimiterGap = 10;
    int delimiterWidth = 0;
    int barX = 0;
    int barWidth = 0;
    int valueLabelX = 0;
    int valueLabelWidth = 0;
    int buttonX = 0;
    int buttonWidth = 0;
    int buttonHeight = 0;
    int rowHeight = 18;
    int rowPitch = 24;
    int cellHeight = 12;
};

class ModifiedTimeHistogramWidget : public QWidget {
public:
    explicit ModifiedTimeHistogramWidget(const ThemeColors &themeColors, QWidget *parent = nullptr)
        : QWidget(parent),
          themeColors_(themeColors) {
        setMouseTracking(true);

        const QIcon findIcon = themedIcon(this, QStringLiteral("edit-find-symbolic"), QStyle::SP_FileDialogContentsView);
        for (size_t i = 0; i < rowButtons_.size(); ++i) {
            auto *button = new QToolButton(this);
            button->setAutoRaise(true);
            button->setIcon(findIcon);
            button->setIconSize(QSize(14, 14));
            button->setEnabled(false);
            connect(button, &QToolButton::clicked, this, [this, i]() {
                const ModifiedTimeHistogramBin &bin = bins_[i];
                if (onBinFindRequested_ && bin.hasMinutes && bin.fileCount > 0) {
                    onBinFindRequested_(ModifiedTimeRange{bin.startMinutes, bin.endMinutes});
                }
            });
            rowButtons_[i] = button;
        }
        positionRowButtons();
        updateRowButtons();
    }

    void setOnBinFindRequested(std::function<void(ModifiedTimeRange)> callback) { onBinFindRequested_ = std::move(callback); }

    void setBins(const ModifiedTimeHistogram &bins) {
        bins_ = bins;
        updateRowButtons();
        update();
    }

    void setMetricMode(HistogramMetricMode mode) {
        if (metricMode_ == mode) return;
        metricMode_ = mode;
        update();
    }

    QSize minimumSizeHint() const override {
        const HistogramLayoutMetrics layout = computeLayoutMetrics();
        const int minHeight =
            std::max(620, layout.topMargin + static_cast<int>(kModifiedTimeHistogramBinCount) * layout.rowPitch + 8);
        return {720, minHeight};
    }

    QSize sizeHint() const override {
        const QSize minSize = minimumSizeHint();
        return {880, std::max(680, minSize.height())};
    }

protected:
    void paintEvent(QPaintEvent * /*event*/) override {
        QPainter painter(this);
        const QPalette widgetPalette = palette();
        const QColor background = widgetPalette.color(QPalette::Window);
        const QColor textColor = widgetPalette.color(QPalette::Text);
        painter.fillRect(rect(), background);
        painter.setPen(textColor);

        const QFontMetrics metrics(font());
        const HistogramLayoutMetrics layout = computeLayoutMetrics();

        std::array<QRect, kModifiedTimeHistogramBinCount> barRects{};
        uint64_t maxValue = 0;
        for (const ModifiedTimeHistogramBin &bin : bins_)
            maxValue = std::max(maxValue, metricValue(bin, metricMode_));

        for (size_t i = 0; i < bins_.size(); ++i) {
            const ModifiedTimeHistogramBin &bin = bins_[i];
            const int rowY = layout.topMargin + static_cast<int>(i) * layout.rowPitch;
            const int textBaseline = rowY + (layout.rowHeight + metrics.ascent() - metrics.descent()) / 2;
            const QString label = bin.hasMinutes ? formatHistogramMinutes(bin.startMinutes) : QStringLiteral("—");
            const QString valueLabel = formatBarMetricLabel(bin, metricMode_);

            painter.drawText(layout.leftMargin, textBaseline, label);
            painter.drawText(layout.leftMargin + layout.labelWidth + layout.delimiterGap, textBaseline, QStringLiteral("|"));
            if (!valueLabel.isEmpty()) painter.drawText(layout.valueLabelX, textBaseline, valueLabel);

            const uint64_t value = metricValue(bin, metricMode_);
            if (value == 0 || maxValue == 0 || layout.barWidth <= 0) continue;

            int filledWidth = static_cast<int>(std::lround(static_cast<long double>(value) * layout.barWidth / maxValue));
            filledWidth = std::clamp(filledWidth, 1, layout.barWidth);

            const int cellY = rowY + (layout.rowHeight - layout.cellHeight) / 2;
            std::vector<HistogramBarSegment> segments;
            segments.reserve(bin.categories.size());
            for (const ModifiedTimeHistogramCategoryValue &category : bin.categories) {
                const uint64_t categoryValue = metricValue(category, metricMode_);
                if (categoryValue == 0) continue;
                segments.push_back({category.category, categoryValue});
            }
            std::sort(segments.begin(), segments.end(), [](const HistogramBarSegment &lhs, const HistogramBarSegment &rhs) {
                if (lhs.value != rhs.value) return lhs.value > rhs.value;

                return QString::fromUtf8(FileCategorizer::displayCategoryName(lhs.category))
                       < QString::fromUtf8(FileCategorizer::displayCategoryName(rhs.category));
            });

            const int separatorWidth = separatorWidthForBar(filledWidth, static_cast<int>(segments.size()));
            const int separatorCount = std::max(0, static_cast<int>(segments.size()) - 1);
            const int contentWidth = std::max(0, filledWidth - separatorWidth * separatorCount);
            const std::vector<int> segmentWidths = distributeSegmentWidths(segments, contentWidth, value);

            int segmentX = layout.barX;
            for (size_t segmentIndex = 0; segmentIndex < segments.size(); ++segmentIndex) {
                const int segmentWidth = segmentWidths[segmentIndex];
                if (segmentWidth > 0) {
                    painter.fillRect(QRect(segmentX, cellY, segmentWidth, layout.cellHeight),
                                     themeColors_.colorForFileCategory(segments[segmentIndex].category));
                    segmentX += segmentWidth;
                }

                if (segmentIndex + 1 < segments.size() && separatorWidth > 0) {
                    painter.fillRect(QRect(segmentX, cellY, separatorWidth, layout.cellHeight), background);
                    segmentX += separatorWidth;
                }
            }

            barRects[i] = QRect(layout.barX, cellY, filledWidth, layout.cellHeight);
        }

        barRects_ = barRects;
    }

    void resizeEvent(QResizeEvent *event) override {
        QWidget::resizeEvent(event);
        positionRowButtons();
    }

    void changeEvent(QEvent *event) override {
        QWidget::changeEvent(event);
        if (event->type() == QEvent::StyleChange || event->type() == QEvent::PaletteChange) {
            const QIcon findIcon = themedIcon(this, QStringLiteral("edit-find-symbolic"), QStyle::SP_FileDialogContentsView);
            for (QToolButton *button : rowButtons_)
                button->setIcon(findIcon);
        }
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) {
            updateGeometry();
            positionRowButtons();
        }
    }

    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (auto *button = qobject_cast<QToolButton *>(focusWidget());
                button && std::find(rowButtons_.begin(), rowButtons_.end(), button) != rowButtons_.end()) {
                button->click();
                event->accept();
                return;
            }
        }
        QWidget::keyPressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent *event) override {
        const int binIndex = hitTest(event->pos());
        if (binIndex < 0) {
            hoveredBinIndex_ = -1;
            QToolTip::hideText();
            return;
        }

        if (hoveredBinIndex_ == binIndex && QToolTip::isVisible()) return;
        hoveredBinIndex_ = binIndex;
        QToolTip::showText(event->globalPosition().toPoint(), tooltipForBin(static_cast<size_t>(binIndex)), this);
    }

    void leaveEvent(QEvent *event) override {
        hoveredBinIndex_ = -1;
        QToolTip::hideText();
        QWidget::leaveEvent(event);
    }

private:
    HistogramLayoutMetrics computeLayoutMetrics() const {
        constexpr int kButtonGap = 8;

        const QFontMetrics metrics(font());
        const QSize buttonHint = rowButtons_.front() ? rowButtons_.front()->sizeHint() : QSize(22, 20);

        HistogramLayoutMetrics layout;
        layout.labelWidth = metrics.horizontalAdvance(QStringLiteral("0000-00-00 00:00"));
        layout.delimiterWidth = metrics.horizontalAdvance(QStringLiteral("|"));
        layout.rowHeight = std::max(18, metrics.height());
        layout.rowPitch = std::max(24, layout.rowHeight + 6);
        layout.buttonWidth = std::max(22, buttonHint.width());
        layout.buttonHeight = std::min(layout.rowPitch, std::max(20, buttonHint.height()));

        for (const ModifiedTimeHistogramBin &bin : bins_) {
            layout.valueLabelWidth =
                std::max(layout.valueLabelWidth, metrics.horizontalAdvance(formatBarMetricLabel(bin, metricMode_)));
        }
        const int valueLabelGap = layout.valueLabelWidth > 0 ? 10 : 0;
        layout.barX = layout.leftMargin + layout.labelWidth + layout.delimiterGap + layout.delimiterWidth + 8;
        layout.buttonX = std::max(layout.barX, width() - layout.rightMargin - layout.buttonWidth);
        layout.valueLabelX = std::max(layout.barX, layout.buttonX - kButtonGap - layout.valueLabelWidth);
        layout.barWidth = std::max(0, layout.valueLabelX - valueLabelGap - layout.barX);
        return layout;
    }

    void positionRowButtons() {
        const HistogramLayoutMetrics layout = computeLayoutMetrics();
        for (size_t i = 0; i < rowButtons_.size(); ++i) {
            const int rowY = layout.topMargin + static_cast<int>(i) * layout.rowPitch;
            const int buttonY = rowY + (layout.rowHeight - layout.buttonHeight) / 2;
            rowButtons_[i]->setGeometry(layout.buttonX, buttonY, layout.buttonWidth, layout.buttonHeight);
        }
    }

    void updateRowButtons() {
        for (size_t i = 0; i < rowButtons_.size(); ++i) {
            const ModifiedTimeHistogramBin &bin = bins_[i];
            QToolButton *button = rowButtons_[i];
            const bool actionable = bin.hasMinutes && bin.fileCount > 0;
            button->setEnabled(actionable);

            if (actionable) {
                const QString from = formatHistogramMinutes(bin.startMinutes);
                const QString through = formatHistogramMinutes(bin.endMinutes);
                const QString files = bin.fileCount == 1 ? QObject::tr("1 file") : QObject::tr("%1 files").arg(bin.fileCount);
                button->setToolTip(QObject::tr("Find %1 modified %2 – %3").arg(files, from, through));
                button->setAccessibleName(QObject::tr("Find files modified %1 – %2").arg(from, through));
            } else if (bin.hasMinutes) {
                const QString from = formatHistogramMinutes(bin.startMinutes);
                const QString through = formatHistogramMinutes(bin.endMinutes);
                button->setToolTip(QObject::tr("No files in this bin (%1 – %2)").arg(from, through));
                button->setAccessibleName(QObject::tr("No files modified %1 – %2").arg(from, through));
            } else {
                button->setToolTip(QObject::tr("No minutes in this bin"));
                button->setAccessibleName(QObject::tr("Empty bin"));
            }
        }
    }

    int hitTest(const QPoint &pos) const {
        for (size_t i = 0; i < barRects_.size(); ++i) {
            if (barRects_[i].isValid() && barRects_[i].contains(pos)) return static_cast<int>(i);
        }
        return -1;
    }

    QString tooltipForBin(size_t index) const {
        const ModifiedTimeHistogramBin &bin = bins_[index];
        if (!bin.hasMinutes) return {};

        QStringList lines;
        lines << QStringLiteral("%1 - %2").arg(formatHistogramMinutes(bin.startMinutes), formatHistogramMinutes(bin.endMinutes));
        lines << formatPrimaryMetric(bin, metricMode_);

        std::vector<ModifiedTimeHistogramCategoryValue> categories;
        categories.reserve(bin.categories.size());
        for (const ModifiedTimeHistogramCategoryValue &category : bin.categories) {
            if (category.count == 0 && category.totalSize == 0) continue;
            categories.push_back(category);
        }

        std::sort(categories.begin(),
                  categories.end(),
                  [this](const ModifiedTimeHistogramCategoryValue &lhs, const ModifiedTimeHistogramCategoryValue &rhs) {
            const uint64_t lhsValue = metricValue(lhs, metricMode_);
            const uint64_t rhsValue = metricValue(rhs, metricMode_);
            if (lhsValue != rhsValue) return lhsValue > rhsValue;

            return QString::fromUtf8(FileCategorizer::displayCategoryName(lhs.category))
                   < QString::fromUtf8(FileCategorizer::displayCategoryName(rhs.category));
        });

        for (const ModifiedTimeHistogramCategoryValue &category : categories)
            lines << formatBreakdownLine(category);

        return lines.join('\n');
    }

    ModifiedTimeHistogram bins_{};
    std::array<QRect, kModifiedTimeHistogramBinCount> barRects_{};
    std::array<QToolButton *, kModifiedTimeHistogramBinCount> rowButtons_{};
    std::function<void(ModifiedTimeRange)> onBinFindRequested_;
    HistogramMetricMode metricMode_ = HistogramMetricMode::FileCount;
    int hoveredBinIndex_ = -1;
    ThemeColors themeColors_;
};

struct HistogramDialogState {
    ModifiedTimeHistogramBuilder builder;
    ModifiedTimeHistogramBounds bounds;
    uint32_t availableMinimumMinutes = 0;
    uint32_t availableMaximumMinutes = 0;
    uint32_t pendingLowerMinutes = 0;
    uint32_t pendingUpperMinutes = 0;
    uint32_t appliedLowerMinutes = 0;
    uint32_t appliedUpperMinutes = 0;

    explicit HistogramDialogState(const DirEntryStore &store)
        : builder(store) {}
};

struct HistogramDialogWidgets {
    QLabel *summaryLabel = nullptr;
    RangeSlider *rangeSlider = nullptr;
    QLabel *selectedRangeLabel = nullptr;
    QComboBox *metricCombo = nullptr;
    ModifiedTimeHistogramWidget *histogramWidget = nullptr;
    QTimer *debounceTimer = nullptr;
};

std::shared_ptr<HistogramDialogState> createHistogramDialogState(const DirEntryStore &store, EntryRef dirRef) {
    auto state = std::make_shared<HistogramDialogState>(store);
    state->bounds = state->builder.bounds(dirRef);
    state->availableMaximumMinutes = currentEpochMinutes();
    if (state->availableMaximumMinutes == 0) {
        state->availableMaximumMinutes = state->bounds.hasKnownFiles ? state->bounds.latestMinutes : 0;
    }

    state->availableMinimumMinutes = state->bounds.hasKnownFiles
                                         ? std::min(state->bounds.earliestMinutes, state->availableMaximumMinutes)
                                         : state->availableMaximumMinutes;
    state->pendingLowerMinutes = defaultLowerMinutes(state->bounds, state->availableMaximumMinutes);
    state->pendingUpperMinutes = state->availableMaximumMinutes;
    state->appliedLowerMinutes = state->pendingLowerMinutes;
    state->appliedUpperMinutes = state->pendingUpperMinutes;
    return state;
}

void configureDialogShell(ModifiedTimeHistogramDialog *dialog, const QString &directoryPath) {
    dialog->setWindowTitle(QObject::tr("Modified Time Histogram - %1").arg(directoryPath));
    dialog->resize(980, 760);
}

QLabel *createDialogPathLabel(const QString &directoryPath, QWidget *parent) {
    auto *pathLabel = new QLabel(directoryPath, parent);
    pathLabel->setTextFormat(Qt::PlainText);
    pathLabel->setWordWrap(true);
    pathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return pathLabel;
}

QLabel *createDialogSummaryLabel(QWidget *parent) {
    auto *summaryLabel = new QLabel(QObject::tr("Histogram for the current directory and all subdirectories."), parent);
    summaryLabel->setWordWrap(true);
    return summaryLabel;
}

QLabel *createDialogTimestampRuleLabel(bool hasCreationTimes, QWidget *parent) {
    auto *ruleLabel = new QLabel(
        hasCreationTimes
            ? QObject::tr("The histogram uses modified time, except when a file's creation time is newer than its modified time. "
                          "In that case, creation time is used instead.")
            : QObject::tr("The histogram uses modification time, as saved in the file."),
        parent);
    ruleLabel->setWordWrap(true);
    return ruleLabel;
}

HistogramDialogWidgets buildHistogramDialogWidgets(ModifiedTimeHistogramDialog *dialog,
                                                   const QString &directoryPath,
                                                   const ThemeColors &themeColors,
                                                   const HistogramDialogState &state,
                                                   bool incomplete,
                                                   bool hasCreationTimes) {
    HistogramDialogWidgets widgets;

    auto *layout = new QVBoxLayout(dialog);
    layout->addWidget(createDialogPathLabel(directoryPath, dialog));
    if (incomplete) layout->addWidget(new QLabel(coverageWarning(), dialog));
    widgets.summaryLabel = createDialogSummaryLabel(dialog);
    layout->addWidget(widgets.summaryLabel);
    layout->addWidget(createDialogTimestampRuleLabel(hasCreationTimes, dialog));

    auto *controlsLayout = new QHBoxLayout;
    controlsLayout->addWidget(new QLabel(QObject::tr("Selected Range"), dialog));

    widgets.rangeSlider = new RangeSlider(dialog);
    widgets.rangeSlider->setThemeColors(themeColors);
    widgets.rangeSlider->setRange(sliderIntValue(state.availableMinimumMinutes), sliderIntValue(state.availableMaximumMinutes));
    widgets.rangeSlider->setLowerValue(sliderIntValue(state.pendingLowerMinutes));
    widgets.rangeSlider->setUpperValue(sliderIntValue(state.pendingUpperMinutes));
    widgets.rangeSlider->setEnabled(state.bounds.hasKnownFiles);
    controlsLayout->addWidget(widgets.rangeSlider, 1);

    widgets.selectedRangeLabel =
        new QLabel(state.bounds.hasKnownFiles ? formatSelectedRange(state.pendingLowerMinutes, state.pendingUpperMinutes)
                                              : QObject::tr("No known timestamps"),
                   dialog);
    widgets.selectedRangeLabel->setMinimumWidth(
        dialog->fontMetrics().horizontalAdvance(QStringLiteral("0000-00-00 - 0000-00-00")));
    widgets.selectedRangeLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    controlsLayout->addWidget(widgets.selectedRangeLabel);

    controlsLayout->addSpacing(12);
    controlsLayout->addWidget(new QLabel(QObject::tr("Metric"), dialog));

    widgets.metricCombo = new QComboBox(dialog);
    widgets.metricCombo->addItem(QObject::tr("File Count"));
    widgets.metricCombo->addItem(QObject::tr("Total File Size"));
    widgets.metricCombo->setCurrentIndex(1);
    controlsLayout->addWidget(widgets.metricCombo);

    layout->addLayout(controlsLayout);

    widgets.histogramWidget = new ModifiedTimeHistogramWidget(themeColors, dialog);
    widgets.histogramWidget->setMetricMode(HistogramMetricMode::TotalFileSize);
    layout->addWidget(widgets.histogramWidget, 1);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    layout->addWidget(buttons);

    widgets.debounceTimer = new QTimer(dialog);
    widgets.debounceTimer->setSingleShot(true);
    widgets.debounceTimer->setInterval(100);

    return widgets;
}

void syncHistogramRangeInputs(const std::shared_ptr<HistogramDialogState> &state, const HistogramDialogWidgets &widgets) {
    state->pendingUpperMinutes =
        std::clamp(state->pendingUpperMinutes, state->availableMinimumMinutes, state->availableMaximumMinutes);
    state->pendingLowerMinutes =
        std::clamp(state->pendingLowerMinutes, state->availableMinimumMinutes, state->pendingUpperMinutes);

    {
        const QSignalBlocker sliderBlocker(*widgets.rangeSlider);
        widgets.rangeSlider->setRange(sliderIntValue(state->availableMinimumMinutes),
                                      sliderIntValue(state->availableMaximumMinutes));
        widgets.rangeSlider->setLowerValue(sliderIntValue(state->pendingLowerMinutes));
        widgets.rangeSlider->setUpperValue(sliderIntValue(state->pendingUpperMinutes));
    }
}

void applyHistogramDialogState(const std::shared_ptr<HistogramDialogState> &state,
                               EntryRef dirRef,
                               const HistogramDialogWidgets &widgets) {
    state->availableMaximumMinutes = std::max(state->availableMaximumMinutes, currentEpochMinutes());
    syncHistogramRangeInputs(state, widgets);

    state->appliedLowerMinutes = state->pendingLowerMinutes;
    state->appliedUpperMinutes = state->pendingUpperMinutes;
    widgets.selectedRangeLabel->setText(state->bounds.hasKnownFiles
                                            ? formatSelectedRange(state->appliedLowerMinutes, state->appliedUpperMinutes)
                                            : QObject::tr("No known timestamps"));

    widgets.histogramWidget->setBins(state->builder.build(dirRef, state->appliedLowerMinutes, state->appliedUpperMinutes));
    widgets.histogramWidget->setMetricMode(metricModeForIndex(widgets.metricCombo->currentIndex()));

    if (!state->bounds.hasKnownFiles) {
        widgets.summaryLabel->setText(QObject::tr("No files with known modified timestamps were found in this subtree."));
        return;
    }

    const uint64_t spanMinutes = static_cast<uint64_t>(state->appliedUpperMinutes - state->appliedLowerMinutes);
    widgets.summaryLabel->setText(
        QObject::tr("Showing %1 bins (%2 each) from %3 to %4 for the current directory and all subdirectories.")
            .arg(kModifiedTimeHistogramBinCount)
            .arg(formatHistogramBucketDuration(spanMinutes),
                 formatHistogramDate(state->appliedLowerMinutes),
                 formatHistogramDate(state->appliedUpperMinutes)));
}

void connectHistogramDialogSignals(ModifiedTimeHistogramDialog *dialog,
                                   const std::shared_ptr<HistogramDialogState> &state,
                                   EntryRef dirRef,
                                   const HistogramDialogWidgets &widgets,
                                   const std::function<void(ModifiedTimeRange)> &onFindRange) {
    QLabel *rangeLabel = widgets.selectedRangeLabel;
    QTimer *timer = widgets.debounceTimer;
    QObject::connect(widgets.rangeSlider, &RangeSlider::rangeChanged, dialog, [state, rangeLabel, timer](int lower, int upper) {
        state->pendingLowerMinutes = static_cast<uint32_t>(std::max(lower, 0));
        state->pendingUpperMinutes = static_cast<uint32_t>(std::max(upper, 0));
        rangeLabel->setText(formatSelectedRange(state->pendingLowerMinutes, state->pendingUpperMinutes));
        timer->start();
    });

    QObject::connect(widgets.debounceTimer, &QTimer::timeout, dialog, [state, dirRef, widgets]() {
        applyHistogramDialogState(state, dirRef, widgets);
    });
    QObject::connect(dialog, &QDialog::finished, timer, &QTimer::stop);

    ModifiedTimeHistogramWidget *histogramWidget = widgets.histogramWidget;
    QObject::connect(widgets.metricCombo, qOverload<int>(&QComboBox::currentIndexChanged), dialog, [histogramWidget](int index) {
        histogramWidget->setMetricMode(metricModeForIndex(index));
    });

    histogramWidget->setOnBinFindRequested(onFindRange);
}

} // namespace

QString formatHistogramBucketDuration(uint64_t spanMinutes) {
    constexpr uint64_t kMinutesPerHour = 60;
    constexpr uint64_t kHoursPerDay = 24;
    constexpr uint64_t kMinutesPerDay = kHoursPerDay * kMinutesPerHour;
    constexpr uint64_t kBins = kModifiedTimeHistogramBinCount;

    const uint64_t bucketMinutes = std::max<uint64_t>(1, (spanMinutes + kBins / 2) / kBins);
    const bool approximate = spanMinutes >= kBins && (spanMinutes % kBins) != 0;

    uint64_t days = 0;
    uint64_t hours = 0;
    uint64_t minutes = 0;
    if (approximate && bucketMinutes >= kMinutesPerDay) {
        const uint64_t roundedHours = (bucketMinutes + kMinutesPerHour / 2) / kMinutesPerHour;
        days = roundedHours / kHoursPerDay;
        hours = roundedHours % kHoursPerDay;
    } else {
        days = bucketMinutes / kMinutesPerDay;
        hours = (bucketMinutes % kMinutesPerDay) / kMinutesPerHour;
        minutes = bucketMinutes % kMinutesPerHour;
    }

    QStringList parts;
    if (days > 0) parts << (days == 1 ? QObject::tr("1 day") : QObject::tr("%1 days").arg(days));
    if (hours > 0) parts << (hours == 1 ? QObject::tr("1 hour") : QObject::tr("%1 hours").arg(hours));
    if (minutes > 0 || parts.isEmpty())
        parts << (minutes == 1 ? QObject::tr("1 minute") : QObject::tr("%1 minutes").arg(minutes));

    const QString joined = parts.join(QStringLiteral(", "));
    return approximate ? QStringLiteral("~%1").arg(joined) : joined;
}

ModifiedTimeHistogramDialog::ModifiedTimeHistogramDialog(const DirEntryStore &store,
                                                         const NameStore &names,
                                                         EntryRef dirRef,
                                                         const ThemeColors &themeColors,
                                                         bool hasCreationTimes,
                                                         QWidget *parent)
    : QDialog(parent, Qt::Window) {
    const auto state = createHistogramDialogState(store, dirRef);
    const QString directoryPath = QDir::toNativeSeparators(entryFullPath(store, names, dirRef));
    configureDialogShell(this, directoryPath);
    const HistogramDialogWidgets widgets = buildHistogramDialogWidgets(this,
                                                                       directoryPath,
                                                                       themeColors,
                                                                       *state,
                                                                       store[dirRef].hasIncompleteTotal(),
                                                                       hasCreationTimes);
    connectHistogramDialogSignals(this, state, dirRef, widgets, [this](ModifiedTimeRange range) {
        emit findFilesRequested(range);
    });
    applyHistogramDialogState(state, dirRef, widgets);
}

} // namespace ldirstat
