#include "duplicatesmodel.h"

#include "entrytooltip.h"
#include "filelist/filesortkeys.h"

#include <QLocale>

#include <algorithm>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ldirstat {
namespace {

// Calls `visit` with the files of each copy. A copy's files are adjacent.
template<class Visit> void forEachCopy(std::span<const DuplicateFile> files, const Visit &visit) {
    for (size_t begin = 0; begin < files.size();) {
        size_t end = begin + 1;
        while (end < files.size() && files[end].copy == files[begin].copy)
            ++end;
        visit(files.subspan(begin, end - begin));
        begin = end;
    }
}

bool linkedElsewhere(std::span<const DuplicateFile> copy) {
    return copy.front().linkCount > copy.size();
}

// The rule of DuplicateGroup::reclaimableBytes: one copy has to stay.
uint64_t reclaimableIn(std::span<const DuplicateFile> files) {
    uint64_t total = 0;
    uint64_t smallest = UINT64_MAX;
    bool allInside = true;
    forEachCopy(files, [&](std::span<const DuplicateFile> copy) {
        if (linkedElsewhere(copy)) {
            allInside = false;
            return;
        }
        total += copy.front().allocatedBytes;
        smallest = std::min(smallest, copy.front().allocatedBytes);
    });
    return allInside && !files.empty() ? total - smallest : total;
}

size_t pathLength(const DirEntryStore &entries, EntryRef ref) {
    size_t length = 0;
    for (; ref.valid(); ref = entries[ref].parent)
        length += entries[ref].name.length + size_t{1};
    return length;
}

} // namespace

DuplicatesModel::DuplicatesModel(const DirEntryStore &entries, const NameStore &names, EntryRef root, QObject *parent)
    : QAbstractItemModel(parent),
      entries_(entries),
      names_(names),
      root_(root) {}

void DuplicatesModel::setResult(DedupResult result) {
    beginResetModel();
    result_ = std::move(result);
    ticked_.assign(result_.files.size(), 0);
    reclaimable_ = 0;
    for (const DuplicateGroup &group : result_.groups)
        reclaimable_ += group.reclaimableBytes;
    sortGroups();
    endResetModel();
    ticksReplaced();
}

bool DuplicatesModel::isSortable(int column) {
    return column == NameColumn || column == SizeColumn || column == CopiesColumn || column == SavingsColumn;
}

std::string_view DuplicatesModel::nameOf(const DuplicateGroup &group) const {
    // Name sorting calls this for every comparison. The stores do not change while the model shows results.
    return names_.getUnlocked(entries_[result_.files[group.firstFile].ref].name);
}

// Moves only the groups. They refer to their files by position, so files and ticks stay in place.
void DuplicatesModel::sortGroups() {
    const auto compare = [this](const DuplicateGroup &a, const DuplicateGroup &b) {
        const auto sign = [](auto x, auto y) {
            return (x > y) - (x < y);
        };
        switch (sortColumn_) {
        case NameColumn: return compareFoldedTail(nameOf(a), nameOf(b), 0);
        case SizeColumn: return sign(a.size, b.size);
        case CopiesColumn: return sign(a.copyCount, b.copyCount);
        default: return sign(a.reclaimableBytes, b.reclaimableBytes);
        }
    };
    std::ranges::sort(result_.groups, [&](const DuplicateGroup &a, const DuplicateGroup &b) {
        if (const int order = compare(a, b)) return sortOrder_ == Qt::DescendingOrder ? order > 0 : order < 0;
        // Ties keep the order of the search in both directions.
        return std::tuple(b.reclaimableBytes, b.size, a.firstFile) < std::tuple(a.reclaimableBytes, a.size, b.firstFile);
    });
}

void DuplicatesModel::sort(int column, Qt::SortOrder order) {
    if (!isSortable(column)) return;
    emit layoutAboutToBeChanged({}, VerticalSortHint);
    const QModelIndexList before = persistentIndexList();
    const std::vector<DuplicateGroup> previous = result_.groups;
    sortColumn_ = column;
    sortOrder_ = order;
    sortGroups();

    std::vector<int> rowOf(result_.files.size()); // by the group's first file
    for (size_t row = 0; row < result_.groups.size(); ++row)
        rowOf[result_.groups[row].firstFile] = static_cast<int>(row);
    QModelIndexList after;
    after.reserve(before.size());
    for (const QModelIndex &index : before) {
        const bool isGroup = index.internalId() == 0;
        const size_t group = isGroup ? static_cast<size_t>(index.row()) : index.internalId() - 1;
        const int row = rowOf[previous[group].firstFile];
        after << (isGroup ? createIndex(row, index.column(), quintptr{0})
                          : createIndex(index.row(), index.column(), static_cast<quintptr>(row) + 1));
    }
    changePersistentIndexList(before, after);
    emit layoutChanged({}, VerticalSortHint);
}

