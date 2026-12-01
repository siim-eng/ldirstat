#include "filelistmodel.h"

#include "entrytooltip.h"

#include <string_view>
#include <utility>

namespace ldirstat {

namespace {

std::shared_ptr<const std::vector<uint32_t>> emptyRows() {
    static const auto empty = std::make_shared<const std::vector<uint32_t>>();
    return empty;
}

} // namespace

FileListModel::FileListModel(const DirEntryStore &entries, const NameStore &names, QObject *parent)
    : QAbstractTableModel(parent),
      entries_(entries),
      names_(names),
      rows_(emptyRows()) {}

void FileListModel::setSource(std::shared_ptr<const FileIndex> index, uint32_t rootDir) {
    beginResetModel();
    index_ = std::move(index);
    rootRef_ = index_ && rootDir < index_->dirCount() ? index_->dirRef(rootDir) : kNoEntry;
    rows_ = emptyRows();
    endResetModel();
}

void FileListModel::setRows(std::shared_ptr<const std::vector<uint32_t>> rows) {
    beginResetModel();
    rows_ = rows ? std::move(rows) : emptyRows();
    endResetModel();
}

void FileListModel::clear() {
    beginResetModel();
    rows_ = emptyRows();
    index_.reset();
    rootRef_ = kNoEntry;
    endResetModel();
}

int FileListModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : static_cast<int>(rows_->size());
}

int FileListModel::columnCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : ColumnCount;
}

QString FileListModel::folderPath(EntryRef file) const {
    // Parent path relative to the window root; empty for files directly in the root. Two walks up the
    // parents: one measures, one fills the string from the end, so any depth costs one allocation.
    const EntryRef first = entries_[file].parent;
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
    return QString::fromUtf8(path.data(), static_cast<qsizetype>(path.size()));
}

QVariant FileListModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || !index_ || index.row() < 0 || static_cast<size_t>(index.row()) >= rows_->size()) return {};

    const EntryRef ref = index_->fileRef((*rows_)[static_cast<size_t>(index.row())]);
    const DirEntry &entry = entries_[ref];

    switch (role) {
    case Qt::DisplayRole:
        switch (index.column()) {
        case NameColumn: {
            const std::string_view name = names_.get(entry.name);
            return QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
        }
        case FolderColumn: return folderPath(ref);
        case SizeColumn: return formatSizePrecise(entry.allocatedSize);
        // The scanner fills mtime and links only for regular files.
        case ModifiedColumn:
            if (!entry.isFile() || entry.modifiedMinutes() == 0) return {};
            return formatModifiedMinutes(entry.modifiedMinutes());
        case LinksColumn:
            if (!entry.isFile()) return {};
            return QString::number(entry.hardLinks);
        default: return {};
        }
    case Qt::ToolTipRole: return entryTooltip(entries_, names_, ref);
    case Qt::TextAlignmentRole:
        if (index.column() == SizeColumn || index.column() == LinksColumn)
            return QVariant::fromValue(Qt::AlignRight | Qt::AlignVCenter);
        return QVariant::fromValue(Qt::AlignLeft | Qt::AlignVCenter);
    default: return {};
    }
}

QVariant FileListModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation != Qt::Horizontal) return {};

    if (role == Qt::DisplayRole) {
        switch (section) {
        case NameColumn: return tr("Name");
        case FolderColumn: return tr("Folder");
        case SizeColumn: return tr("Size");
        case ModifiedColumn: return tr("Modified");
        case LinksColumn: return tr("Links");
        default: return {};
        }
    }
    if (role == Qt::ToolTipRole) {
        switch (section) {
        case FolderColumn: return tr("Parent folder relative to the listed folder");
        case SizeColumn: return tr("Size on disk");
        case ModifiedColumn: return tr("Later of modification and creation time");
        case LinksColumn: return tr("Hard links");
        default: return {};
        }
    }
    if (role == Qt::TextAlignmentRole && (section == SizeColumn || section == LinksColumn))
        return QVariant::fromValue(Qt::AlignRight | Qt::AlignVCenter);
    return {};
}

} // namespace ldirstat
