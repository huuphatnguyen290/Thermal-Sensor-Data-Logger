#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "thermolog/protocol/frame.hpp"

namespace thermolog::sim {

// Position of a thermocouple on the monitored surface, in arbitrary length
// units (the default layout is a 4x4 grid with unit spacing).
struct SensorPosition {
    double x = 0.0;
    double y = 0.0;
};

// Localised heat source with a first-order thermal response: once switched on
// at `start_s` its contribution approaches `peak_celsius` with time constant
// `time_constant_s`; after `duration_s` it decays with the same constant.
// Spatially it falls off as a Gaussian of width `radius`.
struct HeatSource {
    double x = 0.0;
    double y = 0.0;
    double radius = 1.0;
    double peak_celsius = 0.0;
    double start_s = 0.0;
    double duration_s = -1.0;  // < 0: stays on.
    double time_constant_s = 30.0;
};

// Common-mode temperature ramp (heating or cooling of the whole fixture),
// e.g. a thermal chamber moving between set points.
struct Ramp {
    double start_s = 0.0;
    double end_s = 0.0;
    double rate_celsius_per_s = 0.0;
};

// Abrupt common-mode step, e.g. a chamber door opening.
struct Step {
    double at_s = 0.0;
    double delta_celsius = 0.0;
};

struct ThermalModelConfig {
    std::uint64_t seed = 1;
    double ambient_celsius = 25.0;

    // Static linear gradient across the surface (deg C per length unit).
    double gradient_x_celsius = 0.0;
    double gradient_y_celsius = 0.0;

    // Slow periodic variation (e.g. HVAC cycling). Zero amplitude disables it.
    double cycle_amplitude_celsius = 0.0;
    double cycle_period_s = 600.0;

    std::vector<Ramp> ramps;
    std::vector<Step> steps;
    std::vector<HeatSource> sources;

    // Measurement noise: independent per channel and per frame, plus a
    // component shared by all channels of a frame (e.g. reference noise in a
    // common ADC). Both are zero-mean Gaussian.
    double noise_stddev_celsius = 0.05;
    double correlated_noise_stddev_celsius = 0.0;

    std::array<SensorPosition, kChannelCount> positions = default_grid_positions();

    static std::array<SensorPosition, kChannelCount> default_grid_positions();
};

// Deterministic thermal scene. `true_temperature` is the noiseless physical
// temperature at a sensor; `measured_temperature` adds reproducible noise for
// a given acquisition index. Faults are not part of the scene: they are
// applied by the simulated driver on top of these values.
class ThermalModel {
public:
    explicit ThermalModel(ThermalModelConfig config);

    double true_temperature(std::size_t channel, double t_s) const;

    // `sample_index` identifies the acquisition (normally the frame sequence),
    // so a given (seed, index, channel) always yields the same noise.
    double measured_temperature(std::size_t channel, double t_s, std::uint64_t sample_index) const;

    double noise(std::size_t channel, std::uint64_t sample_index) const;

    const ThermalModelConfig& config() const { return config_; }

private:
    double common_mode(double t_s) const;

    ThermalModelConfig config_;
};

}  // namespace thermolog::sim
