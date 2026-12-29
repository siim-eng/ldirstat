#include "duplicatesearch.h"

#include "filesystem.h"

#include <QMetaObject>

#include <algorithm>
#include <atomic>
#include <exception>
#include <latch>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace ldirstat {

struct DuplicateSearch::State {
    std::atomic<uint64_t> cancel{0};
    std::latch storesReleased{1};
    std::mutex mutex;
    DuplicateSearch *receiver = nullptr; // guarded by mutex, cleared by abandon()

    CancelTicket ticket() const { return {&cancel, 0}; }

    // Queues `call` for the GUI thread unless the search was abandoned. Qt drops queued calls when the
    // receiver is destroyed. The check in the lambda drops those of an abandoned earlier run.
    template<class Call> static void post(const std::shared_ptr<State> &state, Call call) {
        const std::lock_guard lock(state->mutex);
        DuplicateSearch *receiver = state->receiver;
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [receiver, state, call = std::move(call)] {
            if (receiver->state_ == state) call(*receiver);
        }, Qt::QueuedConnection);
    }
};

namespace {

constexpr int kDefaultWorkers = 4;

int workerCount(const std::vector<std::string> &devices) {
    // Parallel reads make an HDD seek constantly.
    const bool hdd =
        std::ranges::any_of(devices, [](const std::string &device) { return isRotationalDevice(device).value_or(false); });
    return hdd ? 1 : kDefaultWorkers;
}

} // namespace

DuplicateSearch::DuplicateSearch(const DirEntryStore &entries, const NameStore &names, const ScanInfo &scan, QObject *parent)
    : QObject(parent),
      entries_(entries),
      names_(names),
      scan_(scan) {}

DuplicateSearch::~DuplicateSearch() {
    abandon();
}

void DuplicateSearch::start(Request request) {
    if (state_ || scan_.readOnly()) return;
    const auto state = std::make_shared<State>();
    state->receiver = this;
    state_ = state;
    const auto finish = [](const std::shared_ptr<State> &target, std::shared_ptr<DedupResult> result, QString error) {
        State::post(target, [result = std::move(result), error = std::move(error)](DuplicateSearch &search) {
            search.state_.reset();
            emit search.finished(result, error);
        });
    };

    const auto work = [state, finish, request = std::move(request), &entries = entries_, &names = names_] {
        auto result = std::make_shared<DedupResult>();
        QString error;
        try {
            DedupCandidates candidates;
            {
                // Release the stores on every way out, including an exception.
                struct Release {
                    std::latch &latch;
                    ~Release() { latch.count_down(); }
                } release{state->storesReleased};
                candidates = collectDuplicateCandidates(entries, names, request.root, request.minSize, state->ticket());
            }
            const DedupOptions options{.verifyBytes = request.verifyBytes, .workers = workerCount(request.devices)};
            const auto report = [&state](const DedupProgress &progress) {
                State::post(state, [progress](DuplicateSearch &search) { emit search.progress(progress); });
            };
            *result = findDuplicates(std::move(candidates), options, report, state->ticket());
        } catch (const std::exception &e) {
            error = QString::fromLocal8Bit(e.what());
        }
        finish(state, std::move(result), std::move(error));
    };
    try {
        std::thread(work).detach();
    } catch (const std::system_error &e) {
        state->storesReleased.count_down();
        finish(state, std::make_shared<DedupResult>(), QString::fromLocal8Bit(e.what()));
    }
}

void DuplicateSearch::stop() {
    if (state_) ++state_->cancel;
}

void DuplicateSearch::abandon() {
    if (!state_) return;
    ++state_->cancel;
    state_->storesReleased.wait();
    {
        const std::lock_guard lock(state_->mutex);
        state_->receiver = nullptr;
    }
    state_.reset();
}

} // namespace ldirstat