EntryRef DuplicatesModel::fileAt(const QModelIndex &index) const {
    if (!index.isValid() || index.internalId() == 0) return kNoEntry;
    return filesOf(result_.groups[index.internalId() - 1])[static_cast<size_t>(index.row())].ref;
}

uint32_t DuplicatesModel::tickedIn(const DuplicateGroup &group) const {
    const auto begin = ticked_.begin() + group.firstFile;
    return static_cast<uint32_t>(std::count(begin, begin + group.fileCount, uint8_t{1}));
}

uint64_t DuplicatesModel::tickedBytesIn(const DuplicateGroup &group) const {
    uint64_t bytes = 0;
    forEachCopy(filesOf(group), [&](std::span<const DuplicateFile> copy) {
        const auto first = ticked_.begin() + (copy.data() - result_.files.data());
        if (linkedElsewhere(copy)
            || std::find(first, first + static_cast<ptrdiff_t>(copy.size()), 0) != first + static_cast<ptrdiff_t>(copy.size()))
            return;
        bytes += copy.front().allocatedBytes;
    });
    return bytes;
}

void DuplicatesModel::ticksReplaced() {
    tickedCount_ = static_cast<size_t>(std::ranges::count(ticked_, uint8_t{1}));
    tickedBytes_ = 0;
    for (const DuplicateGroup &group : result_.groups)
        tickedBytes_ += tickedBytesIn(group);
    emit ticksChanged();
}

uint32_t DuplicatesModel::keptCopy(const DuplicateGroup &group, Keep keep) const {
    const auto files = filesOf(group);
    switch (keep) {
    case Keep::Newest:
        return std::ranges::max_element(files, {}, [](const DuplicateFile &file) { return file.identity.mtime; })->copy;
    case Keep::Oldest:
        return std::ranges::min_element(files, {}, [](const DuplicateFile &file) { return file.identity.mtime; })->copy;
    case Keep::ShortestPath:
        return std::ranges::min_element(files, {}, [this](const DuplicateFile &file) {
            return pathLength(entries_, file.ref);
        })->copy;
    }
    return files.front().copy;
}

void DuplicatesModel::tickAllBut(Keep keep) {
    for (const DuplicateGroup &group : result_.groups) {
        const uint32_t kept = keptCopy(group, keep);
        for (uint32_t i = group.firstFile; i < group.firstFile + group.fileCount; ++i)
            ticked_[i] = result_.files[i].copy != kept;
    }
    ticksReplaced();
}

size_t DuplicatesModel::tickFolder(EntryRef folder) {
    // Many files share few folders, so remember which ones are inside.
    std::unordered_map<uint32_t, bool> inside;
    const auto isInside = [&](EntryRef ref) {
        const EntryRef dir = entries_[ref].parent;
        const auto [known, added] = inside.try_emplace(dir.value, false);
        if (added) {
            for (EntryRef ancestor = dir; ancestor.valid() && !known->second; ancestor = entries_[ancestor].parent)
                known->second = ancestor == folder;
        }
        return known->second;
    };

    size_t limited = 0;
    for (const DuplicateGroup &group : result_.groups) {
        uint32_t unticked = group.fileCount - tickedIn(group);
        for (uint32_t i = group.firstFile; i < group.firstFile + group.fileCount; ++i) {
            if (ticked_[i] || !isInside(result_.files[i].ref)) continue;
            if (unticked == 1) {
                ++limited;
                break;
            }
            ticked_[i] = 1;
            --unticked;
        }
    }
    ticksReplaced();
    return limited;
}

void DuplicatesModel::clearTicks() {
    std::ranges::fill(ticked_, uint8_t{0});
    ticksReplaced();
}

std::vector<EntryRef> DuplicatesModel::tickedFiles() const {
    std::vector<EntryRef> refs;
    refs.reserve(tickedCount_);
    for (size_t i = 0; i < ticked_.size(); ++i)
        if (ticked_[i]) refs.push_back(result_.files[i].ref);
    return refs;
}

std::vector<DuplicateCheck> DuplicatesModel::removalChecks() const {
    std::vector<DuplicateCheck> checks;
    for (uint32_t index = 0; index < result_.groups.size(); ++index) {
        const DuplicateGroup &group = result_.groups[index];
        if (tickedIn(group) == 0) continue;
        for (uint32_t i = group.firstFile; i < group.firstFile + group.fileCount; ++i) {
            const DuplicateFile &file = result_.files[i];
            checks.push_back({.ref = file.ref,
                              .group = index,
                              .copy = file.copy,
                              .linkCount = file.linkCount,
                              .keep = !ticked_[i],
                              .allocatedBytes = file.allocatedBytes,
                              .identity = file.identity});
        }
    }
    return checks;
}

