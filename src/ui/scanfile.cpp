#include "scanfile.h"

#include "scanerrors.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QObject>
#include <QUuid>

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

} // namespace ldirstat
