#include "scanfile.h"

#include "capacityformat.h"
#include "scanerrors.h"
#include "scaninfo.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QObject>
#include <QStringList>
#include <QUuid>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace ldirstat {
namespace {

QString writeErrorMessage(const QString &path, const QString &reason) {
    return QObject::tr("Could not save the scan to “%1”. %2").arg(path, reason);
}

// Empty if the time is unknown or no plausible date, because it can come from a damaged or foreign file.
QString formatScanTime(int64_t seconds) {
    const QDateTime time = QDateTime::fromSecsSinceEpoch(seconds);
    if (seconds <= 0 || !time.isValid() || time.date().year() > 9999) return {};
    return QLocale::c().toString(time, QStringLiteral("d MMMM yyyy, HH:mm")); // the month in the language of the UI
}

// A file that gets its final name only when it is complete. Until then, the destructor discards it.
// QSaveFile cannot do this: it replaces a file that appeared in the meantime, ignores errors of the final disk sync, and
// cannot be stopped between that sync and the replacement.
// The functions return 0 or an errno value.
class PendingFile {
public:
    explicit PendingFile(const QString &path)
        : path_(QFile::encodeName(path)),
          directory_(QFile::encodeName(QFileInfo(path).path())),
          temporaryPath_(directory_ + "/.ldirstat-" + QUuid::createUuid().toByteArray(QUuid::WithoutBraces) + ".tmp") {}

    ~PendingFile() {
        if (fd_ >= 0) ::close(fd_);
        if (hasTemporaryName_) ::unlink(temporaryPath_.constData());
    }

    PendingFile(const PendingFile &) = delete;
    PendingFile &operator=(const PendingFile &) = delete;

    int fd() const { return fd_; }

