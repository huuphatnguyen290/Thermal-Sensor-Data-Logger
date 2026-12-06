#include "thermolog/sim/simulated_driver.hpp"

#include <gtest/gtest.h>

#include "thermolog/acquisition/frame_assembler.hpp"

namespace thermolog::sim {
namespace {

ThermalModelConfig noiseless() {
    ThermalModelConfig config;
    config.noise_stddev_celsius = 0.0;
    config.gradient_x_celsius = 1.0;
    return config;
}

TEST(SimulatedDriver, RefusesToReadBeforeInitialize) {
    ThermalModel model(noiseless());
    SimulatedThermocoupleDriver driver(model);
    DriverFrame frame;
    EXPECT_FALSE(driver.read_frame(0, frame));
    EXPECT_TRUE(driver.initialize());
    EXPECT_TRUE(driver.read_frame(0, frame));
}

TEST(SimulatedDriver, EvaluatesSceneAtTriggerTime) {
    auto config = noiseless();
    config.ramps.push_back({0.0, 100.0, 0.1});
    ThermalModel model(config);
    SimulatedDriverConfig dc;
    dc.time_origin_us = 5'000'000;
    SimulatedThermocoupleDriver driver(model, dc);
    ASSERT_TRUE(driver.initialize());

    DriverFrame frame;
    ASSERT_TRUE(driver.read_frame(15'000'000, frame));  // scene t = 10 s
    EXPECT_DOUBLE_EQ(frame.channels[0].temperature_celsius, 26.0);
    EXPECT_DOUBLE_EQ(frame.channels[3].temperature_celsius, 29.0);
    EXPECT_EQ(frame.sample_timestamp_us, 15'000'000);
    EXPECT_EQ(frame.sample_uncertainty_us, 0U);
    EXPECT_TRUE(frame.cold_junction_valid);
    EXPECT_DOUBLE_EQ(frame.cold_junction_celsius, 27.0);
}

TEST(SimulatedDriver, ConversionCounterAdvancesEveryRead) {
    ThermalModel model(noiseless());
    SimulatedThermocoupleDriver driver(model);
    ASSERT_TRUE(driver.initialize());
    DriverFrame a;
    DriverFrame b;
    ASSERT_TRUE(driver.read_frame(0, a));
    ASSERT_TRUE(driver.read_frame(100'000, b));
    EXPECT_EQ(b.channels[5].conversion_counter, a.channels[5].conversion_counter + 1);
    EXPECT_EQ(driver.frames_read(), 2U);
}

TEST(SimulatedDriver, QuantisesToResolution) {
    auto config = noiseless();
    config.ambient_celsius = 25.123456;
    config.gradient_x_celsius = 0.0;
    ThermalModel model(config);
    SimulatedDriverConfig dc;
    dc.resolution_celsius = 0.01;
    SimulatedThermocoupleDriver driver(model, dc);
    ASSERT_TRUE(driver.initialize());
    DriverFrame frame;
    ASSERT_TRUE(driver.read_frame(0, frame));
    EXPECT_NEAR(frame.channels[0].temperature_celsius, 25.12, 1e-9);
}

TEST(SimulatedDriver, NoiseDependsOnSlotNotOnReadCount) {
    ThermalModelConfig config;
    config.noise_stddev_celsius = 0.5;
    ThermalModel model(config);
    SimulatedThermocoupleDriver a(model);
    SimulatedThermocoupleDriver b(model);
    ASSERT_TRUE(a.initialize());
    ASSERT_TRUE(b.initialize());
    DriverFrame fa;
    DriverFrame fb;
    ASSERT_TRUE(a.read_frame(100'000, fa));
    ASSERT_TRUE(a.read_frame(200'000, fa));
    ASSERT_TRUE(b.read_frame(200'000, fb));  // b skipped the first slot
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        EXPECT_DOUBLE_EQ(fa.channels[ch].temperature_celsius, fb.channels[ch].temperature_celsius);
    }
}

TEST(SimulatedDriver, FramesFromSharedPipelineAreTaggedSimulated) {
    ThermalModel model(noiseless());
    SimulatedThermocoupleDriver driver(model);
    ASSERT_TRUE(driver.initialize());
    CalibrationTable calibration;
    SensorValidator validator;
    FrameAssembler assembler(driver, calibration, validator);
    DeadlineScheduler::Slot slot;
    slot.sequence = 3;
    slot.scheduled_us = 300'000;
    AcquisitionFrame frame;
    assembler.assemble(slot, 300'000, frame);
    EXPECT_NE(frame.flags & frame_flags::kSimulated, 0);
    EXPECT_EQ(frame.valid_channel_mask(), 0xFFFF);
    EXPECT_EQ(frame.temperatures_mc[2], 27'000);
}

}  // namespace
}  // namespace thermolog::sim
