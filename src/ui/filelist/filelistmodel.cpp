#include "filelistmodel.h"

#include "entrytooltip.h"

#include <QFont>
#include <QFontDatabase>
#include <QLocale>

#include <utility>

namespace ldirstat {

namespace {

constexpr int kOwnerColumns = 2; // Owner and Group

} // namespace

FileListModel::FileListModel(const DirEntryStore &entries, const NameStore &names, const ScanInfo &scan, QObject *parent)
    : QAbstractTableModel(parent),
      entries_(entries),
      names_(names),
      scan_(scan),
      hasOwners_(scan.origin != ScanInfo::Origin::Saved),
      snapshot_(FileListSnapshot::empty()) {}

int FileListModel::sectionOf(Column column) const {
    return hasOwners_ || column < OwnerColumn ? column : column - kOwnerColumns;
}

int FileListModel::columnAt(int section) const {
    return hasOwners_ || section < OwnerColumn ? section : section + kOwnerColumns;
}

SortKey FileListModel::sortKeyFor(int section) const {
    switch (columnAt(section)) {
    case NameColumn: return SortKey::Name;
    case FolderColumn: return SortKey::Folder;
    case SizeColumn: return SortKey::Size;
    case ModifiedColumn: return SortKey::Modified;
    case LinksColumn: return SortKey::Links;
    case OwnerColumn: return SortKey::Owner;
    case GroupColumn: return SortKey::Group;
    case PermissionsColumn: return SortKey::Permissions;
    default: return SortKey::None;
    }
}

int FileListModel::sectionFor(SortKey key) const {
    switch (key) {
    case SortKey::Name: return NameColumn;
    case SortKey::Folder: return FolderColumn;
    case SortKey::Modified: return ModifiedColumn;
    case SortKey::Links: return LinksColumn;
    case SortKey::Owner: return OwnerColumn;
    case SortKey::Group: return GroupColumn;
    case SortKey::Permissions: return sectionOf(PermissionsColumn);
    default: return SizeColumn;
    }
}

void FileListModel::setSource(std::shared_ptr<const FileIndex> index, uint32_t rootDir) {
    beginResetModel();
    index_ = std::move(index);
    rootRef_ = index_ && rootDir < index_->dirCount() ? index_->dirRef(rootDir) : kNoEntry;
    snapshot_ = FileListSnapshot::empty();
    rowMap_ = {};
    endResetModel();
}

void FileListModel::setSnapshot(std::shared_ptr<const FileListSnapshot> snapshot) {
    beginResetModel();
    snapshot_ = snapshot ? std::move(snapshot) : FileListSnapshot::empty();
    rowMap_ = FileListRowMap(snapshot_->strip.size(), snapshot_->rows->size());
    endResetModel();
}

void FileListModel::clear() {
    beginResetModel();
    snapshot_ = FileListSnapshot::empty();
    rowMap_ = {};
    index_.reset();
    rootRef_ = kNoEntry;
    endResetModel();
}

int FileListModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : static_cast<int>(rowMap_.size());
}

int FileListModel::columnCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : sectionOf(ColumnCount);
}

std::optional<uint32_t> FileListModel::fileRowAt(int viewRow) const {
    if (!index_ || viewRow < 0 || static_cast<size_t>(viewRow) >= rowMap_.size()) return std::nullopt;
    const FileListRowMap::Row row = rowMap_.at(static_cast<size_t>(viewRow));
    switch (row.kind) {
    case FileListRowMap::Kind::Strip: return snapshot_->strip[row.index];
    case FileListRowMap::Kind::Main: return (*snapshot_->rows)[row.index];
    default: return std::nullopt;
    }
}

std::string FileListModel::folderPathUtf8(uint32_t fileRow) const {
    // Parent path relative to the window root; empty for files directly in the root. Two walks up the
    // parents: one measures, one fills the string from the end, so any depth costs one allocation.
    const EntryRef first = entries_[index_->fileRef(fileRow)].parent;
    size_t length = 0;
    for (EntryRef dir = first; dir.valid() && dir != rootRef_; dir = entries_[dir].parent)
        length += names_.get(entries_[dir].name).size() + 1;
    if (length == 0) return {};

    std::string path(length - 1, '/');
    size_t end = path.size();
    for (EntryRef dir = first; dir.valid() && dir != rootRef_; dir = entries_[dir].parent) {
        const std::string_view name = names_.get(entries_[dir].name);
        end -= name.size();
        name.copy(path.data() + end, name.size());
        if (end > 0) --end; // keep the '/' before this component
    }
    return path;
}

std::string_view FileListModel::fileName(uint32_t fileRow) const {
    return names_.get(entries_[index_->fileRef(fileRow)].name);
}

QVariant FileListModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || !index_ || index.row() < 0 || static_cast<size_t>(index.row()) >= rowMap_.size()) return {};
    const std::optional<uint32_t> fileRow = fileRowAt(index.row());
    if (!fileRow) return sectionData(rowMap_.at(static_cast<size_t>(index.row())).kind, index.column(), role);
    return fileData(*fileRow, columnAt(index.column()), role);
}

