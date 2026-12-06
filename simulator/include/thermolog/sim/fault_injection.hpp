#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "thermolog/sim/simulated_driver.hpp"
#include "thermolog/util/json.hpp"

namespace thermolog::sim {

// Sensor-level faults applied by the simulated driver on top of the thermal
// scene. They change what the "hardware" reports, never the scene itself, so
// the scene's true temperature remains the ground truth for evaluation.
enum class SensorFaultType : std::uint8_t {
    Offset,       // Constant error of `magnitude` (calibration shift, bad junction).
    Drift,        // Error ramps linearly from 0 to `magnitude` over `ramp_s`, then holds.
    Stuck,        // Reports the value it had at onset; conversions keep arriving.
    Noise,        // Extra Gaussian noise with standard deviation `magnitude`.
    Spike,        // Brief excursion of `magnitude` (EMI pickup); normally short.
    Dropout,      // No data: the front end returns nothing for this channel.
    OpenCircuit,  // Burn-out detection fires (broken or unplugged thermocouple).
};

const char* to_string(SensorFaultType type);
bool parse_sensor_fault_type(const std::string& text, SensorFaultType& out);

struct SensorFault {
    SensorFaultType type = SensorFaultType::Offset;
    std::uint8_t channel = 0;
    double start_s = 0.0;
    double duration_s = -1.0;  // < 0: until the end of the run.
    double magnitude_celsius = 0.0;
    double ramp_s = 0.0;  // Drift only.

    bool active_at(double t_s) const {
        return t_s >= start_s && (duration_s < 0.0 || t_s < start_s + duration_s);
    }
    // Error added to the true temperature at `t_s` (Offset, Drift, Spike).
    double deterministic_error(double t_s) const;
};

// Loss of the uplink (Wi-Fi or broker unreachable) as seen by the device.
struct NetworkOutage {
    double start_s = 0.0;
    double duration_s = 0.0;
};

struct FaultSchedule {
    std::vector<SensorFault> sensor_faults;
    std::vector<NetworkOutage> network_outages;

    // {"sensorFaults": [{"type": "offset", "channel": 6, "startSeconds": 120,
    //                    "durationSeconds": 60, "magnitudeCelsius": 3.0},
    //                   {"type": "drift", "channel": 10, "startSeconds": 60,
    //                    "rampSeconds": 120, "magnitudeCelsius": 5.0}],
    //  "networkOutages": [{"startSeconds": 300, "durationSeconds": 30}]}
    // Channel ids are 0-based. Returns false and leaves the schedule
    // unchanged on error.
    bool load_json(const JsonValue& document, std::string& error);

    bool network_down_at(double t_s) const;
};

// Simulated driver with scheduled sensor faults.
class FaultInjectingDriver final : public SimulatedThermocoupleDriver {
public:
    FaultInjectingDriver(const ThermalModel& model, FaultSchedule schedule,
                         SimulatedDriverConfig config = {});

    const FaultSchedule& schedule() const { return schedule_; }

protected:
    void apply_channel_faults(std::size_t channel, double t_s, std::uint64_t sample_index,
                              double true_celsius, ChannelReading& reading) override;

private:
    FaultSchedule schedule_;
    // Value latched by each Stuck fault at its onset (index-aligned with
    // schedule_.sensor_faults).
    std::vector<double> stuck_value_;
    std::vector<bool> stuck_latched_;
};

}  // namespace thermolog::sim