void DuplicatesModel::applyRemoval(std::span<const EntryRef> removed, std::span<const DuplicateCheck> checks) {
    std::unordered_set<uint32_t> gone;
    for (const EntryRef ref : removed)
        gone.insert(ref.value);
    std::unordered_map<uint32_t, const DuplicateCheck *> refreshed;
    for (const DuplicateCheck &check : checks)
        refreshed.emplace(check.ref.value, &check);

    beginResetModel();
    DedupResult result;
    result.filesSkipped = result_.filesSkipped;
    result.complete = result_.complete;
    std::vector<uint8_t> ticked;
    reclaimable_ = 0;
    // Files are copied in the order of the search, which decides ties.
    std::ranges::sort(result_.groups, {}, &DuplicateGroup::firstFile);
    for (const DuplicateGroup &group : result_.groups) {
        DuplicateGroup left{.size = group.size, .firstFile = static_cast<uint32_t>(result.files.size())};
        uint32_t previousCopy = UINT32_MAX;
        for (uint32_t i = group.firstFile; i < group.firstFile + group.fileCount; ++i) {
            DuplicateFile file = result_.files[i];
            if (gone.contains(file.ref.value)) continue;
            if (const auto check = refreshed.find(file.ref.value); check != refreshed.end()) {
                file.identity = check->second->identity;
                file.linkCount = check->second->linkCount;
            }
            if (file.copy != previousCopy) ++left.copyCount;
            previousCopy = file.copy;
            file.copy = left.copyCount - 1;
            result.files.push_back(file);
            ticked.push_back(ticked_[i]);
            ++left.fileCount;
        }
        if (left.copyCount < 2) {
            result.files.resize(left.firstFile);
            ticked.resize(left.firstFile);
            continue;
        }
        left.reclaimableBytes = reclaimableIn(std::span(result.files).subspan(left.firstFile));
        reclaimable_ += left.reclaimableBytes;
        result.groups.push_back(left);
    }
    result_ = std::move(result);
    ticked_ = std::move(ticked);
    sortGroups(); // savings, copies and the shown name can have changed
    endResetModel();
    ticksReplaced();
}

// A group row has internalId 0. A file row stores its group's row + 1.
QModelIndex DuplicatesModel::index(int row, int column, const QModelIndex &parent) const {
    if (!hasIndex(row, column, parent)) return {};
    return createIndex(row, column, parent.isValid() ? static_cast<quintptr>(parent.row()) + 1 : quintptr{0});
}

QModelIndex DuplicatesModel::parent(const QModelIndex &child) const {
    if (!child.isValid() || child.internalId() == 0) return {};
    return createIndex(static_cast<int>(child.internalId() - 1), 0, quintptr{0});
}

int DuplicatesModel::rowCount(const QModelIndex &parent) const {
    if (!parent.isValid()) return static_cast<int>(result_.groups.size());
    if (parent.internalId() != 0 || parent.column() != 0) return 0;
    return static_cast<int>(result_.groups[static_cast<size_t>(parent.row())].fileCount);
}

int DuplicatesModel::columnCount(const QModelIndex &) const {
    return ColumnCount;
}

QVariant DuplicatesModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid()) return {};
    if (role == Qt::TextAlignmentRole && (index.column() == SizeColumn || index.column() == SavingsColumn))
        return QVariant::fromValue(Qt::AlignRight | Qt::AlignVCenter);
    if (index.internalId() == 0) return groupData(result_.groups[static_cast<size_t>(index.row())], index.column(), role);
    const DuplicateGroup &group = result_.groups[index.internalId() - 1];
    return fileData(group, group.firstFile + static_cast<uint32_t>(index.row()), index.column(), role);
}

QString DuplicatesModel::relativeFolder(EntryRef dir) const {
    QByteArray path;
    for (; dir.valid() && dir != root_; dir = entries_[dir].parent) {
        const std::string_view name = names_.get(entries_[dir].name);
        if (!path.isEmpty()) path.prepend('/');
        path.prepend(QByteArrayView(name.data(), static_cast<qsizetype>(name.size())));
    }
    return path.isEmpty() ? QStringLiteral(".") : QString::fromUtf8(path);
}