QVariant FileListModel::fileData(uint32_t fileRow, int column, int role) const {
    const EntryRef ref = index_->fileRef(fileRow);
    const DirEntry &entry = entries_[ref];

    switch (role) {
    case Qt::DisplayRole:
        switch (column) {
        case NameColumn: {
            const std::string_view name = names_.get(entry.name);
            return QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
        }
        case FolderColumn: return QString::fromStdString(folderPathUtf8(fileRow));
        case SizeColumn: return entry.hasUnknownSize() ? QStringLiteral("?") : formatSizePrecise(entry.allocatedSize);
        // The scanner fills mtime and links only for regular files.
        case ModifiedColumn:
            if (!entry.isFile() || entry.modifiedMinutes() == 0) return {};
            return formatModifiedMinutes(entry.modifiedMinutes());
        case LinksColumn:
            if (!entry.isFile() || entry.hasDirectProblem()) return {};
            return QString::number(entry.hardLinks);
        // mode 0: the entry could not be stat'ed, so uid and gid are not known either.
        case OwnerColumn: return entry.mode == 0 || entry.uid == DirEntry::kUnknownOwner ? QVariant() : ownerName(entry.uid);
        case GroupColumn: return entry.mode == 0 || entry.gid == DirEntry::kUnknownOwner ? QVariant() : groupName(entry.gid);
        case PermissionsColumn: return entry.mode == 0 ? QVariant() : formatPermissions(entry.mode);
        default: return {};
        }
    case Qt::FontRole:
        if (column == PermissionsColumn) return QFontDatabase::systemFont(QFontDatabase::FixedFont);
        return {};
    case Qt::ToolTipRole: return entryTooltip(entries_, names_, ref);
    case Qt::TextAlignmentRole:
        if (column == SizeColumn || column == LinksColumn) return QVariant::fromValue(Qt::AlignRight | Qt::AlignVCenter);
        return QVariant::fromValue(Qt::AlignLeft | Qt::AlignVCenter);
    default: return {};
    }
}

// Section rows span every column (FileListWindow sets the spans), so only column 0 has content.
QVariant FileListModel::sectionData(FileListRowMap::Kind kind, int column, int role) const {
    if (column != 0) return {};
    if (role == Qt::FontRole) {
        QFont font;
        font.setBold(true);
        return font;
    }
    if (role != Qt::DisplayRole) return {};
    if (kind == FileListRowMap::Kind::StripSection) return tr("Best name matches");

    const SortSpec sort = snapshot_->sort;
    const QString order = headerData(sectionFor(sort.key), Qt::Horizontal, Qt::DisplayRole).toString()
                          + (sort.descending ? QStringLiteral(" ↓") : QStringLiteral(" ↑"));
    return tr("All %1 matches · %2").arg(QLocale().toString(static_cast<qulonglong>(snapshot_->rows->size())), order);
}

Qt::ItemFlags FileListModel::flags(const QModelIndex &index) const {
    // Section rows are skipped by keyboard navigation and select-all, and ignore clicks.
    if (index.isValid() && static_cast<size_t>(index.row()) < rowMap_.size()
        && rowMap_.at(static_cast<size_t>(index.row())).isSection())
        return Qt::NoItemFlags;
    return QAbstractTableModel::flags(index);
}

QVariant FileListModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation != Qt::Horizontal) return {};

    const int column = columnAt(section);
    if (role == Qt::DisplayRole) {
        switch (column) {
        case NameColumn: return tr("Name");
        case FolderColumn: return tr("Folder");
        case SizeColumn: return tr("Size");
        case ModifiedColumn: return tr("Modified");
        case LinksColumn: return tr("Links");
        case OwnerColumn: return tr("Owner");
        case GroupColumn: return tr("Group");
        case PermissionsColumn: return tr("Permissions");
        default: return {};
        }
    }
    if (role == Qt::ToolTipRole) {
        switch (column) {
        case FolderColumn: return tr("Parent folder relative to the listed folder; sorts in folder tree order, then by name");
        case SizeColumn: return tr("Size on disk");
        case ModifiedColumn:
            return scan_.hasCreationTimes() ? tr("Later of modification and creation time")
                                            : tr("Modification time, as saved in the file");
        case LinksColumn: return tr("Hard links");
        case OwnerColumn: return tr("Owning user; sorts by user ID");
        case GroupColumn: return tr("Owning group; sorts by group ID");
        case PermissionsColumn: return tr("Permission bits, as in ls -l");
        default: return {};
        }
    }
    if (role == Qt::TextAlignmentRole && (column == SizeColumn || column == LinksColumn))
        return QVariant::fromValue(Qt::AlignRight | Qt::AlignVCenter);
    return {};
}

} // namespace ldirstat
