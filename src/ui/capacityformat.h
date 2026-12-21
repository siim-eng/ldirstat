#pragma once

#include <QObject>
#include <QString>
#include <cstdint>
#include <string_view>

namespace ldirstat {

inline QString formatCapacity(uint64_t bytes) {
    if (bytes < 1024) return QString::number(bytes) + " B";

    double kb = bytes / 1024.0;
    if (kb < 1024.0) return QString::number(kb, 'f', 1) + " KB";

    double mb = kb / 1024.0;
    if (mb < 1024.0) return QString::number(mb, 'f', 1) + " MB";

    double gb = mb / 1024.0;
    if (gb < 1024.0) return QString::number(gb, 'f', 1) + " GB";

    const double tb = gb / 1024.0;
    return QString::number(tb, 'f', 1) + " TB";
}

inline QString formatAvailableSpace(std::string_view fsType, uint64_t availBytes, uint64_t totalBytes) {
    const auto available = formatCapacity(availBytes);
    // ZFS reports a moving dataset total (referenced + available), not pool capacity.
    if (fsType == "zfs" || totalBytes == 0) return QObject::tr("%1 available").arg(available);
    const double percent = static_cast<double>(availBytes) / totalBytes * 100.0;
    return QObject::tr("%1 available of %2 (%3% available)")
        .arg(available, formatCapacity(totalBytes), QString::number(percent, 'f', 0));
}

} // namespace ldirstat
