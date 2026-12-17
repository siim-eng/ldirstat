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

// Poll after 64 work units to stay responsive when reading entries faults in pages.
// At 10 M files, filelistbench found similar throughput for intervals from 16 to 4096.
inline constexpr uint32_t kCancelCheckInterval = 64;

// Accumulates work between ticket checks. Disabled polls compile away.
template<bool kEnabled> class CancelPoll {
public:
    explicit CancelPoll(CancelTicket ticket)
        : ticket_(ticket) {}

    // Charge before doing the work. A charge that reaches or exceeds the remaining budget checks
    // the ticket once and resets the budget. Returns true if that check observes cancellation.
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
