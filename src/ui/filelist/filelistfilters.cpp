#include "filelistfilters.h"

#include <QColor>
#include <QIcon>
#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QStringView>
#include <QTime>
#include <QTimeZone>

#include <cmath>

namespace ldirstat {

namespace {

constexpr QStringView kMinuteFormat = u"yyyy-MM-dd HH:mm";
constexpr QStringView kDateFormat = u"yyyy-MM-dd";

// Start of the "Last ..." range of a preset; the "Older than ..." presets end one minute before it.
QDateTime presetBoundary(ModifiedPreset preset, const QDateTime &now) {
    switch (preset) {
    case ModifiedPreset::Today: return QDateTime(now.date(), QTime(0, 0), now.timeZone());
    case ModifiedPreset::Last7Days: return now.addDays(-7);
    case ModifiedPreset::Last30Days: return now.addDays(-30);
    case ModifiedPreset::Last12Months:
    case ModifiedPreset::OlderThan1Year: return now.addYears(-1);
    case ModifiedPreset::OlderThan2Years: return now.addYears(-2);
    case ModifiedPreset::OlderThan5Years: return now.addYears(-5);
    case ModifiedPreset::Any:
    case ModifiedPreset::Custom: break;
    }
    return {};
}

} // namespace

uint32_t epochMinutes(const QDateTime &time) {
    if (!time.isValid()) return 0;
    const qint64 seconds = time.toSecsSinceEpoch();
    if (seconds <= 0) return 0;
    const qint64 minutes = seconds / 60;
    return minutes > static_cast<qint64>(kOpenEndMinutes) ? kOpenEndMinutes : static_cast<uint32_t>(minutes);
}

QDateTime localTimeOfMinutes(uint32_t minutes) {
    return QDateTime::fromSecsSinceEpoch(static_cast<qint64>(minutes) * 60, QTimeZone::systemTimeZone());
}

std::optional<ModifiedTimeRange> modifiedPresetRange(ModifiedPreset preset, const QDateTime &now) {
    switch (preset) {
    case ModifiedPreset::Any:
    case ModifiedPreset::Custom: return std::nullopt;
    case ModifiedPreset::Today:
    case ModifiedPreset::Last7Days:
    case ModifiedPreset::Last30Days:
    case ModifiedPreset::Last12Months: return ModifiedTimeRange{epochMinutes(presetBoundary(preset, now)), kOpenEndMinutes};
    case ModifiedPreset::OlderThan1Year:
    case ModifiedPreset::OlderThan2Years:
    case ModifiedPreset::OlderThan5Years: {
        const uint32_t boundary = epochMinutes(presetBoundary(preset, now));
        return ModifiedTimeRange{kOpenStartMinutes, boundary > 0 ? boundary - 1 : 0};
    }
    }
    return std::nullopt;
}

QString modifiedPresetLabel(ModifiedPreset preset) {
    switch (preset) {
    case ModifiedPreset::Any: return QObject::tr("Any time");
    case ModifiedPreset::Today: return QObject::tr("Today");
    case ModifiedPreset::Last7Days: return QObject::tr("Last 7 days");
    case ModifiedPreset::Last30Days: return QObject::tr("Last 30 days");
    case ModifiedPreset::Last12Months: return QObject::tr("Last 12 months");
    case ModifiedPreset::OlderThan1Year: return QObject::tr("Older than 1 year");
    case ModifiedPreset::OlderThan2Years: return QObject::tr("Older than 2 years");
    case ModifiedPreset::OlderThan5Years: return QObject::tr("Older than 5 years");
    case ModifiedPreset::Custom: return QObject::tr("Custom range…");
    }
    return {};
}

QString formatModifiedRange(const ModifiedTimeRange &range) {
    const bool openStart = range.minMinutes == kOpenStartMinutes;
    const bool openEnd = range.maxMinutes == kOpenEndMinutes;
    if (openStart && openEnd) return QObject::tr("any known time");

    const QDateTime from = localTimeOfMinutes(range.minMinutes);
    const QDateTime through = localTimeOfMinutes(range.maxMinutes);
    const bool wholeDays = (openStart || from.time() == QTime(0, 0)) && (openEnd || through.time() == QTime(23, 59));
    const QStringView format = wholeDays ? kDateFormat : kMinuteFormat;

    if (openStart) return QObject::tr("until %1").arg(through.toString(format));
    if (openEnd) return QObject::tr("since %1").arg(from.toString(format));
    if (wholeDays && from.date() == through.date()) return from.toString(format);
    return QStringLiteral("%1 – %2").arg(from.toString(format), through.toString(format));
}

QString describeModifiedRange(const ModifiedTimeRange &range) {
    const bool openStart = range.minMinutes == kOpenStartMinutes;
    const bool openEnd = range.maxMinutes == kOpenEndMinutes;
    const QString from = localTimeOfMinutes(range.minMinutes).toString(kMinuteFormat);
    const QString through = localTimeOfMinutes(range.maxMinutes).toString(kMinuteFormat);

    if (openStart && openEnd) return QObject::tr("Modified at any known time");
    if (openStart) return QObject::tr("Modified %1 or earlier").arg(through);
    if (openEnd) return QObject::tr("Modified %1 or later").arg(from);
    return QObject::tr("Modified %1 through %2").arg(from, through);
}

QIcon colorSwatchIcon(const QColor &color, const QColor &border, qreal devicePixelRatio) {
    constexpr int kSize = 12;
    const int pixels = static_cast<int>(std::ceil(kSize * devicePixelRatio));
    QPixmap pixmap(pixels, pixels);
    pixmap.setDevicePixelRatio(devicePixelRatio);
    pixmap.fill(color);
    QPainter painter(&pixmap);
    painter.setPen(border);
    painter.drawRect(QRectF(0.5, 0.5, kSize - 1, kSize - 1));
    return QIcon(pixmap);
}

} // namespace ldirstat
