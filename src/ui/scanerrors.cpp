#include "scanerrors.h"

#include "entrytooltip.h"
#include "filelist/filelisthub.h"
#include "iconutil.h"
#include "scanproblems.h"

#include <QAbstractTableModel>
#include <QAction>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QTableView>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <limits>
#include <system_error>

namespace ldirstat {

bool unknownTotal(const DirEntry &entry) {
    return entry.hasDirectProblem() && entry.childCount == 0;
}

QString coverageWarning() {
    return QObject::tr("Scan incomplete. Counts and sizes cover only the entries that could be scanned.");
}

QString scanOperation(const DirEntry &entry) {
    switch (entry.flags & DirEntry::kDirectProblemMask) {
    case DirEntry::kStatFailedFlag: return QObject::tr("Read metadata");
    case DirEntry::kOpenFailedFlag: return QObject::tr("Open directory");
    case DirEntry::kReadFailedFlag: return QObject::tr("Read directory");
    case DirEntry::kTruncatedFlag: return QObject::tr("Directory partially scanned");
    case DirEntry::kNotScannedFlag: return QObject::tr("Directory not scanned");
    default: return {};
    }
}

QString scanReason(const DirEntry &entry) {
    if (!entry.hasDirectProblem()) return {};
    if (!entry.scanErrno) return QObject::tr("Scan entry limit reached");
    return QString::fromLocal8Bit(std::generic_category().message(entry.scanErrno).c_str());
}

QString scanSummary(const DirEntryStore &store, const ScanProblems &problems) {
    if (!problems.complete) return QObject::tr("Scan incomplete. Some problems could not be listed.");
    size_t metadata = 0, unreadable = 0, partial = 0, skipped = 0;
    for (EntryRef ref : problems.refs) {
        switch (store[ref].flags & DirEntry::kDirectProblemMask) {
        case DirEntry::kStatFailedFlag: ++metadata; break;
        case DirEntry::kOpenFailedFlag:
        case DirEntry::kReadFailedFlag: ++unreadable; break;
        case DirEntry::kTruncatedFlag: ++partial; break;
        case DirEntry::kNotScannedFlag: ++skipped; break;
        default: break;
        }
    }
    QStringList parts;
    if (unreadable)
        parts << (unreadable == 1 ? QObject::tr("1 directory read error")
                                  : QObject::tr("%1 directory read errors").arg(unreadable));
    if (metadata)
        parts << (metadata == 1 ? QObject::tr("1 entry missing metadata")
                                : QObject::tr("%1 entries missing metadata").arg(metadata));
    if (partial)
        parts << (partial == 1 ? QObject::tr("1 directory partially scanned")
                               : QObject::tr("%1 directories partially scanned").arg(partial));
    if (skipped)
        parts << (skipped == 1 ? QObject::tr("1 directory not scanned") : QObject::tr("%1 directories not scanned").arg(skipped));
    return QObject::tr("Scan incomplete — %1.").arg(parts.join(QStringLiteral(" · ")));
}

namespace {

class ScanErrorModel final : public QAbstractTableModel {
public:
    ScanErrorModel(FileListHub &hub, const ScanProblems &problems, QObject *parent)
        : QAbstractTableModel(parent),
          hub_(hub),
          problems_(problems) {}

    int rowCount(const QModelIndex &parent = {}) const override {
        return parent.isValid() ? 0 : static_cast<int>(std::min<size_t>(problems_.refs.size(), std::numeric_limits<int>::max()));
    }
    int columnCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : 3; }

    QVariant headerData(int section, Qt::Orientation orientation, int role) const override {
        if (role != Qt::DisplayRole || orientation != Qt::Horizontal) return {};
        switch (section) {
        case 0: return tr("Path");
        case 1: return tr("Operation");
        case 2: return tr("Reason");
        default: return {};
        }
    }

