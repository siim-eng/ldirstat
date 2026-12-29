#pragma once

#include <QObject>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "dedup/duplicatefinder.h"
#include "scaninfo.h"

namespace ldirstat {

// Runs one duplicate search at a time on its own thread and reports on the GUI thread. Use from the GUI
// thread only.
//
// A read from a dead network share cannot be interrupted, so the thread is never joined: abandon() only
// waits until it has stopped reading the stores, which involves no disk I/O. Everything the thread uses
// after that belongs to a shared state object.
class DuplicateSearch : public QObject {
    Q_OBJECT

public:
    struct Request {
        EntryRef root;
        uint64_t minSize = 0;
        bool verifyBytes = false;
        std::vector<std::string> devices; // of the scanned mounts. One HDD limits the search to one worker.
    };

    // `scan` describes the scan in the stores and must stay current.
    DuplicateSearch(const DirEntryStore &entries, const NameStore &names, const ScanInfo &scan, QObject *parent = nullptr);
    ~DuplicateSearch() override;

    // Ignored while a search is running, and for a saved scan, whose paths can lead to other files.
    void start(Request request);
    // Finishes early with the groups found so far. finished() follows once the current reads return.
    void stop();
    // Cancels without a result. Afterwards the stores may change, even if a read is still blocked.
    void abandon();
    bool running() const { return state_ != nullptr; }

signals:
    void progress(const ldirstat::DedupProgress &progress);
    // `error` is empty unless the search failed, for example out of memory.
    void finished(const std::shared_ptr<ldirstat::DedupResult> &result, const QString &error);

private:
    struct State;

    const DirEntryStore &entries_;
    const NameStore &names_;
    const ScanInfo &scan_;
    std::shared_ptr<State> state_;
};

} // namespace ldirstat
