#pragma once

#include <atomic>
#include <cstdint>

namespace ldirstat {

// Cooperative stop signal for long core jobs (file index build, file list filter and sort).
// The owner keeps one std::atomic<uint64_t> and bumps it on window close or a new query. A job started
// with `ticket` stops partway once *current != ticket. The job never waits for the owner.
// A null `current` never cancels and selects the code paths with the checks compiled out.
struct CancelTicket {
    const std::atomic<uint64_t> *current = nullptr;
    uint64_t ticket = 0;

    bool enabled() const { return current != nullptr; }
    bool cancelled() const { return current != nullptr && current->load(std::memory_order_relaxed) != ticket; }
};

// Work units (entries visited, names matched, rows gathered) between two loads of the ticket.
// Measured with bench/filelistbench at 10 M files: the on/off difference of the index build, the text
// filter and the sort gather stays within run-to-run noise (about +-5 %) for every interval from 16 to
// 4096, because a relaxed load of an uncontended line costs less than one entry read. 64 keeps a check
// within one or two 4 KiB pages of entries or names, which bounds the latency when every page faults.
inline constexpr uint32_t kCancelCheckInterval = 64;

// Charges work and loads the ticket at most once per kCancelCheckInterval units.
// With kEnabled == false every call compiles to nothing.
template<bool kEnabled> class CancelPoll {
public:
    explicit CancelPoll(CancelTicket ticket)
        : ticket_(ticket) {}

    // Call before doing `units` of work (keep units <= kCancelCheckInterval). Returns true once cancelled.
    bool charge(uint32_t units) {
        if constexpr (!kEnabled) {
            (void)units;
            return false;
        } else {
            if (units < budget_) {
                budget_ -= units;
                return false;
            }
            budget_ = kCancelCheckInterval;
            return ticket_.cancelled();
        }
    }

    // Unconditional check, for coarse task boundaries.
    bool cancelled() const {
        if constexpr (!kEnabled)
            return false;
        else
            return ticket_.cancelled();
    }

private:
    CancelTicket ticket_;
    uint32_t budget_ = kCancelCheckInterval;
};

} // namespace ldirstat
