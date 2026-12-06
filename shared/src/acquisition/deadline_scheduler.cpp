#include "thermolog/acquisition/deadline_scheduler.hpp"

namespace thermolog {

DeadlineScheduler::DeadlineScheduler(std::int64_t start_us, std::int64_t period_us,
                                     std::int64_t late_tolerance_us)
    : start_us_(start_us),
      period_us_(period_us > 0 ? period_us : 1),
      late_tolerance_us_(late_tolerance_us) {
}

std::int64_t DeadlineScheduler::deadline_of(std::uint64_t sequence) const {
    return start_us_ + static_cast<std::int64_t>(sequence) * period_us_;
}

std::int64_t DeadlineScheduler::next_deadline_us() const {
    return deadline_of(next_sequence_);
}

bool DeadlineScheduler::on_wakeup(std::int64_t now_us, Slot& slot) {
    if (now_us < deadline_of(next_sequence_)) {
        return false;
    }
    // Most recent slot whose deadline has passed.
    const auto due = static_cast<std::uint64_t>((now_us - start_us_) / period_us_);

    slot = Slot{};
    slot.sequence = due;
    slot.scheduled_us = deadline_of(due);
    slot.lateness_us = now_us - slot.scheduled_us;
    slot.late = slot.lateness_us > late_tolerance_us_;
    if (due > next_sequence_) {
        slot.skipped_first = next_sequence_;
        slot.skipped_count = static_cast<std::uint32_t>(due - next_sequence_);
        skipped_ += slot.skipped_count;
    }
    if (slot.late) {
        ++late_;
    }
    ++acquired_;
    next_sequence_ = due + 1;
    return true;
}

}  // namespace thermolog