QVariant DuplicatesModel::groupData(const DuplicateGroup &group, int column, int role) const {
    if (role != Qt::DisplayRole) return {};
    switch (column) {
    case NameColumn: {
        const std::string_view name = nameOf(group);
        return QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
    }
    case SizeColumn: return formatSizePrecise(group.size);
    case CopiesColumn: {
        const QString copies = QLocale().toString(group.copyCount);
        const uint32_t ticked = tickedIn(group);
        return ticked ? tr("%1 · %2 ticked").arg(copies, QLocale().toString(ticked)) : copies;
    }
    case SavingsColumn: return group.reclaimableBytes ? formatSizePrecise(group.reclaimableBytes) : QStringLiteral("—");
    default: return {};
    }
}

QVariant DuplicatesModel::fileData(const DuplicateGroup &group, uint32_t file, int column, int role) const {
    const DuplicateFile &info = result_.files[file];
    if (role == Qt::CheckStateRole && column == NameColumn) return ticked_[file] ? Qt::Checked : Qt::Unchecked;
    if (role == Qt::ToolTipRole && (column == NameColumn || column == FolderColumn))
        return QStringLiteral("<p style='white-space:pre'>%1</p>").arg(entryFullPath(entries_, names_, info.ref).toHtmlEscaped());

    if (column == CopiesColumn && (role == Qt::DisplayRole || role == Qt::ToolTipRole)) {
        // A group's files are sorted by copy.
        const auto links = std::ranges::equal_range(filesOf(group), info.copy, {}, &DuplicateFile::copy).size();
        const bool elsewhere = info.linkCount > links;
        if (role == Qt::DisplayRole) {
            QString text = tr("Copy %1").arg(QLocale().toString(info.copy + 1));
            if (links > 1) text += tr(" · hard link");
            if (elsewhere) text += tr(" · linked elsewhere");
            return text;
        }
        QStringList notes;
        if (links > 1)
            notes << tr("Hard links with the same number are one copy. It is freed only when all of them are removed.");
        if (elsewhere) notes << tr("This copy has another hard link outside these results, so removing it here frees no space.");
        return notes.isEmpty() ? QVariant() : QVariant(notes.join(QLatin1Char('\n')));
    }
    if (role != Qt::DisplayRole) return {};

    const DirEntry &entry = entries_[info.ref];
    switch (column) {
    case NameColumn: {
        const std::string_view name = names_.get(entry.name);
        return QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
    }
    case FolderColumn: return relativeFolder(entry.parent);
    case ModifiedColumn: {
        const int64_t minutes = info.identity.mtime.seconds / 60;
        return minutes > 0 && minutes <= UINT32_MAX ? formatModifiedMinutes(static_cast<uint32_t>(minutes)) : QString();
    }
    default: return {};
    }
}

bool DuplicatesModel::setData(const QModelIndex &index, const QVariant &value, int role) {
    if (ticksLocked_ || role != Qt::CheckStateRole || index.column() != NameColumn || !fileAt(index).valid()) return false;
    const DuplicateGroup &group = result_.groups[index.internalId() - 1];
    const uint32_t file = group.firstFile + static_cast<uint32_t>(index.row());
    const bool tick = value.toInt() == Qt::Checked;
    if (tick == (ticked_[file] != 0)) return true;
    if (tick && tickedIn(group) + 1 == group.fileCount) {
        emit lastFileKept();
        return false;
    }
    tickedBytes_ -= tickedBytesIn(group);
    ticked_[file] = tick;
    tickedBytes_ += tickedBytesIn(group);
    tickedCount_ += tick ? 1 : -1;
    emit dataChanged(index, index, {Qt::CheckStateRole});
    emit ticksChanged();
    return true;
}

QVariant DuplicatesModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation != Qt::Horizontal) return {};
    if (role == Qt::ToolTipRole && section == SavingsColumn)
        return tr("Upper bound for keeping one copy. Snapshots and reflink copies can already share the space.");
    if (role != Qt::DisplayRole) return {};
    switch (section) {
    case NameColumn: return tr("Name");
    case FolderColumn: return tr("Folder");
    case SizeColumn: return tr("Size");
    case CopiesColumn: return tr("Copies");
    case SavingsColumn: return tr("Frees up to");
    case ModifiedColumn: return tr("Modified");
    default: return {};
    }
}

Qt::ItemFlags DuplicatesModel::flags(const QModelIndex &index) const {
    if (!index.isValid()) return Qt::NoItemFlags;
    Qt::ItemFlags flags = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    if (index.internalId() == 0) return flags;
    flags |= Qt::ItemNeverHasChildren;
    if (index.column() == NameColumn) flags |= Qt::ItemIsUserCheckable;
    return flags;
}

} // namespace ldirstat
