#pragma once

// Worker pool and polled row helpers shared by the filter and the sort. Internal to src/core/filelist:
// the UI does not include this header.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>

#include "cancelticket.h"

namespace ldirstat::detail {

// Jobs with less work than this per thread use fewer threads; tiny jobs run on the calling thread only.
inline constexpr size_t kMinWorkPerThread = size_t(1) << 15u;

inline uint32_t workerCount(int requested, size_t work) {
    const size_t byWork = work / kMinWorkPerThread + 1;
    const auto wanted = static_cast<size_t>(std::max(requested, 1));
    return static_cast<uint32_t>(std::min(wanted, byWork));
}

// Runs fn(worker) for worker in [0, threads): worker 0 on the calling thread, the rest on std::jthreads
// that are joined before return. The first exception of any worker is rethrown after the join.
template<typename Fn> void runWorkers(uint32_t threads, const Fn &fn) {
    if (threads <= 1) {
        fn(0u);
        return;
    }
    std::exception_ptr error;
    std::mutex errorMutex;
    auto guarded = [&](uint32_t worker) {
        try {
            fn(worker);
        } catch (...) {
            std::lock_guard lock(errorMutex);
            if (!error) error = std::current_exception();
        }
    };
    {
        std::vector<std::jthread> workers;
        workers.reserve(threads - 1);
        for (uint32_t worker = 1; worker < threads; ++worker)
            workers.emplace_back(guarded, worker);
        guarded(0u);
    }
    if (error) std::rethrow_exception(error);
}

// Each worker creates its state once on its own thread and reuses it for every task it claims.
// Returns false if a worker sees cancellation before a task or the task itself returns false.
template<bool kCancellable, typename MakeState, typename Task>
bool runTasks(uint32_t threads, size_t taskCount, CancelTicket cancel, const MakeState &makeState, const Task &task) {
    std::atomic<size_t> next{0};
    std::atomic<bool> stopped{false};
    const auto used = static_cast<uint32_t>(std::clamp<size_t>(taskCount, 1, std::max<uint32_t>(threads, 1)));
    runWorkers(used, [&](uint32_t worker) {
        auto state = makeState(worker);
        for (size_t t = next.fetch_add(1, std::memory_order_relaxed); t < taskCount;
             t = next.fetch_add(1, std::memory_order_relaxed)) {
            if constexpr (kCancellable) {
                if (stopped.load(std::memory_order_relaxed) || cancel.cancelled()) {
                    stopped.store(true, std::memory_order_relaxed);
                    return;
                }
            }
            if (!task(t, state)) {
                stopped.store(true, std::memory_order_relaxed);
                return;
            }
        }
    });
    return !stopped.load(std::memory_order_relaxed);
}

// Use the worker index as the task's state.
template<bool kCancellable, typename Task>
bool runTasks(uint32_t threads, size_t taskCount, CancelTicket cancel, const Task &task) {
    return runTasks<kCancellable>(threads, taskCount, cancel, std::identity{}, task);
}

// Calls body(sliceBegin, sliceEnd) over [begin, end) in slices of kSlice, charging `poll` before each slice.
// Returns false when cancelled.
template<bool kCancellable, uint32_t kSlice = kCancelCheckInterval, typename Body>
bool forEachPolledSlice(uint32_t begin, uint32_t end, CancelPoll<kCancellable> &poll, const Body &body) {
    while (begin < end) {
        const uint32_t sliceEnd = (!kCancellable || end - begin <= kSlice) ? end : begin + kSlice;
        if (poll.charge(sliceEnd - begin)) return false;
        body(begin, sliceEnd);
        begin = sliceEnd;
    }
    return true;
}

// Appends begin, begin + 1, ..., end - 1 to out. Returns false when cancelled.
template<bool kCancellable>
bool appendRowRange(std::vector<uint32_t> &out, uint32_t begin, uint32_t end, CancelPoll<kCancellable> &poll) {
    // Writing a row number costs far less than reading an entry: poll per 16 intervals (16 KiB of rows).
    constexpr uint32_t kSlice = kCancelCheckInterval * 16;
    // Callers reserve the most rows they can append, so this growth (an unpolled copy) is only a fallback.
    if (out.capacity() < out.size() + (end - begin)) out.reserve(std::max(out.capacity() * 2, out.size() + (end - begin)));
    return forEachPolledSlice<kCancellable, kSlice>(begin, end, poll, [&](uint32_t sliceBegin, uint32_t sliceEnd) {
        const size_t old = out.size();
        out.resize(old + (sliceEnd - sliceBegin));
        std::iota(out.begin() + static_cast<std::ptrdiff_t>(old), out.end(), sliceBegin);
    });
}

// Appends rows (row numbers or their tier bytes) to out in polled slices. Returns false when cancelled.
template<bool kCancellable, typename T>
bool appendRows(std::vector<T> &out, const std::vector<T> &rows, CancelPoll<kCancellable> &poll) {
    constexpr size_t kSlice = size_t(kCancelCheckInterval) * 16; // a plain copy is cheap per row
    for (size_t pos = 0; pos < rows.size();) {
        const size_t sliceEnd = (!kCancellable || rows.size() - pos <= kSlice) ? rows.size() : pos + kSlice;
        if (poll.cancelled()) return false;
        out.insert(out.end(),
                   rows.begin() + static_cast<std::ptrdiff_t>(pos),
                   rows.begin() + static_cast<std::ptrdiff_t>(sliceEnd));
        pos = sliceEnd;
    }
    return true;
}

// Resizes an empty vector to n zeroed rows in polled slices. Returns false when cancelled.
template<bool kCancellable> bool allocateRows(std::vector<uint32_t> &out, size_t n, CancelTicket cancel) {
    constexpr size_t kSlice = size_t(1) << 18u;
    out.reserve(n);
    while (out.size() < n) {
        if constexpr (kCancellable) {
            if (cancel.cancelled()) return false;
        }
        out.resize(kCancellable ? std::min(n, out.size() + kSlice) : n);
    }
    return true;
}

} // namespace ldirstat::detail
