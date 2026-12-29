#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QString>
#include <QTimeZone>

#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <vector>

#include "direntry.h"
#include "direntrystore.h"
#include "filecategorizer.h"
#include "namestore.h"
#include "scanerrors.h"

namespace ldirstat {

inline QByteArray entryPathBytes(const DirEntryStore &store, const NameStore &names, EntryRef ref) {
    std::vector<std::string_view> parts;
    EntryRef cur = ref;
    while (cur.valid()) {
        parts.push_back(names.get(store[cur].name));
        cur = store[cur].parent;
    }
    QByteArray path;
    for (int i = static_cast<int>(parts.size()) - 1; i >= 0; --i) {
        if (!path.isEmpty() && !path.endsWith('/')) path += '/';
        path.append(parts[i].data(), static_cast<qsizetype>(parts[i].size()));
    }
    return path;
}

inline QString entryFullPath(const DirEntryStore &store, const NameStore &names, EntryRef ref) {
    return QString::fromUtf8(entryPathBytes(store, names, ref));
}

inline QString formatSizePrecise(uint64_t bytes) {
    if (bytes < 1024) return QString::number(bytes) + " B";
    double kb = bytes / 1024.0;
    if (kb < 1024) return QString::number(kb, 'f', 1) + " KB";
    double mb = kb / 1024.0;
    if (mb < 1024) return QString::number(mb, 'f', 1) + " MB";
    double gb = mb / 1024.0;
    return QString::number(gb, 'f', 1) + " GB";
}

inline QString formatModifiedMinutes(uint32_t packedMinutes) {
    const qint64 seconds = static_cast<qint64>(packedMinutes) * 60;
    return QDateTime::fromSecsSinceEpoch(seconds, QTimeZone::systemTimeZone()).toString(QStringLiteral("yyyy-MM-dd HH:mm"));
}

// "MPEG-4 video (.mp4)", "Versioned shared library (.so.*)", "Executable".
inline QString formatFileTypeLabel(FileType type) {
    const char *displayName = FileCategorizer::displayNameForType(type);
    if (!displayName) return QObject::tr("Unknown");

    const std::string_view extension = FileCategorizer::extensionForType(type);
    if (extension.empty()) {
        if (type == FileType::VersionedSharedLibrary) return QObject::tr("%1 (.so.*)").arg(QLatin1String(displayName));
        return QObject::tr(displayName);
    }

    const QString extensionText = QString::fromUtf8(extension.data(), static_cast<int>(extension.size()));
    return QObject::tr(displayName) + QStringLiteral(" (.%1)").arg(extensionText);
}

// ls-style permission bits, e.g. "rwxr-x---", with setuid/setgid/sticky as s/S and t/T.
inline QString formatPermissions(uint16_t mode) {
    QString out(9, '-');
    const auto bit = [mode](unsigned mask) {
        return (mode & mask) != 0;
    };
    const auto triple = [&](int at, unsigned r, unsigned w, unsigned x, unsigned special, QChar on, QChar off) {
        if (bit(r)) out[at] = 'r';
        if (bit(w)) out[at + 1] = 'w';
        if (bit(special))
            out[at + 2] = bit(x) ? on : off;
        else if (bit(x))
            out[at + 2] = 'x';
    };
    triple(0, S_IRUSR, S_IWUSR, S_IXUSR, S_ISUID, 's', 'S');
    triple(3, S_IRGRP, S_IWGRP, S_IXGRP, S_ISGID, 's', 'S');
    triple(6, S_IROTH, S_IWOTH, S_IXOTH, S_ISVTX, 't', 'T');
    return out;
}

// User and group names for tooltips, cached per id (UI thread only). Unknown ids show as numbers.
inline QString ownerName(uint32_t uid) {
    static QHash<uint32_t, QString> cache;
    if (auto it = cache.constFind(uid); it != cache.constEnd()) return *it;

    long bufSize = sysconf(_SC_GETPW_R_SIZE_MAX);
    std::vector<char> buf(bufSize > 0 ? static_cast<size_t>(bufSize) : 16384);
    struct passwd pw{};
    struct passwd *result = nullptr;
    QString name = getpwuid_r(uid, &pw, buf.data(), buf.size(), &result) == 0 && result ? QString::fromLocal8Bit(pw.pw_name)
                                                                                        : QString::number(uid);
    cache.insert(uid, name);
    return name;
}

inline QString groupName(uint32_t gid) {
    static QHash<uint32_t, QString> cache;
    if (auto it = cache.constFind(gid); it != cache.constEnd()) return *it;

    long bufSize = sysconf(_SC_GETGR_R_SIZE_MAX);
    std::vector<char> buf(bufSize > 0 ? static_cast<size_t>(bufSize) : 16384);
    struct group gr{};
    struct group *result = nullptr;
    QString name = getgrgid_r(gid, &gr, buf.data(), buf.size(), &result) == 0 && result ? QString::fromLocal8Bit(gr.gr_name)
                                                                                        : QString::number(gid);
    cache.insert(gid, name);
    return name;
}

// A tooltip that shows `text` as it is. Qt would treat a file name such as "<b>x</b>" as markup.
inline QString plainToolTip(const QString &text) {
    return text.isEmpty() ? text : QStringLiteral("<p style='white-space:pre'>%1</p>").arg(text.toHtmlEscaped());
}

// `note` is an optional last line.
inline QString entryTooltip(const DirEntryStore &store, const NameStore &names, EntryRef ref, const QString &note = {}) {
    const DirEntry &entry = store[ref];
    QString tip = entryFullPath(store, names, ref);
    if (entry.hasDirectProblem()) tip += '\n' + scanProblemLabel(entry) + QStringLiteral(" — ") + scanReason(entry);
    if ((entry.flags & DirEntry::kIncompleteSubtreeFlag) != 0)
        tip += '\n' + QObject::tr("Some descendant entries could not be scanned.");

    const bool unknown = entry.hasUnknownSize();
    const auto size = [&](uint64_t bytes) {
        if (unknown) return QStringLiteral("?");
        if (entry.hasIncompleteTotal()) return QObject::tr("≥%1 bytes").arg(bytes);
        return formatSizePrecise(bytes);
    };
    tip += '\n' + QStringLiteral("Size on disk: ") + size(entry.allocatedSize);
    if (unknown && entry.isDir() && entry.mode != 0)
        tip += '\n' + QObject::tr("Directory itself uses %1").arg(formatSizePrecise(entry.allocatedSize));
    if (entry.isFile() && entry.hardLinks > 1) {
        // The share is rounded down, so the full allocation is approximate.
        tip += QStringLiteral(" (share of \u2248") + formatSizePrecise(entry.allocatedSize * entry.hardLinks)
               + QStringLiteral(" across ") + QString::number(entry.hardLinks) + QStringLiteral(" hard links)");
    }
    tip += '\n' + QStringLiteral("Apparent size: ") + size(entry.apparentSize);

    if (entry.mode != 0) {
        tip += '\n' + QStringLiteral("Permissions: ") + formatPermissions(entry.mode);
        if (entry.uid != DirEntry::kUnknownOwner)
            tip += '\n' + QStringLiteral("Owner: ") + ownerName(entry.uid) + ':' + groupName(entry.gid);
    }

    if (entry.isFile()) {
        tip += '\n' + QStringLiteral("Category: ")
               + QString::fromUtf8(FileCategorizer::displayCategoryName(FileCategorizer::categoryForType(entry.fileType)));
        if (entry.modifiedMinutes() != 0) {
            tip += '\n' + QStringLiteral("Modified: ") + formatModifiedMinutes(entry.modifiedMinutes());
        }
    }
    if (entry.isDir()) {
        const QString prefix = entry.hasIncompleteTotal() ? QStringLiteral("≥") : QString();
        tip += '\n'
               + (unknown ? QObject::tr("? dirs, ? files")
                          : QObject::tr("%1%2 dirs, %1%3 files").arg(prefix).arg(entry.dirCount).arg(entry.fileCount));
    }
    if (!note.isEmpty()) tip += '\n' + note;
    return plainToolTip(tip);
}

} // namespace ldirstat
