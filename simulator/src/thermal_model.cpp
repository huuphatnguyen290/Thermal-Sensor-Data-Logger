#include "thermolog/sim/thermal_model.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "thermolog/sim/random.hpp"

namespace thermolog::sim {

namespace {

constexpr double kTwoPi = 6.283185307179586;

// Noise streams; distinct so per-channel and common-mode noise are independent.
constexpr std::uint64_t kChannelNoiseStream = 0x100;
constexpr std::uint64_t kCommonNoiseStream = 0x200;

// First-order response of a source switched on at `start` and off at `end`.
double source_envelope(const HeatSource& source, double t_s) {
    if (t_s <= source.start_s) {
        return 0.0;
    }
    const double tau = std::max(source.time_constant_s, 1e-6);
    const bool stays_on = source.duration_s < 0.0;
    const double off_at = source.start_s + source.duration_s;
    if (stays_on || t_s <= off_at) {
        return 1.0 - std::exp(-(t_s - source.start_s) / tau);
    }
    const double at_off = 1.0 - std::exp(-(off_at - source.start_s) / tau);
    return at_off * std::exp(-(t_s - off_at) / tau);
}

}  // namespace

std::array<SensorPosition, kChannelCount> ThermalModelConfig::default_grid_positions() {
    // Row-major 4x4 grid matching the default adjacency map: channel 0 (S01)
    // top-left, channel 15 (S16) bottom-right.
    std::array<SensorPosition, kChannelCount> positions{};
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        positions[i].x = static_cast<double>(i % 4);
        positions[i].y = static_cast<double>(i / 4);
    }
    return positions;
}

ThermalModel::ThermalModel(ThermalModelConfig config) : config_(std::move(config)) {
}

double ThermalModel::common_mode(double t_s) const {
    double value = config_.ambient_celsius;
    for (const Ramp& ramp : config_.ramps) {
        const double active = std::clamp(t_s, ramp.start_s, std::max(ramp.start_s, ramp.end_s));
        value += ramp.rate_celsius_per_s * (active - ramp.start_s);
    }
    for (const Step& step : config_.steps) {
        if (t_s >= step.at_s) {
            value += step.delta_celsius;
        }
    }
    if (config_.cycle_amplitude_celsius != 0.0 && config_.cycle_period_s > 0.0) {
        value += config_.cycle_amplitude_celsius * std::sin(kTwoPi * t_s / config_.cycle_period_s);
    }
    return value;
}

double ThermalModel::true_temperature(std::size_t channel, double t_s) const {
    const SensorPosition& p = config_.positions.at(channel);
    double value = common_mode(t_s);
    value += config_.gradient_x_celsius * p.x + config_.gradient_y_celsius * p.y;
    for (const HeatSource& source : config_.sources) {
        const double envelope = source_envelope(source, t_s);
        if (envelope == 0.0) {
            continue;
        }
        const double dx = p.x - source.x;
        const double dy = p.y - source.y;
        const double r = std::max(source.radius, 1e-6);
        const double spatial = std::exp(-(dx * dx + dy * dy) / (2.0 * r * r));
        value += source.peak_celsius * envelope * spatial;
    }
    return value;
}

double ThermalModel::noise(std::size_t channel, std::uint64_t sample_index) const {
    double value = 0.0;
    if (config_.noise_stddev_celsius > 0.0) {
        value += config_.noise_stddev_celsius *
                 standard_normal(config_.seed, kChannelNoiseStream + channel, sample_index);
    }
    if (config_.correlated_noise_stddev_celsius > 0.0) {
        value += config_.correlated_noise_stddev_celsius *
                 standard_normal(config_.seed, kCommonNoiseStream, sample_index);
    }
    return value;
}

double ThermalModel::measured_temperature(std::size_t channel, double t_s,
                                          std::uint64_t sample_index) const {
    return true_temperature(channel, t_s) + noise(channel, sample_index);
}

}  // namespace thermolog::sim
