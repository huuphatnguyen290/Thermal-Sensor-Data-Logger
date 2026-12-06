#include "thermolog/sim/scene_config.hpp"

#include <cmath>

namespace thermolog::sim {

namespace {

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

bool read_non_negative(const JsonValue& object, const char* key, double& out, std::string& error) {
    if (!read_number(object, key, out, error)) {
        return false;
    }
    if (out < 0.0) {
        error = std::string("\"") + key + "\" must not be negative";
        return false;
    }
    return true;
}

const JsonValue::Array* optional_array(const JsonValue& document, const char* key,
                                       std::string& error, bool& ok) {
    ok = true;
    const JsonValue* value = document.find(key);
    if (value == nullptr) {
        return nullptr;
    }
    if (!value->is_array()) {
        error = std::string("\"") + key + "\" must be an array";
        ok = false;
        return nullptr;
    }
    return &value->as_array();
}

}  // namespace

bool load_scene_config(const JsonValue& document, ThermalModelConfig& config, std::string& error) {
    if (!document.is_object()) {
        error = "scene must be a JSON object";
        return false;
    }
    ThermalModelConfig updated = config;

    if (const JsonValue* seed = document.find("seed")) {
        bool ok = true;
        const std::int64_t value = document.get_int("seed", 0, &ok);
        if (!seed->is_number() || !ok || value < 0) {
            error = "\"seed\" must be a non-negative integer";
            return false;
        }
        updated.seed = static_cast<std::uint64_t>(value);
    }
    if (!read_number(document, "ambientCelsius", updated.ambient_celsius, error)) {
        return false;
    }
    if (const JsonValue* gradient = document.find("gradientCelsius")) {
        if (!read_number(*gradient, "x", updated.gradient_x_celsius, error) ||
            !read_number(*gradient, "y", updated.gradient_y_celsius, error)) {
            return false;
        }
    }
    if (const JsonValue* cycle = document.find("cycle")) {
        if (!read_number(*cycle, "amplitudeCelsius", updated.cycle_amplitude_celsius, error) ||
            !read_non_negative(*cycle, "periodSeconds", updated.cycle_period_s, error)) {
            return false;
        }
    }
    if (const JsonValue* noise = document.find("noise")) {
        if (!read_non_negative(*noise, "stddevCelsius", updated.noise_stddev_celsius, error) ||
            !read_non_negative(*noise, "correlatedStddevCelsius",
                               updated.correlated_noise_stddev_celsius, error)) {
            return false;
        }
    }

    bool ok = true;
    if (const auto* ramps = optional_array(document, "ramps", error, ok)) {
        updated.ramps.clear();
        for (const JsonValue& entry : *ramps) {
            Ramp ramp;
            if (!read_number(entry, "startSeconds", ramp.start_s, error) ||
                !read_number(entry, "endSeconds", ramp.end_s, error) ||
                !read_number(entry, "rateCelsiusPerSecond", ramp.rate_celsius_per_s, error)) {
                return false;
            }
            if (ramp.end_s < ramp.start_s) {
                error = "ramp ends before it starts";
                return false;
            }
            updated.ramps.push_back(ramp);
        }
    }
    if (!ok) {
        return false;
    }
    if (const auto* steps = optional_array(document, "steps", error, ok)) {
        updated.steps.clear();
        for (const JsonValue& entry : *steps) {
            Step step;
            if (!read_number(entry, "atSeconds", step.at_s, error) ||
                !read_number(entry, "deltaCelsius", step.delta_celsius, error)) {
                return false;
            }
            updated.steps.push_back(step);
        }
    }
    if (!ok) {
        return false;
    }
    if (const auto* sources = optional_array(document, "heatSources", error, ok)) {
        updated.sources.clear();
        for (const JsonValue& entry : *sources) {
            HeatSource source;
            if (!read_number(entry, "x", source.x, error) ||
                !read_number(entry, "y", source.y, error) ||
                !read_non_negative(entry, "radius", source.radius, error) ||
                !read_number(entry, "peakCelsius", source.peak_celsius, error) ||
                !read_number(entry, "startSeconds", source.start_s, error) ||
                !read_number(entry, "durationSeconds", source.duration_s, error) ||
                !read_non_negative(entry, "timeConstantSeconds", source.time_constant_s, error)) {
                return false;
            }
            updated.sources.push_back(source);
        }
    }
    if (!ok) {
        return false;
    }
    if (const auto* positions = optional_array(document, "positions", error, ok)) {
        for (const JsonValue& entry : *positions) {
            bool int_ok = true;
            const std::int64_t id = entry.get_int("channelId", -1, &int_ok);
            if (!int_ok || id < 0 || id >= static_cast<std::int64_t>(kChannelCount)) {
                error = "positions: channelId must be an integer 0..15";
                return false;
            }
            SensorPosition& p = updated.positions[static_cast<std::size_t>(id)];
            if (!read_number(entry, "x", p.x, error) || !read_number(entry, "y", p.y, error)) {
                return false;
            }
        }
    }
    if (!ok) {
        return false;
    }
    config = std::move(updated);
    return true;
}

}  // namespace thermolog::sim
