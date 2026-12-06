#include "thermolog/sim/simulated_driver.hpp"

#include <cmath>

namespace thermolog::sim {

SimulatedThermocoupleDriver::SimulatedThermocoupleDriver(const ThermalModel& model,
                                                         SimulatedDriverConfig config)
    : model_(model), config_(config) {
}

bool SimulatedThermocoupleDriver::initialize() {
    initialized_ = true;
    return true;
}

double SimulatedThermocoupleDriver::scene_time_s(std::int64_t monotonic_us) const {
    return static_cast<double>(monotonic_us - config_.time_origin_us) * 1e-6;
}

void SimulatedThermocoupleDriver::apply_channel_faults(std::size_t /*channel*/, double /*t_s*/,
                                                       std::uint64_t /*sample_index*/,
                                                       double /*true_celsius*/,
                                                       ChannelReading& /*reading*/) {
}

bool SimulatedThermocoupleDriver::read_frame(std::int64_t trigger_timestamp_us, DriverFrame& out) {
    if (!initialized_) {
        return false;
    }
    const double t_s = scene_time_s(trigger_timestamp_us);
    // The trigger time identifies the acquisition, so the noise for a slot
    // is the same whether or not earlier slots were skipped.
    const auto sample_index =
        static_cast<std::uint64_t>(trigger_timestamp_us - config_.time_origin_us);
    ++conversion_counter_;

    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        const double truth = model_.true_temperature(ch, t_s);
        ChannelReading& reading = out.channels[ch];
        reading = ChannelReading{};
        reading.temperature_celsius = truth + model_.noise(ch, sample_index);
        reading.conversion_counter = conversion_counter_;
        apply_channel_faults(ch, t_s, sample_index, truth, reading);
        if (config_.resolution_celsius > 0.0) {
            reading.temperature_celsius =
                std::round(reading.temperature_celsius / config_.resolution_celsius) *
                config_.resolution_celsius;
        }
    }
    out.cold_junction_celsius =
        model_.config().ambient_celsius + config_.cold_junction_offset_celsius;
    out.cold_junction_valid = true;
    out.sample_timestamp_us = trigger_timestamp_us;
    out.sample_uncertainty_us = 0;
    out.channel_skew_us = 0;
    ++frames_read_;
    return true;
}

}  // namespace thermolog::sim
