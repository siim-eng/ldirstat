#include "fileremoval.h"

#include "entrytooltip.h"

#include <QFile>
#include <QObject>

#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <memory>
#include <ranges>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace ldirstat {
namespace {

QString displayPath(const QString &path) {
    // Don't let a filename add lines to the preview or reorder its text.
    QString result;
    for (QChar ch : path) {
        if (ch == u'\\')
            result += QStringLiteral("\\\\");
        else if (ch.category() == QChar::Other_Control || ch.category() == QChar::Other_Format
                 || ch.category() == QChar::Separator_Line || ch.category() == QChar::Separator_Paragraph)
            result += QStringLiteral("\\u%1").arg(static_cast<unsigned>(ch.unicode()), 4, 16, QLatin1Char('0'));
        else
            result += ch;
    }
    return result;
}

bool under(const DirEntryStore &entries, EntryRef ref, EntryRef root) {
    for (; ref.valid(); ref = entries[ref].parent)
        if (ref == root) return true;
    return false;
}

// Inspect exactly this subtree, without recursion or a per-directory allocation.
bool containsMount(const DirEntryStore &entries, EntryRef root, const std::stop_token &stop) {
    EntryRef ref = root;
    while (!stop.stop_requested()) {
        const auto &entry = entries[ref];
        if (entry.isMountBoundary()) return true;
        if (entry.firstChild.valid()) {
            ref = entry.firstChild;
            continue;
        }
        while (ref != root && !entries[ref].nextSibling.valid())
            ref = entries[ref].parent;
        if (ref == root) break;
        ref = entries[ref].nextSibling;
    }
    return false;
}

struct Directory {
    int fd;
    ~Directory() {
        if (fd >= 0) ::close(fd);
    }
};

// Resolve each component against its checked parent. NO_XDEV also protects
// against bind mounts and drives attached since the scan.
int openFolder(int parent, const char *name, int access, bool continued = false) {
    open_how how{};
    how.flags = access | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS;
    if (!continued) how.resolve |= RESOLVE_NO_XDEV;
    return static_cast<int>(::syscall(SYS_openat2, parent, name, &how, sizeof(how)));
}

QString folderError(int error) {
    if (error == EXDEV) return QObject::tr("Refusing to cross a mount point");
    if (error == ENOSYS) return QObject::tr("This system cannot verify mount boundaries");
    return errnoMessage(error);
}

struct CloseDir {
    void operator()(DIR *dir) const { ::closedir(dir); }
};

// Walk live directories with a descriptor per level. Path-based recursion
// could follow a redirected parent or a mount that wasn't in the scan.
QString removeFolder(int parent, const char *leaf) {
    struct Frame {
        std::unique_ptr<DIR, CloseDir> stream;
        QByteArray name;
    };
    std::vector<Frame> stack;
    const auto descend = [&](int fd, const char *name) {
        Directory child{openFolder(fd, name, O_RDONLY)};
        if (child.fd < 0) return errno;
        std::unique_ptr<DIR, CloseDir> stream(::fdopendir(child.fd));
        if (!stream) return errno;
        child.fd = -1; // fdopendir took ownership
        stack.push_back({std::move(stream), name});
        return 0;
    };
    if (const int error = descend(parent, leaf)) return folderError(error);
    while (!stack.empty()) {
        DIR *dir = stack.back().stream.get();
        errno = 0;
        // NOLINTNEXTLINE(concurrency-mt-unsafe): this worker exclusively owns each DIR stream.
        const dirent *item = ::readdir(dir);
        if (!item) {
            if (errno) return errnoMessage(errno);
            const int fd = stack.size() == 1 ? parent : ::dirfd(stack[stack.size() - 2].stream.get());
            if (::unlinkat(fd, stack.back().name.constData(), AT_REMOVEDIR) != 0) return errnoMessage(errno);
            stack.pop_back();
            continue;
        }
        const std::string_view name(item->d_name);
        if (name == "." || name == "..") continue;
        const int fd = ::dirfd(dir);
        // unlinkat without AT_REMOVEDIR never follows a link or removes a directory.
        if (::unlinkat(fd, item->d_name, 0) == 0) continue;
        if (errno != EISDIR) return errnoMessage(errno);
        if (const int error = descend(fd, item->d_name)) return folderError(error);
    }
    return {};
}

bool matchesType(const DirEntry &entry, mode_t mode) {
    switch (entry.type) {
    case EntryType::Directory: return S_ISDIR(mode);
    case EntryType::File: return S_ISREG(mode);
    case EntryType::Symlink: return S_ISLNK(mode);
    case EntryType::Other:
        if (S_ISDIR(mode) || S_ISREG(mode) || S_ISLNK(mode)) return false;
        return !entry.mode || (entry.mode & S_IFMT) == (mode & S_IFMT);
    case EntryType::MountPoint: return false;
    }
    return false;
}

QString removeEntry(const RemovalBatch &batch,
                    EntryRef ref,
                    const QByteArray &root,
                    const QByteArray &bytes,
                    const RemovalBatch::Trash &trash) {
    // The scan root itself can be a symlink. Below it only explicitly
    // continued mount points may lead to another filesystem.
    Directory parent{::open(root.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC)};
    if (parent.fd < 0) return errnoMessage(errno);
    const auto &entry = batch.entries[ref];
    std::vector<EntryRef> ancestors;
    for (EntryRef dir = entry.parent; dir != batch.scanRoot; dir = batch.entries[dir].parent)
        ancestors.push_back(dir);
    qsizetype start = root.size() + (root.endsWith('/') ? 0 : 1);
    for (EntryRef refDir : std::views::reverse(ancestors)) {
        const auto &dir = batch.entries[refDir];
        const QByteArray component = bytes.mid(start, dir.name.length);
        const int next = openFolder(parent.fd, component.constData(), O_PATH, (dir.flags & DirEntry::kContinuedMountFlag) != 0);
        if (next < 0) return QObject::tr("Cannot verify parent folder (%1)").arg(folderError(errno));
        ::close(parent.fd);
        parent.fd = next;
        start += dir.name.length + 1;
    }

    const char *leaf = bytes.constData() + start;
    struct stat st{};
    if (::fstatat(parent.fd, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0) return errnoMessage(errno);
    if (!matchesType(entry, st.st_mode)) return QObject::tr("File type changed since the scan");

    // Qt Trash is path-based. Never retry a failed Trash as a permanent deletion.
    if (entry.isDir()) {
        if (batch.fileRoot.valid()) return QObject::tr("Find Files cannot remove folders");
        if (batch.permanent) return removeFolder(parent.fd, leaf);
        Directory folder{openFolder(parent.fd, leaf, O_PATH)};
        if (folder.fd < 0) return folderError(errno);
    }
    if (!batch.permanent) return trash(QString::fromUtf8(bytes)) ? QString() : QObject::tr("Could not move to Trash");
    if (::unlinkat(parent.fd, leaf, 0) != 0) return errnoMessage(errno);
    return {};
}

} // namespace

QString RemovalBatch::title() const {
    return permanent ? QObject::tr("Delete Permanently") : QObject::tr("Move to Trash");
}

void RemovalBatch::prepare(const std::stop_token &stop) {
    const size_t selected = targets.size();
    size_t eligible = 0, special = 0, unreadable = 0, invalid = 0, mounts = 0;
    uint64_t bytes = 0;
    bool incomplete = false;
    QStringList preview;
    QString invalidExample;
    const EntryRef scope = fileRoot.valid() ? fileRoot : scanRoot;
    if (!under(entries, scope, scanRoot)) {
        error = QObject::tr("This folder is outside the current scan.");
        return;
    }
    for (EntryRef ref : targets) {
        if (stop.stop_requested()) return;
        if (ref == scope || !under(entries, ref, scope)) {
            error = QObject::tr("The selection is outside the current folder.");
            return;
        }
        const DirEntry &entry = entries[ref];
        if (entry.isDir() && containsMount(entries, ref, stop)) {
            ++mounts;
            continue;
        }
        if (fileRoot.valid() && entry.hasDirectProblem()) {
            ++unreadable;
            continue;
        }
        if (fileRoot.valid() && !entry.isFile() && entry.type != EntryType::Symlink) {
            ++special;
            continue;
        }
        const QByteArray raw = entryPathBytes(entries, names, ref);
        const QString path = QString::fromUtf8(raw);
        if (raw.isEmpty() || raw.contains('\0') || QFile::encodeName(path) != raw) {
            if (!invalid) invalidExample = QString::fromLatin1(raw.toPercentEncoding("/"));
            ++invalid;
            continue;
        }
        if (preview.size() < 5) preview.append(displayPath(path));
        bytes += entry.allocatedSize;
        incomplete |= entry.hasIncompleteTotal();
        targets[eligible++] = ref;
    }
    targets.resize(eligible);
    skipped = selected - eligible;
    if (eligible) {
        const QString count = fileRoot.valid()
                                  ? (eligible == 1 ? QObject::tr("1 file") : QObject::tr("%1 files").arg(eligible))
                                  : (eligible == 1 ? QObject::tr("1 entry") : QObject::tr("%1 entries").arg(eligible));
        prompt = (permanent ? QObject::tr("Permanently delete %1?") : QObject::tr("Move %1 to Trash?")).arg(count);
        prompt += QStringLiteral("\n")
                  + (all && selected > 1 ? QObject::tr("All %1 results selected") : QObject::tr("%1 selected")).arg(selected);
        prompt += QObject::tr(" · %1 eligible").arg((incomplete ? QStringLiteral("≥") : QString()) + formatSizePrecise(bytes));
    } else {
        prompt = selected == 1 ? QObject::tr("The selected entry cannot be removed.")
                               : QObject::tr("None of the %1 selected entries can be removed.").arg(selected);
    }
    if (skipped) {
        prompt += QObject::tr("\n\n%1 will be skipped").arg(skipped);
        if (mounts) prompt += QObject::tr("\nMount points or folders containing them: %1").arg(mounts);
        if (special) prompt += QObject::tr("\nSpecial files or folders: %1").arg(special);
        if (unreadable) prompt += QObject::tr("\nUnavailable metadata: %1").arg(unreadable);
        if (invalid) {
            prompt += QObject::tr("\nPaths that cannot be represented exactly: %1").arg(invalid);
            prompt += QObject::tr("\nFirst skipped path (percent-encoded): %1").arg(invalidExample);
        }
    }
    if (!eligible) return;
    prompt += QStringLiteral("\n\n") + preview.join('\n');
    if (eligible > static_cast<size_t>(preview.size())) prompt += QObject::tr("\n…and %1 more").arg(eligible - preview.size());
    if (permanent) prompt += QObject::tr("\n\nThis cannot be undone. Type yes to confirm.");
}

void RemovalBatch::run(const std::stop_token &stop, const Trash &trash) {
    removed.reserve(targets.size());
    const QByteArray root = entryPathBytes(entries, names, scanRoot);
    for (EntryRef ref : targets) {
        if (stop.stop_requested()) break;
        const QByteArray raw = entryPathBytes(entries, names, ref);
        // prepare() verified the encoding against these immutable stores.
        const QString reason = removeEntry(*this, ref, root, raw, trash);
        if (reason.isEmpty()) {
            removed.push_back(ref);
        } else {
            ++failed;
            if (failures.size() < 8) failures.append(displayPath(QString::fromUtf8(raw)) + QStringLiteral(" — ") + reason);
        }
        ++processed;
    }
}

QString RemovalBatch::report() const {
    const size_t remaining = targets.size() - removed.size() - failed;
    if (!skipped && !failed && !remaining && error.isEmpty()) return {};
    QString text = QObject::tr("%1 completed · %2 skipped · %3 failed · %4 unprocessed")
                       .arg(removed.size())
                       .arg(skipped)
                       .arg(failed)
                       .arg(remaining);
    if (!error.isEmpty()) text += QStringLiteral("\n\n") + error;
    if (!failures.isEmpty()) text += QStringLiteral("\n\n") + failures.join('\n');
    if (failed > static_cast<size_t>(failures.size())) text += QObject::tr("\n…and %1 more").arg(failed - failures.size());
    return text;
}

} // namespace ldirstat
