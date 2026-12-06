#include <gtest/gtest.h>

#include "thermolog/acquisition/deadline_scheduler.hpp"

namespace thermolog {
namespace {

constexpr std::int64_t kStart = 5'000'000;
constexpr std::int64_t kPeriod = 100'000;
constexpr std::int64_t kTolerance = 5'000;

TEST(DeadlineScheduler, ProducesSlotsOnAbsoluteGrid) {
    DeadlineScheduler s(kStart, kPeriod, kTolerance);
    DeadlineScheduler::Slot slot;
    for (std::uint64_t k = 0; k < 100; ++k) {
        // Wake with varying latency; deadlines must not drift.
        const std::int64_t jitter = static_cast<std::int64_t>((k * 37) % 900);
        ASSERT_TRUE(s.on_wakeup(kStart + static_cast<std::int64_t>(k) * kPeriod + jitter, slot));
        EXPECT_EQ(slot.sequence, k);
        EXPECT_EQ(slot.scheduled_us, kStart + static_cast<std::int64_t>(k) * kPeriod);
        EXPECT_EQ(slot.lateness_us, jitter);
        EXPECT_FALSE(slot.late);
        EXPECT_EQ(slot.skipped_count, 0U);
    }
    EXPECT_EQ(s.acquired_slots(), 100U);
    EXPECT_EQ(s.next_deadline_us(), kStart + 100 * kPeriod);
}

TEST(DeadlineScheduler, IgnoresEarlyAndDuplicateWakeups) {
    DeadlineScheduler s(kStart, kPeriod, kTolerance);
    DeadlineScheduler::Slot slot;
    EXPECT_FALSE(s.on_wakeup(kStart - 1, slot));
    ASSERT_TRUE(s.on_wakeup(kStart, slot));
    EXPECT_FALSE(s.on_wakeup(kStart + 10, slot));  // slot 0 already taken
    EXPECT_FALSE(s.on_wakeup(kStart + kPeriod - 1, slot));
    ASSERT_TRUE(s.on_wakeup(kStart + kPeriod, slot));
    EXPECT_EQ(slot.sequence, 1U);
}

TEST(DeadlineScheduler, FlagsLateSlotsBeyondTolerance) {
    DeadlineScheduler s(kStart, kPeriod, kTolerance);
    DeadlineScheduler::Slot slot;
    ASSERT_TRUE(s.on_wakeup(kStart + kTolerance, slot));
    EXPECT_FALSE(slot.late);
    ASSERT_TRUE(s.on_wakeup(kStart + kPeriod + kTolerance + 1, slot));
    EXPECT_TRUE(slot.late);
    EXPECT_EQ(s.late_slots(), 1U);
}

TEST(DeadlineScheduler, ReportsSkippedSlotsAfterLongStall) {
    DeadlineScheduler s(kStart, kPeriod, kTolerance);
    DeadlineScheduler::Slot slot;
    ASSERT_TRUE(s.on_wakeup(kStart, slot));
    // Task stalls for 350 ms: slots 1, 2, 3 are due; 1 and 2 are lost, 3 is acquired late.
    ASSERT_TRUE(s.on_wakeup(kStart + 3 * kPeriod + 50'000, slot));
    EXPECT_EQ(slot.sequence, 3U);
    EXPECT_EQ(slot.skipped_first, 1U);
    EXPECT_EQ(slot.skipped_count, 2U);
    EXPECT_TRUE(slot.late);
    EXPECT_EQ(s.skipped_slots(), 2U);
    EXPECT_EQ(s.next_sequence(), 4U);
}

TEST(DeadlineScheduler, SequenceCountsSlotsNotWakeups) {
    // 24 h at 10 Hz is 864 000 slots; the schedule must stay exact.
    DeadlineScheduler s(0, kPeriod, kTolerance);
    DeadlineScheduler::Slot slot;
    const std::int64_t day_us = 24LL * 3600 * 1'000'000;
    ASSERT_TRUE(s.on_wakeup(day_us, slot));
    EXPECT_EQ(slot.sequence, 864'000U);
    EXPECT_EQ(slot.scheduled_us, day_us);
    EXPECT_EQ(slot.skipped_count, 864'000U);
}

}  // namespace
}  // namespace thermolog
