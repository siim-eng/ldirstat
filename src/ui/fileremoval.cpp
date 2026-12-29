#include "fileremoval.h"

#include "entrytooltip.h"

#include <QFile>
#include <QObject>

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <memory>
#include <ranges>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>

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
        if (entry.hasChildren()) {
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

struct Location {
    Directory parent{-1};
    QByteArray leaf;
    struct stat st{};
};

// Returns the reason when an entry cannot be reached through its verified parent folders.
QString locateEntry(const RemovalBatch &batch,
                    EntryRef ref,
                    const QByteArray &root,
                    const QByteArray &bytes,
                    Location &location) {
    // The scan root itself can be a symlink. Below it only explicitly
    // continued mount points may lead to another filesystem.
    Directory &parent = location.parent;
    parent.fd = ::open(root.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC);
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

    location.leaf = bytes.mid(start);
    if (::fstatat(parent.fd, location.leaf.constData(), &location.st, AT_SYMLINK_NOFOLLOW) != 0) return errnoMessage(errno);
    return {};
}

// Through a bind mount, two scanned paths can be the same directory entry. Removing one removes both.
bool sameDirectoryEntry(const Location &a, const Location &b) {
    if (a.leaf != b.leaf) return false;
    struct stat first{};
    struct stat second{};
    // Without proof that the folders differ, treat the entries as the same.
    if (::fstat(a.parent.fd, &first) != 0 || ::fstat(b.parent.fd, &second) != 0) return true;
    return first.st_dev == second.st_dev && first.st_ino == second.st_ino;
}

std::span<DuplicateCheck> duplicateGroup(std::vector<DuplicateCheck> &checks, size_t index) {
    size_t begin = index;
    size_t end = index + 1;
    while (begin > 0 && checks[begin - 1].group == checks[index].group)
        --begin;
    while (end < checks.size() && checks[end].group == checks[index].group)
        ++end;
    return std::span(checks).subspan(begin, end - begin);
}

QString checkDuplicate(const RemovalBatch &batch,
                       const DuplicateCheck &target,
                       std::span<const DuplicateCheck *const> keptFiles,
                       const QByteArray &root,
                       const Location &location) {
    const bool kept = std::ranges::any_of(keptFiles, [&](const DuplicateCheck *check) {
        Location other;
        const QByteArray bytes = entryPathBytes(batch.entries, batch.names, check->ref);
        return locateEntry(batch, check->ref, root, bytes, other).isEmpty() && S_ISREG(other.st.st_mode)
               && fileIdentity(other.st) == check->identity && !sameDirectoryEntry(location, other);
    });
    if (!kept) return QObject::tr("No unselected copy is still in place and unchanged");
    // Look again after the slower checks above, immediately before the removal.
    struct stat st{};
    if (::fstatat(location.parent.fd, location.leaf.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) return errnoMessage(errno);
    if (!S_ISREG(st.st_mode) || fileIdentity(st) != target.identity)
        return QObject::tr("File changed since the duplicate search");
    return {};
}

// Removing or trashing one link changes the ctime of the others, and usually their link count. They all
// share one inode, so looking up one of them is enough.
void refreshLinks(const RemovalBatch &batch,
                  const DuplicateCheck &removed,
                  std::span<DuplicateCheck> group,
                  const QByteArray &root) {
    const auto links = std::ranges::equal_range(group, removed.copy, {}, &DuplicateCheck::copy);
    const FileIdentity previous = removed.identity;
    // Targets are removed from front to back, so the last link is most likely still there.
    for (const DuplicateCheck &check : std::views::reverse(links)) {
        if (check.ref == removed.ref || check.identity != previous) continue;
        Location link;
        const QByteArray bytes = entryPathBytes(batch.entries, batch.names, check.ref);
        if (!locateEntry(batch, check.ref, root, bytes, link).isEmpty()) continue;
        const FileIdentity current = fileIdentity(link.st);
        FileIdentity expected = previous;
        expected.ctime = current.ctime;
        if (current != expected) continue;
        for (DuplicateCheck &other : links) {
            if (other.identity != previous) continue;
            other.identity = current;
            other.linkCount = static_cast<uint32_t>(link.st.st_nlink);
        }
        return;
    }
}

QString removeEntry(const RemovalBatch &batch,
                    EntryRef ref,
                    const QByteArray &root,
                    const QByteArray &bytes,
                    const RemovalBatch::Trash &trash,
                    const DuplicateCheck *duplicate,
                    std::span<const DuplicateCheck *const> keptFiles) {
    Location location;
    if (const QString reason = locateEntry(batch, ref, root, bytes, location); !reason.isEmpty()) return reason;
    const auto &entry = batch.entries[ref];
    const Directory &parent = location.parent;
    const char *leaf = location.leaf.constData();
    if (!matchesType(entry, location.st.st_mode)) return QObject::tr("File type changed since the scan");
    if (duplicate) {
        const QString reason = checkDuplicate(batch, *duplicate, keptFiles, root, location);
        if (!reason.isEmpty()) return reason;
    }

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

struct SpaceWarnings {
    std::span<const std::pair<EntryRef, MountInfo>> mountInfos;
    EntryRef lastMount = kNoEntry;
    bool btrfs = false, xfs = false, zfs = false;

    void record(const RemovalBatch &batch, EntryRef ref) {
        // Find Files can span continued mounts. Count only the filesystems of eligible targets.
        EntryRef root = batch.scanRoot;
        if (mountInfos.size() > 1) {
            root = batch.entries[ref].parent;
            while (root != batch.scanRoot && !batch.entries[root].isMountBoundary())
                root = batch.entries[root].parent;
        }
        if (root == lastMount) return;
        lastMount = root;
        for (const auto &[mountRoot, info] : mountInfos) {
            if (mountRoot != root) continue;
            btrfs |= info.fsType == "btrfs";
            xfs |= info.fsType == "xfs";
            zfs |= info.fsType == "zfs";
            break;
        }
    }

    QString message(bool permanent) const {
        QString text;
        if (!permanent) text += QObject::tr("\n\nMoving items to Trash on the same filesystem frees no space.");
        text += permanent ? QObject::tr("\n\nDeletion may free less than the eligible size.")
                          : QObject::tr("\nEmptying Trash may free less than the eligible size.");
        text += QObject::tr(" Other hard links and open files can keep space in use.");
        if (btrfs)
            text += QObject::tr(
                "\nOn Btrfs, snapshots, reflink copies and compression can reduce the space freed. "
                "Background cleanup can delay it.");
        if (xfs)
            text += QObject::tr("\nOn XFS, reflink copies can keep blocks in use. Available space may take a moment to update.");
        if (zfs)
            text += QObject::tr(
                "\nOn ZFS, snapshots, clones, deduplication and pool checkpoints can keep blocks in use. "
                "ZFS may take a few seconds to commit changes.");
        return text;
    }
};

struct RemovalPreview {
    size_t special = 0, unreadable = 0, invalid = 0, mounts = 0;
    QString invalidExample;
    QStringList paths;
    uint64_t bytes = 0;
    bool incomplete = false;

    bool tryAdd(const RemovalBatch &batch, EntryRef ref, const std::stop_token &stop) {
        const DirEntry &entry = batch.entries[ref];
        if (entry.isDir() && containsMount(batch.entries, ref, stop)) {
            ++mounts;
            return false;
        }
        if (batch.fileRoot.valid() && entry.hasDirectProblem()) {
            ++unreadable;
            return false;
        }
        if (batch.fileRoot.valid() && !entry.isFile() && entry.type != EntryType::Symlink) {
            ++special;
            return false;
        }
        const QByteArray raw = entryPathBytes(batch.entries, batch.names, ref);
        const QString path = QString::fromUtf8(raw);
        if (raw.isEmpty() || raw.contains('\0') || QFile::encodeName(path) != raw) {
            if (!invalid) invalidExample = QString::fromLatin1(raw.toPercentEncoding("/"));
            ++invalid;
            return false;
        }
        if (paths.size() < 5) paths.append(displayPath(path));
        bytes += entry.allocatedSize;
        incomplete |= entry.hasIncompleteTotal();
        return true;
    }

    QString skippedDetails(size_t skipped) const {
        if (!skipped) return {};
        QString text = QObject::tr("\n\n%1 will be skipped").arg(skipped);
        if (mounts) text += QObject::tr("\nMount points or folders containing them: %1").arg(mounts);
        if (special) text += QObject::tr("\nSpecial files or folders: %1").arg(special);
        if (unreadable) text += QObject::tr("\nUnavailable metadata: %1").arg(unreadable);
        if (invalid) {
            text += QObject::tr("\nPaths that cannot be represented exactly: %1").arg(invalid);
            text += QObject::tr("\nFirst skipped path (percent-encoded): %1").arg(invalidExample);
        }
        return text;
    }

    QString summary(const RemovalBatch &batch) const {
        const size_t eligible = batch.targets.size();
        const size_t selected = eligible + batch.skipped;
        if (!eligible) {
            return selected == 1 ? QObject::tr("The selected entry cannot be removed.")
                                 : QObject::tr("None of the %1 selected entries can be removed.").arg(selected);
        }
        QString count;
        if (batch.fileRoot.valid())
            count = eligible == 1 ? QObject::tr("1 file") : QObject::tr("%1 files").arg(eligible);
        else
            count = eligible == 1 ? QObject::tr("1 entry") : QObject::tr("%1 entries").arg(eligible);
        QString prompt = (batch.permanent ? QObject::tr("Permanently delete %1?") : QObject::tr("Move %1 to Trash?")).arg(count);
        prompt += QLatin1Char('\n');
        prompt += (batch.all && selected > 1 ? QObject::tr("All %1 results selected") : QObject::tr("%1 selected")).arg(selected);
        prompt += QObject::tr(" · %1 eligible").arg((incomplete ? QStringLiteral("≥") : QString()) + formatSizePrecise(bytes));
        return prompt;
    }

    QString confirmation(const RemovalBatch &batch, const SpaceWarnings &warnings) const {
        QString prompt = summary(batch) + skippedDetails(batch.skipped);
        const size_t eligible = batch.targets.size();
        if (!eligible) return prompt;
        prompt += QStringLiteral("\n\n") + paths.join('\n');
        if (eligible > static_cast<size_t>(paths.size())) prompt += QObject::tr("\n…and %1 more").arg(eligible - paths.size());
        prompt += warnings.message(batch.permanent);
        if (batch.permanent) prompt += QObject::tr("\n\nThis cannot be undone. Type yes to confirm.");
        return prompt;
    }
};

} // namespace

QString RemovalBatch::title() const {
    return permanent ? QObject::tr("Delete Permanently") : QObject::tr("Move to Trash");
}

void RemovalBatch::prepare(const std::stop_token &stop, std::span<const std::pair<EntryRef, MountInfo>> mountInfos) {
    if (scan.readOnly()) {
        error = QObject::tr("Files of a saved scan cannot be removed.");
        return;
    }
    const EntryRef scope = fileRoot.valid() ? fileRoot : scanRoot;
    if (!under(entries, scope, scanRoot)) {
        error = QObject::tr("This folder is outside the current scan.");
        return;
    }

    RemovalPreview preview;
    SpaceWarnings warnings{mountInfos};
    size_t eligible = 0;
    for (EntryRef ref : targets) {
        if (stop.stop_requested()) return;
        if (ref == scope || !under(entries, ref, scope)) {
            error = QObject::tr("The selection is outside the current folder.");
            return;
        }
        if (!preview.tryAdd(*this, ref, stop)) continue;
        warnings.record(*this, ref);
        targets[eligible++] = ref;
    }
    // A stop can also cut short the search for mounts below the last target.
    if (stop.stop_requested()) return;
    skipped = targets.size() - eligible;
    targets.resize(eligible);
    prompt = preview.confirmation(*this, warnings);
    preparedGeneration = scan.documentGeneration;
}

void RemovalBatch::run(const std::stop_token &stop, const Trash &trash) {
    // Without a complete prepare(), the targets can include mount points and entries outside the selected folder.
    if (preparedGeneration == 0) {
        if (error.isEmpty()) error = QObject::tr("The selection was not checked. Nothing was removed.");
        return;
    }
    // The entries can belong to other files now, or to no live files at all.
    if (scan.readOnly() || scan.documentGeneration != preparedGeneration) {
        error = QObject::tr("The scan was replaced. Nothing was removed.");
        return;
    }
    removed.reserve(targets.size());
    const QByteArray root = entryPathBytes(entries, names, scanRoot);
    std::unordered_map<uint32_t, size_t> duplicateIndex;
    duplicateIndex.reserve(duplicates.size());
    for (size_t i = 0; i < duplicates.size(); ++i)
        duplicateIndex.emplace(duplicates[i].ref.value, i);
    // Looked up once per group. Targets of one group are adjacent.
    std::span<DuplicateCheck> group;
    std::vector<const DuplicateCheck *> keptFiles;

    for (EntryRef ref : targets) {
        if (stop.stop_requested()) break;
        const QByteArray raw = entryPathBytes(entries, names, ref);
        // prepare() verified the encoding against these immutable stores.
        const DuplicateCheck *duplicate = nullptr;
        QString reason;
        if (!duplicates.empty()) {
            if (const auto found = duplicateIndex.find(ref.value); found != duplicateIndex.end()) {
                duplicate = &duplicates[found->second];
                if (group.empty() || group.front().group != duplicate->group) {
                    group = duplicateGroup(duplicates, found->second);
                    keptFiles.clear();
                    for (const DuplicateCheck &check : group)
                        if (check.keep) keptFiles.push_back(&check);
                }
            } else {
                reason = QObject::tr("Not part of the duplicate search");
            }
        }
        if (reason.isEmpty()) reason = removeEntry(*this, ref, root, raw, trash, duplicate, keptFiles);
        if (reason.isEmpty()) {
            removed.push_back(ref);
            if (duplicate && duplicate->linkCount > 1) refreshLinks(*this, *duplicate, group, root);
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
