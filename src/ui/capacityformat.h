#pragma once

#include <QString>
#include <cstdint>

namespace ldirstat {

inline QString formatFreePercent(uint64_t availBytes, uint64_t totalBytes) {
    const double percent = totalBytes > 0 ? (static_cast<double>(availBytes) / totalBytes) * 100.0 : 0.0;
    return QString::number(percent, 'f', 0) + '%';
}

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

} // namespace ldirstat
