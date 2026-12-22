#pragma once

#include <QWidget>

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "dedup/duplicatefinder.h"
#include "fileremoval.h"

class QAction;
class QCheckBox;
class QLabel;
class QMenu;
class QProgressBar;
class QPushButton;
class QTreeView;

namespace ldirstat {

class DuplicateSearch;
class DuplicatesModel;
class FileListHub;
class SizeLimitEdit;

// Non-modal "Find Duplicate Files" window for one directory. Nothing is read until Start is pressed.
// Track it with FileListHub::trackWindow(), which closes it before the stores change. Closing never
// waits for a blocked read. A removal started here keeps the window open and calls applyRemoval().
class DuplicatesWindow : public QWidget {
    Q_OBJECT

public:
    // `devices` are those of the scanned mounts.
    DuplicatesWindow(FileListHub &hub, EntryRef root, std::vector<std::string> devices);
    ~DuplicatesWindow() override;

    EntryRef root() const { return root_; }
    void applyRemoval(std::span<const EntryRef> removed, std::span<const DuplicateCheck> checks);
    // Ticks the results below a folder given by its path.
    void tickFolder(const QString &path);

signals:
    void removalRequested(std::vector<EntryRef> refs, std::vector<DuplicateCheck> checks, bool permanent);

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void buildSelectMenu(QMenu *menu);
    void buildFileActions();
    void onHeaderClicked(int section);
    void syncSortIndicator();
    void toggleSearch();
    void showProgress(const DedupProgress &progress);
    void showResult(const std::shared_ptr<DedupResult> &result, const QString &error);
    void updateStatus();
    void updateActions();
    void requestRemoval(bool permanent);
    void showContextMenu(QPoint pos);
    EntryRef currentFile() const;
    EntryRef folderAt(const QString &path) const;

    FileListHub &hub_;
    const EntryRef root_;
    const QString rootPath_;
    const std::vector<std::string> devices_;
    DuplicateSearch *search_ = nullptr;
    DuplicatesModel *model_ = nullptr;
    SizeLimitEdit *minimumSize_ = nullptr;
    QCheckBox *verifyCheck_ = nullptr;
    QPushButton *startButton_ = nullptr;
    QTreeView *tree_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QProgressBar *progressBar_ = nullptr;
    QLabel *tickedLabel_ = nullptr;
    QPushButton *selectButton_ = nullptr;
    QMenu *fileMenu_ = nullptr;
    QAction *showAction_ = nullptr;
    QAction *showInFileManagerAction_ = nullptr;
    QAction *copyPathAction_ = nullptr;
    QAction *trashAction_ = nullptr;
    QAction *deleteAction_ = nullptr;
    QString error_;
    bool searched_ = false;
    bool stopping_ = false; // Stop was pressed and the search has not finished yet
};

} // namespace ldirstat
