#include "thermolog/acquisition/frame_assembler.hpp"

#include <thread>

#include <gtest/gtest.h>

#include "thermolog/acquisition/spsc_ring.hpp"

namespace thermolog {
namespace {

// Scripted driver for pipeline tests.
class FakeDriver final : public ISensorDriver {
public:
    bool initialize() override { return true; }
    bool read_frame(std::int64_t trigger_us, DriverFrame& out) override {
        if (fail_next) {
            fail_next = false;
            return false;
        }
        ++counter;
        for (std::size_t i = 0; i < kChannelCount; ++i) {
            out.channels[i].temperature_celsius = 20.0 + static_cast<double>(i);
            out.channels[i].conversion_counter = counter;
            out.channels[i].hw_flags = 0;
        }
        out.channels[2].hw_flags = hw_flags::kOpenCircuit;
        out.cold_junction_celsius = 23.5;
        out.cold_junction_valid = true;
        out.sample_timestamp_us = trigger_us - 1'250;  // e.g. filter group delay
        out.sample_uncertainty_us = 200;
        out.channel_skew_us = 40;
        return true;
    }
    bool is_simulated() const override { return true; }
    const char* name() const override { return "fake"; }

    bool fail_next = false;
    std::uint32_t counter = 0;
};

class FixedMapper final : public ITimeMapper {
public:
    Mapping to_utc(std::int64_t monotonic_us) const override {
        return {monotonic_us + 1'700'000'000'000'000LL, 500, ClockSyncStatus::SntpSynchronized};
    }
};

TEST(FrameAssembler, BuildsCalibratedValidatedFrame) {
    FakeDriver driver;
    CalibrationTable cal;
    cal.channel(1).offset_celsius = 0.5;
    cal.channel(15).enabled = false;
    SensorValidator validator;
    FixedMapper mapper;
    FrameAssembler assembler(driver, cal, validator, &mapper);

    DeadlineScheduler::Slot slot;
    slot.sequence = 7;
    slot.scheduled_us = 700'000;
    AcquisitionFrame frame;
    assembler.assemble(slot, 700'120, frame);

    EXPECT_EQ(frame.sequence, 7U);
    EXPECT_EQ(frame.scheduled_monotonic_us, 700'000);
    EXPECT_EQ(frame.acquired_monotonic_us, 700'120 - 1'250);
    EXPECT_EQ(frame.timestamp_uncertainty_us, 200U + 20U + 500U);
    EXPECT_EQ(frame.utc_timestamp_us, frame.acquired_monotonic_us + 1'700'000'000'000'000LL);
    EXPECT_EQ(frame.clock_status, ClockSyncStatus::SntpSynchronized);
    EXPECT_TRUE(frame.flags & frame_flags::kSimulated);
    EXPECT_EQ(frame.cold_junction_mc, 23'500);
    EXPECT_EQ(frame.temperatures_mc[0], 20'000);
    EXPECT_EQ(frame.temperatures_mc[1], 21'500);
    EXPECT_EQ(frame.status[2], SensorStatus::OpenCircuit);
    EXPECT_EQ(frame.status[15], SensorStatus::Disabled);
    EXPECT_EQ(frame.temperatures_mc[15], kNoTemperature);
    EXPECT_EQ(assembler.counters().readings_by_status[0], 14U);
}

TEST(FrameAssembler, DriverFailureStillProducesMarkedFrame) {
    FakeDriver driver;
    CalibrationTable cal;
    SensorValidator validator;
    FrameAssembler assembler(driver, cal, validator);
    driver.fail_next = true;

    DeadlineScheduler::Slot slot;
    slot.sequence = 1;
    slot.late = true;
    AcquisitionFrame frame;
    assembler.assemble(slot, 100'000, frame);
    EXPECT_EQ(frame.sequence, 1U);
    EXPECT_TRUE(frame.flags & frame_flags::kDeadlineMissed);
    EXPECT_EQ(frame.valid_channel_mask(), 0U);
    for (const auto s : frame.status) {
        EXPECT_EQ(s, SensorStatus::CommunicationError);
    }
    EXPECT_EQ(frame.utc_timestamp_us, kUtcUnknown);
    EXPECT_EQ(assembler.counters().driver_failures, 1U);
    EXPECT_EQ(assembler.counters().late_frames, 1U);
}

TEST(SpscRing, RejectsWhenFullAndCountsOverflow) {
    SpscRing<int, 4> ring;
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(ring.try_push(i));
    }
    EXPECT_FALSE(ring.try_push(99));
    EXPECT_EQ(ring.overflow_count(), 1U);
    EXPECT_EQ(ring.high_water_mark(), 4U);
    int v = -1;
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(ring.try_pop(v));
        EXPECT_EQ(v, i);  // FIFO, nothing overwritten
    }
    EXPECT_FALSE(ring.try_pop(v));
    EXPECT_TRUE(ring.empty());
}

TEST(SpscRing, WrapsIndicesCorrectly) {
    SpscRing<std::uint64_t, 8> ring;
    std::uint64_t next_in = 0;
    std::uint64_t next_out = 0;
    for (int round = 0; round < 1000; ++round) {
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(ring.try_push(next_in++));
        }
        std::uint64_t v = 0;
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(ring.try_pop(v));
            ASSERT_EQ(v, next_out++);
        }
    }
}

TEST(SpscRing, TransfersAllItemsAcrossThreadsInOrder) {
    SpscRing<std::uint64_t, 64> ring;
    constexpr std::uint64_t kItems = 200'000;
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kItems;) {
            if (ring.try_push(i)) {
                ++i;
            } else {
                std::this_thread::yield();
            }
        }
    });
    std::uint64_t expected = 0;
    while (expected < kItems) {
        std::uint64_t v = 0;
        if (ring.try_pop(v)) {
            ASSERT_EQ(v, expected);
            ++expected;
        } else {
            std::this_thread::yield();
        }
    }
    producer.join();
    EXPECT_TRUE(ring.empty());
}

}  // namespace
}  // namespace thermolog
