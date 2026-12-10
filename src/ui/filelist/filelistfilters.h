#pragma once

#include <QDateTime>
#include <QString>

#include <cstdint>
#include <limits>
#include <optional>

#include "filelist/filequery.h"

class QColor;
class QIcon;

namespace ldirstat {

// Open ends of a Modified filter: no file has minute 0 (unknown time never matches) and the maximum minute is
// the scanner's clamp for far-future times.
inline constexpr uint32_t kOpenStartMinutes = 0;
inline constexpr uint32_t kOpenEndMinutes = std::numeric_limits<uint32_t>::max();

// Choices of the File List's Modified filter. A preset is turned into a fixed range when it is picked; Custom
// is a range from the custom range dialog (or any other exact range).
enum class ModifiedPreset : uint8_t {
    Any,
    Today,
    Last7Days,
    Last30Days,
    Last12Months,
    OlderThan1Year,
    OlderThan2Years,
    OlderThan5Years,
    Custom,
};

// Unix epoch minute of a time, rounded down and clamped to the DirEntry::modifiedMinutes() range. 0 for an
// invalid time.
uint32_t epochMinutes(const QDateTime &time);
// Local time at the start of an epoch minute.
QDateTime localTimeOfMinutes(uint32_t minutes);

// The range a preset stands for at `now`; nullopt for Any and Custom. "Today" and "Last ..." have an open end,
// so files with future times match. "Older than X" ends one minute before "Last X" starts.
std::optional<ModifiedTimeRange> modifiedPresetRange(ModifiedPreset preset, const QDateTime &now);
// "Any time", "Last 7 days", "Custom range…"
QString modifiedPresetLabel(ModifiedPreset preset);

// Short text for a button: "2023-10-19 – 2024-01-04", "2023-10-19 22:57 – 2024-01-04 00:22", "since 2023-10-19",
// "until 2024-01-04". A range of whole local days shows dates only.
QString formatModifiedRange(const ModifiedTimeRange &range);
// Every bound to the minute, for tooltips: "Modified 2023-10-19 00:00 through 2024-01-04 23:59".
QString describeModifiedRange(const ModifiedTimeRange &range);

// A small square of a category colour, for buttons and tree rows.
QIcon colorSwatchIcon(const QColor &color, const QColor &border, qreal devicePixelRatio);

} // namespace ldirstat
