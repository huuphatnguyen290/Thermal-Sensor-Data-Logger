#pragma once

#include <cstdint>

namespace thermolog {

// Absolute periodic schedule: slot k is due at start + k * period on the
// monotonic clock. Deadlines are computed from the slot index, never by adding
// the period to "now", so scheduling latency does not accumulate into drift.
//
// The platform layer (GPTimer on the ESP32, a sleeping thread on the host)
// wakes the acquisition task; the task calls on_wakeup() with the current
// monotonic time and acquires the slot it returns. If the task was delayed by
// more than a whole period, the skipped slots are reported so they can be
// recorded as explicit gaps instead of disappearing.
class DeadlineScheduler {
public:
    DeadlineScheduler(std::int64_t start_us, std::int64_t period_us,
                      std::int64_t late_tolerance_us);

    struct Slot {
        std::uint64_t sequence = 0;
        std::int64_t scheduled_us = 0;
        std::int64_t lateness_us = 0;     // now - scheduled (>= 0 once due)
        bool late = false;                // lateness exceeded the tolerance
        std::uint64_t skipped_first = 0;  // first skipped sequence (if skipped_count > 0)
        std::uint32_t skipped_count = 0;  // slots that can no longer be acquired
    };

    // Returns false if no new slot is due yet (spurious or early wakeup).
    // Otherwise returns the most recent due slot; any older, never-acquired
    // slots are reported as skipped.
    bool on_wakeup(std::int64_t now_us, Slot& slot);

    // Absolute deadline of the next slot that has not been acquired.
    std::int64_t next_deadline_us() const;

    std::uint64_t next_sequence() const { return next_sequence_; }
    std::int64_t period_us() const { return period_us_; }
    std::int64_t start_us() const { return start_us_; }
    std::int64_t deadline_of(std::uint64_t sequence) const;

    std::uint64_t acquired_slots() const { return acquired_; }
    std::uint64_t skipped_slots() const { return skipped_; }
    std::uint64_t late_slots() const { return late_; }

private:
    std::int64_t start_us_;
    std::int64_t period_us_;
    std::int64_t late_tolerance_us_;
    std::uint64_t next_sequence_ = 0;
    std::uint64_t acquired_ = 0;
    std::uint64_t skipped_ = 0;
    std::uint64_t late_ = 0;
};

}  // namespace thermolog
