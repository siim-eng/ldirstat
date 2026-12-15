#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>

#include "cancelticket.h"

namespace ldirstat::detail {

inline constexpr size_t kMinWorkPerThread = 32768;

inline uint32_t workerCount(int requested, size_t work) {
    return static_cast<uint32_t>(std::min<size_t>(std::max(requested, 1), 1 + work / kMinWorkPerThread));
}

template<class Work> void runWorkers(uint32_t threads, const Work &work) {
    if (threads <= 1) {
        work(0);
        return;
    }

    std::mutex mutex;
    std::exception_ptr failure;
    auto run = [&](uint32_t worker) {
        try {
            work(worker);
        } catch (...) {
            std::lock_guard lock(mutex);
            if (!failure) failure = std::current_exception();
        }
    };
    {
        // Join before inspecting failure, even if a later thread could not be started.
        std::vector<std::jthread> peers;
        peers.reserve(threads - 1);
        for (uint32_t worker = 1; worker < threads; ++worker)
            peers.emplace_back(run, worker);
        run(0);
    }
    if (failure) std::rethrow_exception(failure);
}

template<bool kEnabled, class Factory, class Task>
bool runTasks(uint32_t threads, size_t count, CancelTicket cancel, const Factory &makeState, const Task &task) {
    const CancelPoll<kEnabled> poll(cancel);

    // Claims need only be unique. Joining the workers publishes their results.
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    // Even an empty job constructs the caller's state and makes no task calls.
    const auto workers = static_cast<uint32_t>(std::max<size_t>(1, std::min<size_t>(threads, count)));
    runWorkers(workers, [&](uint32_t worker) {
        auto state = makeState(worker);
        while (!failed.load(std::memory_order_relaxed)) {
            const size_t index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= count) return;
            if (poll.cancelled() || !task(index, state)) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
        }
    });
    return !failed.load(std::memory_order_relaxed);
}

template<bool kEnabled, class Task> bool runTasks(uint32_t threads, size_t count, CancelTicket cancel, const Task &task) {
    return runTasks<kEnabled>(threads, count, cancel, [](uint32_t worker) { return worker; }, task);
}

template<bool kEnabled, uint32_t slice = kCancelCheckInterval, class Body>
bool forEachPolledSlice(uint32_t begin, uint32_t end, CancelPoll<kEnabled> &poll, const Body &body) {
    static_assert(slice > 0);
    while (begin < end) {
        const uint32_t count = kEnabled ? std::min(slice, end - begin) : end - begin;
        if (poll.charge(count)) return false;
        body(begin, begin + count);
        begin += count;
    }
    return true;
}

// Sequential copies and fills touch much less memory per item than entry lookups.
inline constexpr uint32_t kRowSlice = 1024;

// The caller reserves the combined size before concatenating worker outputs.
template<bool kEnabled, class T> bool appendRows(std::vector<T> &out, const std::vector<T> &source, CancelPoll<kEnabled> &poll) {
    const auto count = static_cast<uint32_t>(source.size());
    return forEachPolledSlice<kEnabled, kRowSlice>(0, count, poll, [&](uint32_t begin, uint32_t end) {
        out.insert(out.end(), source.data() + begin, source.data() + end);
    });
}

template<bool kEnabled>
bool appendRowRange(std::vector<uint32_t> &out, uint32_t begin, uint32_t end, CancelPoll<kEnabled> &poll) {
    if (begin >= end) return true;
    const size_t required = out.size() + (end - begin);
    if (required > out.capacity()) {
        // A subtree may exceed the estimate. Grow geometrically and poll while moving the existing prefix.
        const size_t capacity = std::max(required, out.size() * 2);
        if constexpr (kEnabled) {
            std::vector<uint32_t> grown;
            grown.reserve(capacity);
            if (!appendRows(grown, out, poll)) return false;
            out.swap(grown);
        } else {
            out.reserve(capacity);
        }
    }
    return forEachPolledSlice<kEnabled, kRowSlice>(begin, end, poll, [&](uint32_t first, uint32_t last) {
        const size_t offset = out.size();
        out.resize(offset + (last - first));
        std::iota(out.begin() + offset, out.end(), first);
    });
}

template<bool kEnabled> bool allocateRows(std::vector<uint32_t> &out, size_t count, CancelTicket cancel) {
    if constexpr (!kEnabled) {
        out.resize(count);
        return true;
    }
    constexpr size_t block = 262144;
    out.reserve(count);
    while (out.size() < count) {
        if (cancel.cancelled()) return false;
        out.resize(std::min(count, out.size() + block));
    }
    return true;
}

} // namespace ldirstat::detail
