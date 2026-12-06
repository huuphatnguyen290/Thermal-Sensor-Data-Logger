#include "thermolog/sim/fault_injection.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "thermolog/sim/random.hpp"

namespace thermolog::sim {

namespace {

constexpr std::uint64_t kFaultNoiseStream = 0x300;

struct TypeName {
    SensorFaultType type;
    const char* name;
};

constexpr TypeName kTypeNames[] = {
    {SensorFaultType::Offset, "offset"},
    {SensorFaultType::Drift, "drift"},
    {SensorFaultType::Stuck, "stuck"},
    {SensorFaultType::Noise, "noise"},
    {SensorFaultType::Spike, "spike"},
    {SensorFaultType::Dropout, "dropout"},
    {SensorFaultType::OpenCircuit, "open_circuit"},
};

bool read_number(const JsonValue& object, const char* key, double& out, std::string& error) {
    const JsonValue* value = object.find(key);
    if (value == nullptr) {
        return true;
    }
    if (!value->is_number() || !std::isfinite(value->as_number())) {
        error = std::string("\"") + key + "\" must be a finite number";
        return false;
    }
    out = value->as_number();
    return true;
}

}  // namespace

const char* to_string(SensorFaultType type) {
    for (const auto& entry : kTypeNames) {
        if (entry.type == type) {
            return entry.name;
        }
    }
    return "unknown";
}

bool parse_sensor_fault_type(const std::string& text, SensorFaultType& out) {
    for (const auto& entry : kTypeNames) {
        if (text == entry.name) {
            out = entry.type;
            return true;
        }
    }
    return false;
}

double SensorFault::deterministic_error(double t_s) const {
    if (!active_at(t_s)) {
        return 0.0;
    }
    switch (type) {
        case SensorFaultType::Offset:
        case SensorFaultType::Spike:
            return magnitude_celsius;
        case SensorFaultType::Drift: {
            if (ramp_s <= 0.0) {
                return magnitude_celsius;
            }
            const double fraction = std::min(1.0, (t_s - start_s) / ramp_s);
            return magnitude_celsius * fraction;
        }
        default:
            return 0.0;
    }
}

bool FaultSchedule::load_json(const JsonValue& document, std::string& error) {
    if (!document.is_object()) {
        error = "fault schedule must be a JSON object";
        return false;
    }
    FaultSchedule updated;
    if (const JsonValue* list = document.find("sensorFaults")) {
        if (!list->is_array()) {
            error = "\"sensorFaults\" must be an array";
            return false;
        }
        for (const JsonValue& entry : list->as_array()) {
            SensorFault fault;
            if (!parse_sensor_fault_type(entry.get_string("type", ""), fault.type)) {
                error = "unknown sensor fault type \"" + entry.get_string("type", "") + "\"";
                return false;
            }
            bool ok = true;
            const std::int64_t channel = entry.get_int("channel", -1, &ok);
            if (!ok || channel < 0 || channel >= static_cast<std::int64_t>(kChannelCount)) {
                error = "sensor fault channel must be an integer 0..15";
                return false;
            }
            fault.channel = static_cast<std::uint8_t>(channel);
            if (!read_number(entry, "startSeconds", fault.start_s, error) ||
                !read_number(entry, "durationSeconds", fault.duration_s, error) ||
                !read_number(entry, "magnitudeCelsius", fault.magnitude_celsius, error) ||
                !read_number(entry, "rampSeconds", fault.ramp_s, error)) {
                return false;
            }
            if (fault.type == SensorFaultType::Noise && fault.magnitude_celsius < 0.0) {
                error = "noise magnitude must not be negative";
                return false;
            }
            updated.sensor_faults.push_back(fault);
        }
    }
    if (const JsonValue* list = document.find("networkOutages")) {
        if (!list->is_array()) {
            error = "\"networkOutages\" must be an array";
            return false;
        }
        for (const JsonValue& entry : list->as_array()) {
            NetworkOutage outage;
            if (!read_number(entry, "startSeconds", outage.start_s, error) ||
                !read_number(entry, "durationSeconds", outage.duration_s, error)) {
                return false;
            }
            if (outage.duration_s <= 0.0) {
                error = "network outage duration must be positive";
                return false;
            }
            updated.network_outages.push_back(outage);
        }
    }
    *this = std::move(updated);
    return true;
}

bool FaultSchedule::network_down_at(double t_s) const {
    return std::any_of(network_outages.begin(), network_outages.end(),
                       [t_s](const NetworkOutage& o) {
                           return t_s >= o.start_s && t_s < o.start_s + o.duration_s;
                       });
}

FaultInjectingDriver::FaultInjectingDriver(const ThermalModel& model, FaultSchedule schedule,
                                           SimulatedDriverConfig config)
    : SimulatedThermocoupleDriver(model, config),
      schedule_(std::move(schedule)),
      stuck_value_(schedule_.sensor_faults.size(), 0.0),
      stuck_latched_(schedule_.sensor_faults.size(), false) {
}

void FaultInjectingDriver::apply_channel_faults(std::size_t channel, double t_s,
                                                std::uint64_t sample_index, double /*true_celsius*/,
                                                ChannelReading& reading) {
    for (std::size_t i = 0; i < schedule_.sensor_faults.size(); ++i) {
        const SensorFault& fault = schedule_.sensor_faults[i];
        if (fault.channel != channel) {
            continue;
        }
        if (!fault.active_at(t_s)) {
            stuck_latched_[i] = false;
            continue;
        }
        switch (fault.type) {
            case SensorFaultType::Offset:
            case SensorFaultType::Drift:
            case SensorFaultType::Spike:
                reading.temperature_celsius += fault.deterministic_error(t_s);
                break;
            case SensorFaultType::Noise:
                reading.temperature_celsius +=
                    fault.magnitude_celsius *
                    standard_normal(model().config().seed, kFaultNoiseStream + i, sample_index);
                break;
            case SensorFaultType::Stuck:
                if (!stuck_latched_[i]) {
                    stuck_value_[i] = reading.temperature_celsius;
                    stuck_latched_[i] = true;
                }
                reading.temperature_celsius = stuck_value_[i];
                break;
            case SensorFaultType::Dropout:
                reading.hw_flags |= hw_flags::kNoData;
                break;
            case SensorFaultType::OpenCircuit:
                reading.hw_flags |= hw_flags::kOpenCircuit;
                break;
        }
    }
}

}  // namespace thermolog::sim
