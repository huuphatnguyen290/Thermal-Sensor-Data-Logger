#include "thermolog/sim/fault_injection.hpp"

#include <cmath>

#include <gtest/gtest.h>

#include "thermolog/acquisition/frame_assembler.hpp"

namespace thermolog::sim {
namespace {

ThermalModelConfig quiet() {
    ThermalModelConfig config;
    config.noise_stddev_celsius = 0.0;
    return config;
}

DriverFrame read_at(FaultInjectingDriver& driver, double t_s) {
    DriverFrame frame;
    EXPECT_TRUE(driver.read_frame(static_cast<std::int64_t>(std::llround(t_s * 1e6)), frame));
    return frame;
}

SensorFault fault(SensorFaultType type, std::uint8_t channel, double start, double duration,
                  double magnitude, double ramp = 0.0) {
    SensorFault f;
    f.type = type;
    f.channel = channel;
    f.start_s = start;
    f.duration_s = duration;
    f.magnitude_celsius = magnitude;
    f.ramp_s = ramp;
    return f;
}

TEST(FaultInjection, OffsetAppliesOnlyInsideItsWindowAndChannel) {
    ThermalModel model(quiet());
    FaultSchedule schedule;
    schedule.sensor_faults.push_back(fault(SensorFaultType::Offset, 6, 10.0, 5.0, 3.0));
    FaultInjectingDriver driver(model, schedule);
    ASSERT_TRUE(driver.initialize());
    EXPECT_DOUBLE_EQ(read_at(driver, 9.9).channels[6].temperature_celsius, 25.0);
    EXPECT_DOUBLE_EQ(read_at(driver, 10.0).channels[6].temperature_celsius, 28.0);
    EXPECT_DOUBLE_EQ(read_at(driver, 12.0).channels[7].temperature_celsius, 25.0);
    EXPECT_DOUBLE_EQ(read_at(driver, 15.0).channels[6].temperature_celsius, 25.0);
}

TEST(FaultInjection, DriftRampsThenHolds) {
    ThermalModel model(quiet());
    FaultSchedule schedule;
    schedule.sensor_faults.push_back(fault(SensorFaultType::Drift, 10, 60.0, -1.0, 5.0, 120.0));
    FaultInjectingDriver driver(model, schedule);
    ASSERT_TRUE(driver.initialize());
    EXPECT_DOUBLE_EQ(read_at(driver, 60.0).channels[10].temperature_celsius, 25.0);
    EXPECT_DOUBLE_EQ(read_at(driver, 120.0).channels[10].temperature_celsius, 27.5);
    EXPECT_DOUBLE_EQ(read_at(driver, 180.0).channels[10].temperature_celsius, 30.0);
    EXPECT_DOUBLE_EQ(read_at(driver, 500.0).channels[10].temperature_celsius, 30.0);
}

TEST(FaultInjection, StuckLatchesOnsetValueWhileSceneMoves) {
    auto config = quiet();
    config.ramps.push_back({0.0, 1000.0, 0.1});
    ThermalModel model(config);
    FaultSchedule schedule;
    schedule.sensor_faults.push_back(fault(SensorFaultType::Stuck, 2, 10.0, 20.0, 0.0));
    FaultInjectingDriver driver(model, schedule);
    ASSERT_TRUE(driver.initialize());
    read_at(driver, 5.0);
    EXPECT_DOUBLE_EQ(read_at(driver, 10.0).channels[2].temperature_celsius, 26.0);
    const DriverFrame later = read_at(driver, 20.0);
    EXPECT_DOUBLE_EQ(later.channels[2].temperature_celsius, 26.0);
    EXPECT_DOUBLE_EQ(later.channels[3].temperature_celsius, 27.0);
    EXPECT_DOUBLE_EQ(read_at(driver, 40.0).channels[2].temperature_celsius, 29.0);
}

TEST(FaultInjection, NoiseIncreasesSpreadReproducibly) {
    ThermalModel model(quiet());
    FaultSchedule schedule;
    schedule.sensor_faults.push_back(fault(SensorFaultType::Noise, 4, 0.0, -1.0, 1.0));
    FaultInjectingDriver a(model, schedule);
    FaultInjectingDriver b(model, schedule);
    ASSERT_TRUE(a.initialize());
    ASSERT_TRUE(b.initialize());
    double sum_sq = 0.0;
    for (int i = 0; i < 2000; ++i) {
        const double t = i * 0.1;
        const double va = read_at(a, t).channels[4].temperature_celsius - 25.0;
        EXPECT_DOUBLE_EQ(va + 25.0, read_at(b, t).channels[4].temperature_celsius);
        sum_sq += va * va;
    }
    EXPECT_NEAR(std::sqrt(sum_sq / 2000.0), 1.0, 0.06);
}

TEST(FaultInjection, ElectricalFaultsSetHardwareFlagsThatValidationClassifies) {
    ThermalModel model(quiet());
    FaultSchedule schedule;
    schedule.sensor_faults.push_back(fault(SensorFaultType::Dropout, 1, 0.0, -1.0, 0.0));
    schedule.sensor_faults.push_back(fault(SensorFaultType::OpenCircuit, 8, 0.0, -1.0, 0.0));
    FaultInjectingDriver driver(model, schedule);
    ASSERT_TRUE(driver.initialize());
    CalibrationTable calibration;
    SensorValidator validator;
    FrameAssembler assembler(driver, calibration, validator);
    DeadlineScheduler::Slot slot;
    AcquisitionFrame frame;
    assembler.assemble(slot, 0, frame);
    EXPECT_EQ(frame.temperatures_mc[1], kNoTemperature);
    EXPECT_NE(frame.status[1], SensorStatus::Valid);
    EXPECT_EQ(frame.status[8], SensorStatus::OpenCircuit);
    EXPECT_EQ(frame.status[0], SensorStatus::Valid);
}

TEST(FaultSchedule, LoadsSensorFaultsAndOutages) {
    JsonParseError perr;
    const JsonValue doc = parse_json(R"({
        "sensorFaults": [
            {"type": "offset", "channel": 6, "startSeconds": 120, "durationSeconds": 60,
             "magnitudeCelsius": 3.0},
            {"type": "drift", "channel": 10, "startSeconds": 60, "rampSeconds": 120,
             "magnitudeCelsius": 5.0}],
        "networkOutages": [{"startSeconds": 300, "durationSeconds": 30}]})",
                                     perr);
    ASSERT_FALSE(perr.failed);
    FaultSchedule schedule;
    std::string error;
    ASSERT_TRUE(schedule.load_json(doc, error)) << error;
    ASSERT_EQ(schedule.sensor_faults.size(), 2U);
    EXPECT_EQ(schedule.sensor_faults[1].type, SensorFaultType::Drift);
    EXPECT_DOUBLE_EQ(schedule.sensor_faults[1].duration_s, -1.0);
    EXPECT_FALSE(schedule.network_down_at(299.9));
    EXPECT_TRUE(schedule.network_down_at(300.0));
    EXPECT_FALSE(schedule.network_down_at(330.0));
}

TEST(FaultSchedule, RejectsUnknownTypesAndChannels) {
    for (const char* text :
         {R"({"sensorFaults": [{"type": "melt", "channel": 1}]})",
          R"({"sensorFaults": [{"type": "offset", "channel": 16}]})",
          R"({"networkOutages": [{"startSeconds": 1, "durationSeconds": 0}]})"}) {
        JsonParseError perr;
        const JsonValue doc = parse_json(text, perr);
        FaultSchedule schedule;
        schedule.network_outages.push_back({1.0, 2.0});
        std::string error;
        EXPECT_FALSE(schedule.load_json(doc, error)) << text;
        EXPECT_EQ(schedule.network_outages.size(), 1U) << text;
    }
}

}  // namespace
}  // namespace thermolog::sim