    QVariant data(const QModelIndex &index, int role) const override {
        if (!index.isValid() || (role != Qt::DisplayRole && role != Qt::ToolTipRole)) return {};
        const EntryRef ref = problems_.refs[index.row()];
        if (role == Qt::ToolTipRole) return entryTooltip(hub_.entries(), hub_.names(), ref);
        switch (index.column()) {
        case 0: return entryFullPath(hub_.entries(), hub_.names(), ref);
        case 1: return scanOperation(hub_.entries()[ref]);
        case 2: return scanReason(hub_.entries()[ref]);
        default: return {};
        }
    }

    void reveal(const QModelIndex &index) const {
        if (index.isValid()) hub_.requestShowEntry(problems_.refs[index.row()]);
    }

private:
    FileListHub &hub_;
    const ScanProblems &problems_;
};

} // namespace

ScanErrorBar::ScanErrorBar(FileListHub &hub, const ScanProblems &problems, QWidget *parent)
    : QWidget(parent),
      hub_(hub),
      problems_(problems),
      action_(new QAction(tr("Scan Errors…"), this)),
      summary_(new QLabel(this)) {
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(8, 3, 8, 3);
    auto *icon = new QLabel(this);
    icon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxWarning).pixmap(18));
    layout->addWidget(icon);
    summary_->setWordWrap(true);
    layout->addWidget(summary_, 1);
    auto *details = new QPushButton(tr("Details…"), this);
    connect(details, &QPushButton::clicked, action_, &QAction::trigger);
    connect(action_, &QAction::triggered, this, &ScanErrorBar::showDetails);
    layout->addWidget(details);
    auto *dismiss = new QToolButton(this);
    dismiss->setIcon(themedIcon(this, QStringLiteral("window-close-symbolic"), QStyle::SP_TitleBarCloseButton));
    dismiss->setToolTip(tr("Dismiss scan warning"));
    connect(dismiss, &QToolButton::clicked, this, &QWidget::hide);
    layout->addWidget(dismiss);
    reset();
}

void ScanErrorBar::reset() {
    action_->setVisible(false);
    hide();
}

void ScanErrorBar::refresh(bool reveal) {
    if (problems_.complete && problems_.refs.empty()) {
        reset();
        return;
    }
    summary_->setText(scanSummary(hub_.entries(), problems_) + tr(" Percentages use measured bytes."));
    action_->setVisible(true);
    if (reveal) show();
}

void ScanErrorBar::showDetails() {
    if (!action_->isVisible()) return;
    if (dialog_ && dialog_->isVisible()) {
        dialog_->showNormal();
        dialog_->raise();
        dialog_->activateWindow();
        return;
    }
    auto *dialog = new QDialog;
    dialog_ = dialog;
    hub_.trackWindow(dialog);
    dialog->setWindowTitle(tr("Scan Errors"));
    dialog->resize(860, 430);
    auto *layout = new QVBoxLayout(dialog);
    auto *summary = new QLabel(summary_->text(), dialog);
    summary->setWordWrap(true);
    layout->addWidget(summary);
    auto *table = new QTableView(dialog);
    auto *model = new ScanErrorModel(hub_, problems_, table);
    table->setModel(model);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setTextElideMode(Qt::ElideMiddle);
    table->verticalHeader()->hide();
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table->setColumnWidth(1, 200);
    table->setColumnWidth(2, 220);
    layout->addWidget(table);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    auto *reveal = buttons->addButton(tr("Show in Main Window"), QDialogButtonBox::ActionRole);
    reveal->setDefault(true);
    reveal->setEnabled(model->rowCount() > 0);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(table, &QTableView::clicked, model, &ScanErrorModel::reveal);
    connect(reveal, &QPushButton::clicked, table, [table, model] { model->reveal(table->currentIndex()); });
    // The hub closes windows before mutating the stores. Detach synchronously
    // because Qt may defer destruction of this top-level dialog.
    connect(dialog, &QDialog::finished, table, [table] { table->setModel(nullptr); });
    if (model->rowCount() > 0) table->setCurrentIndex(model->index(0, 0));
    table->setFocus();
    dialog->show();
}

} // namespace ldirstat
