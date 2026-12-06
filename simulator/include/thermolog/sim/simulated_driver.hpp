#pragma once

#include <cstdint>

#include "thermolog/acquisition/sensor_driver.hpp"
#include "thermolog/sim/thermal_model.hpp"

namespace thermolog::sim {

struct SimulatedDriverConfig {
    // Monotonic time (us) that corresponds to t = 0 of the thermal scene.
    std::int64_t time_origin_us = 0;

    // The simulated terminal block sits slightly above ambient, as a real
    // isothermal block next to a regulator would.
    double cold_junction_offset_celsius = 2.0;

    // Output quantisation, emulating the effective resolution of the front
    // end. 0 disables quantisation.
    double resolution_celsius = 0.0;
};

// ISensorDriver backed by a ThermalModel. Produces linearised, cold-junction
// compensated temperatures exactly like the physical driver's contract, so
// the shared acquisition pipeline cannot tell the difference, except that
// is_simulated() is true and every frame is tagged frame_flags::kSimulated.
//
// Simulated sample instants are exact (the scene is evaluated at the trigger
// time), so the reported timestamp uncertainty and inter-channel skew are 0.
// That says nothing about the timing accuracy of real hardware.
class SimulatedThermocoupleDriver : public ISensorDriver {
public:
    SimulatedThermocoupleDriver(const ThermalModel& model, SimulatedDriverConfig config = {});

    bool initialize() override;
    bool read_frame(std::int64_t trigger_timestamp_us, DriverFrame& out) override;
    bool is_simulated() const override { return true; }
    const char* name() const override { return "simulated-type-k"; }

    // Scene time (seconds) for a monotonic timestamp.
    double scene_time_s(std::int64_t monotonic_us) const;

    std::uint64_t frames_read() const { return frames_read_; }

protected:
    // Hook for fault injection: adjusts one channel after the scene has been
    // evaluated. The default implementation leaves the reading untouched.
    virtual void apply_channel_faults(std::size_t channel, double t_s, std::uint64_t sample_index,
                                      double true_celsius, ChannelReading& reading);

    const ThermalModel& model() const { return model_; }

private:
    const ThermalModel& model_;
    SimulatedDriverConfig config_;
    bool initialized_ = false;
    std::uint64_t frames_read_ = 0;
    std::uint32_t conversion_counter_ = 0;
};

}  // namespace thermolog::sim
