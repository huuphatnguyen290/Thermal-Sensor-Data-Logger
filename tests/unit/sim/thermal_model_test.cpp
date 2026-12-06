#include "thermolog/sim/thermal_model.hpp"

#include <cmath>

#include <gtest/gtest.h>

#include "thermolog/sim/random.hpp"

namespace thermolog::sim {
namespace {

ThermalModelConfig quiet_config() {
    ThermalModelConfig config;
    config.noise_stddev_celsius = 0.0;
    config.correlated_noise_stddev_celsius = 0.0;
    return config;
}

TEST(ThermalModel, AmbientOnlyIsUniform) {
    ThermalModel model(quiet_config());
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        EXPECT_DOUBLE_EQ(model.true_temperature(ch, 0.0), 25.0);
        EXPECT_DOUBLE_EQ(model.measured_temperature(ch, 100.0, 1000), 25.0);
    }
}

TEST(ThermalModel, DefaultLayoutIsRowMajorGrid) {
    const auto positions = ThermalModelConfig::default_grid_positions();
    EXPECT_DOUBLE_EQ(positions[0].x, 0.0);
    EXPECT_DOUBLE_EQ(positions[0].y, 0.0);
    EXPECT_DOUBLE_EQ(positions[5].x, 1.0);
    EXPECT_DOUBLE_EQ(positions[5].y, 1.0);
    EXPECT_DOUBLE_EQ(positions[15].x, 3.0);
    EXPECT_DOUBLE_EQ(positions[15].y, 3.0);
}

TEST(ThermalModel, LinearGradient) {
    auto config = quiet_config();
    config.gradient_x_celsius = 0.5;
    config.gradient_y_celsius = -0.25;
    ThermalModel model(config);
    EXPECT_DOUBLE_EQ(model.true_temperature(0, 0.0), 25.0);
    EXPECT_DOUBLE_EQ(model.true_temperature(3, 0.0), 26.5);
    EXPECT_DOUBLE_EQ(model.true_temperature(12, 0.0), 24.25);
}

TEST(ThermalModel, RampIsBoundedToItsWindow) {
    auto config = quiet_config();
    config.ramps.push_back({10.0, 20.0, 0.5});
    ThermalModel model(config);
    EXPECT_DOUBLE_EQ(model.true_temperature(4, 5.0), 25.0);
    EXPECT_DOUBLE_EQ(model.true_temperature(4, 15.0), 27.5);
    EXPECT_DOUBLE_EQ(model.true_temperature(4, 20.0), 30.0);
    EXPECT_DOUBLE_EQ(model.true_temperature(4, 1000.0), 30.0);
}

TEST(ThermalModel, StepAppliesFromItsInstant) {
    auto config = quiet_config();
    config.steps.push_back({30.0, -4.0});
    ThermalModel model(config);
    EXPECT_DOUBLE_EQ(model.true_temperature(0, 29.9), 25.0);
    EXPECT_DOUBLE_EQ(model.true_temperature(0, 30.0), 21.0);
}

TEST(ThermalModel, HeatSourceFollowsFirstOrderResponseAndDecays) {
    auto config = quiet_config();
    HeatSource source;
    source.x = 1.0;
    source.y = 1.0;
    source.radius = 0.8;
    source.peak_celsius = 10.0;
    source.start_s = 0.0;
    source.duration_s = 100.0;
    source.time_constant_s = 10.0;
    config.sources.push_back(source);
    ThermalModel model(config);

    const std::size_t center = 5;  // (1, 1)
    EXPECT_DOUBLE_EQ(model.true_temperature(center, 0.0), 25.0);
    EXPECT_NEAR(model.true_temperature(center, 10.0), 25.0 + 10.0 * (1.0 - std::exp(-1.0)), 1e-9);
    EXPECT_NEAR(model.true_temperature(center, 100.0), 35.0, 1e-3);
    // One time constant after switch-off it has decayed to ~e^-1.
    EXPECT_NEAR(model.true_temperature(center, 110.0), 25.0 + 10.0 * std::exp(-1.0), 1e-3);

    // A neighbour one unit away sees exp(-1 / (2 r^2)) of the peak; a far
    // corner sees almost nothing.
    const double neighbour = model.true_temperature(6, 100.0) - 25.0;
    EXPECT_NEAR(neighbour, 10.0 * std::exp(-1.0 / (2.0 * 0.64)), 1e-3);
    EXPECT_LT(model.true_temperature(15, 100.0) - 25.0, 0.1);
}

TEST(ThermalModel, NoiseIsReproducibleAndIndependentOfCallOrder) {
    ThermalModelConfig config;
    config.seed = 42;
    config.noise_stddev_celsius = 0.1;
    ThermalModel a(config);
    ThermalModel b(config);
    const double late = b.measured_temperature(7, 0.0, 5000);
    const double early = b.measured_temperature(7, 0.0, 3);
    EXPECT_DOUBLE_EQ(a.measured_temperature(7, 0.0, 3), early);
    EXPECT_DOUBLE_EQ(a.measured_temperature(7, 0.0, 5000), late);

    config.seed = 43;
    ThermalModel c(config);
    EXPECT_NE(c.measured_temperature(7, 0.0, 3), early);
}

TEST(ThermalModel, NoiseHasConfiguredMoments) {
    ThermalModelConfig config;
    config.seed = 7;
    config.noise_stddev_celsius = 0.2;
    ThermalModel model(config);
    constexpr int kSamples = 40000;
    double sum = 0.0;
    double sum_sq = 0.0;
    for (int i = 0; i < kSamples; ++i) {
        const double n = model.noise(3, static_cast<std::uint64_t>(i));
        sum += n;
        sum_sq += n * n;
    }
    const double mean = sum / kSamples;
    const double stddev = std::sqrt(sum_sq / kSamples - mean * mean);
    EXPECT_NEAR(mean, 0.0, 0.01);
    EXPECT_NEAR(stddev, 0.2, 0.01);
}

TEST(ThermalModel, CorrelatedNoiseIsSharedAcrossChannels) {
    ThermalModelConfig config;
    config.noise_stddev_celsius = 0.0;
    config.correlated_noise_stddev_celsius = 0.3;
    ThermalModel model(config);
    for (std::uint64_t i = 0; i < 100; ++i) {
        EXPECT_DOUBLE_EQ(model.noise(0, i), model.noise(9, i));
    }
}

TEST(Random, UniformStaysInOpenInterval) {
    for (std::uint64_t i = 0; i < 10000; ++i) {
        const double u = uniform(1, 2, i);
        EXPECT_GT(u, 0.0);
        EXPECT_LT(u, 1.0);
    }
}

}  // namespace
}  // namespace thermolog::sim