    int create() {
        // Without a name, the file disappears even if the program is killed. Not every filesystem supports this.
        fd_ = ::open(directory_.constData(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
        if (fd_ >= 0) return 0;
        fd_ = ::open(temporaryPath_.constData(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
        hasTemporaryName_ = fd_ >= 0;
        return hasTemporaryName_ ? 0 : errno;
    }

    // Some filesystems report success, but keep other permissions.
    bool makePrivate() const {
        struct stat st{};
        return ::fchmod(fd_, 0600) == 0 && ::fstat(fd_, &st) == 0 && (st.st_mode & 07777) == 0600;
    }

    int sync() const {
        // EINVAL: the filesystem does not support it.
        return ::fsync(fd_) == 0 || errno == EINVAL ? 0 : errno;
    }

    int publish(bool replace) {
        if (!hasTemporaryName_) {
            const QByteArray source = "/proc/self/fd/" + QByteArray::number(fd_);
            if (::linkat(AT_FDCWD, source.constData(), AT_FDCWD, temporaryPath_.constData(), AT_SYMLINK_FOLLOW) != 0)
                return errno;
            hasTemporaryName_ = true;
        }
        // Network filesystems can report a failed write only here.
        if (::close(std::exchange(fd_, -1)) != 0 && errno != EINTR) return errno;

        const int error = replace ? renameOver() : renameToNewName();
        if (error == 0) hasTemporaryName_ = false;
        return error;
    }

private:
    int renameOver() const { return ::rename(temporaryPath_.constData(), path_.constData()) == 0 ? 0 : errno; }

    int renameToNewName() const {
        if (::renameat2(AT_FDCWD, temporaryPath_.constData(), AT_FDCWD, path_.constData(), RENAME_NOREPLACE) == 0) return 0;
        if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP) return errno;
        // NFS and some FUSE filesystems. Reserve the name with an empty file, which fails if the name is taken.
        const int reserved = ::open(path_.constData(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (reserved < 0) return errno;
        ::close(reserved);
        const int error = renameOver();
        if (error != 0) ::unlink(path_.constData());
        return error;
    }

    QByteArray path_;
    QByteArray directory_;
    QByteArray temporaryPath_;
    int fd_ = -1;
    bool hasTemporaryName_ = false;
};

} // namespace

QString suggestedScanFileName(const QString &scanPath, int64_t scannedAt) {
    QString leaf = QFileInfo(QDir::cleanPath(scanPath)).fileName();
    if (leaf.isEmpty()) leaf = QStringLiteral("root");
    const QString date = QDateTime::fromSecsSinceEpoch(scannedAt).date().toString(Qt::ISODate);
    return QStringLiteral("ldirstat-%1-%2.json.gz").arg(leaf, date);
}

QString withScanFileSuffix(const QString &path) {
    if (path.endsWith(QLatin1String(".json.gz"), Qt::CaseInsensitive)) return path;
    if (path.endsWith(QLatin1String(".json"), Qt::CaseInsensitive)) return path + QStringLiteral(".gz");
    return path + QStringLiteral(".json.gz");
}

QString saveErrorMessage(const QString &path, const SavedScanError &error) {
    using Kind = SavedScanError::Kind;
    if (error.kind == Kind::None || error.kind == Kind::Cancelled) return {};
    if (error.kind != Kind::Io)
        return writeErrorMessage(path, QObject::tr("The scan contains contradictory data. Scan the directory again."));
    if (error.systemError == ENOSPC)
        return QObject::tr("Could not save the scan. There is not enough space in “%1”.").arg(QFileInfo(path).path());
    return writeErrorMessage(path, errnoMessage(error.systemError));
}

QString writeScanFile(const ScanFileTarget &target,
                      const std::function<SavedScanError(int fd)> &write,
                      const std::function<bool()> &beginPublish) {
    const auto ioError = [&](int error) {
        return saveErrorMessage(target.path, {.kind = SavedScanError::Kind::Io, .systemError = error});
    };

    QString path = target.path;
    if (target.replace) {
        // Replace the file that a link points to, not the link.
        if (const QString resolved = QFileInfo(path).canonicalFilePath(); !resolved.isEmpty()) path = resolved;
        // A rename would also replace a write-protected file.
        if (::access(QFile::encodeName(path).constData(), W_OK) != 0 && errno != ENOENT) return ioError(errno);
    }

    PendingFile file(path);
    if (const int error = file.create(); error != 0) return ioError(error);
    if (!file.makePrivate())
        return writeErrorMessage(
            target.path,
            QObject::tr("This filesystem cannot make the file readable only by you. Choose a directory on another one."));

    if (const SavedScanError error = write(file.fd()); error.kind != SavedScanError::Kind::None)
        return saveErrorMessage(target.path, error);
    if (const int error = file.sync(); error != 0) return ioError(error);
    if (!beginPublish()) return {};

    const int error = file.publish(target.replace);
    if (error == EEXIST && !target.replace)
        return writeErrorMessage(target.path, QObject::tr("Another program created this file in the meantime."));
    return error == 0 ? QString() : ioError(error);
}

JobProgress describeLoad(const ScanFileProgress &progress) {
    using Phase = LoadProgress::Phase;
    const auto number = [](uint64_t value) {
        return QLocale().toString(static_cast<qulonglong>(value));
    };
    const LoadProgress &load = progress.load;
    const QString entries = QObject::tr("Entries: %1").arg(number(load.entries));
    const Phase phase = load.phase;
    const uint64_t total = load.total;
    const uint64_t done = std::min<uint64_t>(load.done, total);
    switch (phase) {
    case Phase::Reading: {
        const uint64_t size = progress.fileSize;
        const uint64_t read = load.bytesRead;
        return {.status = QObject::tr("Reading file…"),
                .details = QObject::tr("Read: %1 of %2").arg(formatCapacity(read), formatCapacity(size)) + " · " + entries,
                .done = read,
                .total = size};
    }
    case Phase::Links:
        return {.status = QObject::tr("Resolving hard links…"),
                .details = entries + QObject::tr(" · Links: %1 of %2").arg(number(done), number(total)),
                .done = done,
                .total = total};
    case Phase::Totals: return {.status = QObject::tr("Updating totals…"), .details = entries};
    case Phase::Sorting:
        return {.status = QObject::tr("Sorting…"),
                .details = entries + QObject::tr(" · Directories: %1 of %2").arg(number(done), number(total)),
                .done = done,
                .total = total};
    }
    return {};
}

SavedScanError readScanFile(const QString &path,
                            LoadedScan &scan,
                            int workers,
                            const std::stop_token &stop,
                            ScanFileProgress &progress) {
    // Opening or reading a pipe could wait forever, even after a stop request.
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {.kind = SavedScanError::Kind::Io, .systemError = errno};
    SavedScanError error;
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        error = {.kind = SavedScanError::Kind::Io, .systemError = errno};
    } else if (!S_ISREG(st.st_mode)) {
        error.kind = SavedScanError::Kind::NotAScan;
    } else {
        progress.fileSize = static_cast<uint64_t>(st.st_size);
        error = loadScan(fd, scan, workers, stop, progress.load);
    }
    ::close(fd);
    return error;
}

QString loadErrorMessage(const QString &path, const SavedScanError &error) {
    using Kind = SavedScanError::Kind;
    switch (error.kind) {
    case Kind::None:
    case Kind::Cancelled: return {};
    case Kind::Io: return QObject::tr("Could not open “%1”. %2").arg(path, errnoMessage(error.systemError));
    case Kind::Truncated:
        return QObject::tr("“%1” is incomplete. The file may have been cut off while it was saved or copied.").arg(path);
    case Kind::Damaged:
        return QObject::tr("“%1” is damaged or contains invalid data near byte %2.").arg(path, QString::number(error.offset));
    case Kind::NotAScan:
        return QObject::tr("“%1” is not a saved scan. LDirStat opens scans saved by LDirStat, ncdu and gdu.").arg(path);
    case Kind::OtherVersion: return QObject::tr("“%1” uses a format that this version of LDirStat can't read.").arg(path);
    case Kind::TooLarge: return QObject::tr("“%1” is too large to open.").arg(path);
    }
    return {};
}

QString savedScanSummary(const ScanInfo &scan) {
    const QString scanned = formatScanTime(scan.details.scannedAt);
    const QString exported = formatScanTime(scan.details.exportedAt);
    QString text = !scanned.isEmpty()    ? QObject::tr("Saved scan from %1").arg(scanned)
                   : !exported.isEmpty() ? QObject::tr("Saved scan (exported %1)").arg(exported)
                                         : QObject::tr("Saved scan, date unknown");
    text += QObject::tr(" · Read-only");
    if (scan.details.modifiedAfterScan) text += QObject::tr(" · Modified after scan");
    return text;
}

QString savedScanDetails(const ScanInfo &scan) {
    // The program and its version are any text that the file contains.
    const auto shorten = [](const std::string &text) {
        return QString::fromStdString(text).simplified().left(64);
    };
    const QString program = (shorten(scan.details.program) + QLatin1Char(' ') + shorten(scan.details.version)).trimmed();
    const QString exported = formatScanTime(scan.details.exportedAt);
    QStringList lines{QObject::tr("File: %1").arg(scan.sourceFile),
                      QObject::tr("Saved by: %1").arg(program.isEmpty() ? QObject::tr("unknown program") : program)};
    if (!exported.isEmpty()) lines << QObject::tr("Saved on: %1").arg(exported);
    if (scan.details.hasForeignEstimates)
        lines << QObject::tr(
            "The file has no link counts or no directory sizes, so totals can differ from those in the "
            "program that saved it.");
    for (QString &line : lines)
        line = line.toHtmlEscaped();
    return QStringLiteral("<p>%1</p>").arg(lines.join(QStringLiteral("<br>")));
}

} // namespace ldirstat
