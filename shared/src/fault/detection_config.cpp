#include "thermolog/fault/detection_config.hpp"

#include <algorithm>
#include <cmath>

namespace thermolog {

bool ChannelDetectionConfig::has_neighbor(std::uint8_t channel) const {
    for (std::uint8_t i = 0; i < neighbor_count; ++i) {
        if (neighbors[i] == channel) {
            return true;
        }
    }
    return false;
}

FaultDetectionConfig FaultDetectionConfig::default_grid() {
    FaultDetectionConfig config;
    constexpr int kSide = 4;
    for (int row = 0; row < kSide; ++row) {
        for (int col = 0; col < kSide; ++col) {
            ChannelDetectionConfig& ch =
                config.channels[static_cast<std::size_t>(row * kSide + col)];
            auto add = [&ch](int r, int c) {
                if (r >= 0 && r < kSide && c >= 0 && c < kSide) {
                    ch.neighbors[ch.neighbor_count++] = static_cast<std::uint8_t>(r * kSide + c);
                }
            };
            add(row - 1, col);
            add(row, col - 1);
            add(row, col + 1);
            add(row + 1, col);
            ch.minimum_valid_neighbors = std::min<std::uint8_t>(3, ch.neighbor_count);
        }
    }
    return config;
}

namespace {

bool read_double(const JsonValue& object, const char* key, double& out, std::string& error) {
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

bool read_uint(const JsonValue& object, const char* key, std::uint32_t max, std::uint32_t& out,
               std::string& error) {
    const JsonValue* value = object.find(key);
    if (value == nullptr) {
        return true;
    }
    bool ok = true;
    const std::int64_t v = object.get_int(key, -1, &ok);
    if (!ok || v < 0 || v > static_cast<std::int64_t>(max)) {
        error = std::string("\"") + key + "\" must be an integer 0.." + std::to_string(max);
        return false;
    }
    out = static_cast<std::uint32_t>(v);
    return true;
}

// Fields shared by "defaults" and per-channel entries. `min_neighbors` is
// returned separately because defaults are capped per channel.
bool read_common(const JsonValue& object, ChannelDetectionConfig& ch, bool& has_min,
                 std::uint32_t& min_neighbors, std::string& error) {
    if (!read_double(object, "driftThresholdCelsius", ch.drift_threshold_celsius, error) ||
        !read_double(object, "recoveryThresholdCelsius", ch.recovery_threshold_celsius, error) ||
        !read_double(object, "baselineOffsetCelsius", ch.baseline_offset_celsius, error) ||
        !read_uint(object, "detectionPersistenceFrames", 1'000'000, ch.detection_persistence_frames,
                   error) ||
        !read_uint(object, "recoveryPersistenceFrames", 1'000'000, ch.recovery_persistence_frames,
                   error)) {
        return false;
    }
    has_min = object.find("minimumValidNeighbors") != nullptr;
    if (!read_uint(object, "minimumValidNeighbors", kMaxNeighbors, min_neighbors, error)) {
        return false;
    }
    if (const JsonValue* enabled = object.find("enabled")) {
        if (!enabled->is_bool()) {
            error = "\"enabled\" must be a boolean";
            return false;
        }
        ch.enabled = enabled->as_bool();
    }
    return true;
}

}  // namespace

bool FaultDetectionConfig::load_json(const JsonValue& document, std::string& error) {
    if (!document.is_object()) {
        error = "fault detection config must be a JSON object";
        return false;
    }
    FaultDetectionConfig updated = *this;

    if (const JsonValue* defaults = document.find("defaults")) {
        for (ChannelDetectionConfig& ch : updated.channels) {
            bool has_min = false;
            std::uint32_t min_neighbors = 0;
            if (!read_common(*defaults, ch, has_min, min_neighbors, error)) {
                error = "defaults: " + error;
                return false;
            }
            if (has_min) {
                ch.minimum_valid_neighbors = static_cast<std::uint8_t>(
                    std::min<std::uint32_t>(min_neighbors, ch.neighbor_count));
            }
        }
    }

    if (const JsonValue* list = document.find("channels")) {
        if (!list->is_array()) {
            error = "\"channels\" must be an array";
            return false;
        }
        std::uint32_t seen = 0;
        for (const JsonValue& entry : list->as_array()) {
            bool ok = true;
            const std::int64_t id = entry.get_int("channelId", -1, &ok);
            if (!ok || id < 0 || id >= static_cast<std::int64_t>(kChannelCount)) {
                error = "channelId must be an integer 0..15";
                return false;
            }
            if ((seen & (1U << id)) != 0) {
                error = "duplicate channelId " + std::to_string(id);
                return false;
            }
            seen |= 1U << id;
            ChannelDetectionConfig& ch = updated.channels[static_cast<std::size_t>(id)];
            const std::string prefix = "channel " + std::to_string(id) + ": ";

            if (const JsonValue* neighbors = entry.find("neighbors")) {
                if (!neighbors->is_array() || neighbors->as_array().size() > kMaxNeighbors) {
                    error = prefix + "\"neighbors\" must be an array of at most 8 channel ids";
                    return false;
                }
                ch.neighbor_count = 0;
                for (const JsonValue& n : neighbors->as_array()) {
                    const double v = n.as_number(-1.0);
                    if (!n.is_number() || v < 0 || v >= static_cast<double>(kChannelCount) ||
                        v != std::floor(v) || static_cast<std::int64_t>(v) == id) {
                        error = prefix + "neighbors must be other channel ids 0..15";
                        return false;
                    }
                    const auto nid = static_cast<std::uint8_t>(v);
                    if (ch.has_neighbor(nid)) {
                        error = prefix + "duplicate neighbor " + std::to_string(nid);
                        return false;
                    }
                    ch.neighbors[ch.neighbor_count++] = nid;
                }
                ch.minimum_valid_neighbors =
                    std::min<std::uint8_t>(ch.minimum_valid_neighbors, ch.neighbor_count);
            }
            bool has_min = false;
            std::uint32_t min_neighbors = 0;
            if (!read_common(entry, ch, has_min, min_neighbors, error)) {
                error = prefix + error;
                return false;
            }
            if (has_min) {
                ch.minimum_valid_neighbors = static_cast<std::uint8_t>(min_neighbors);
            }
        }
    }

    if (!updated.validate(error)) {
        return false;
    }
    *this = updated;
    return true;
}

bool FaultDetectionConfig::validate(std::string& error) const {
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        const ChannelDetectionConfig& ch = channels[i];
        const std::string prefix = "channel " + std::to_string(i) + ": ";
        if (!(ch.drift_threshold_celsius > 0.0)) {
            error = prefix + "drift threshold must be positive";
            return false;
        }
        if (!(ch.recovery_threshold_celsius > 0.0) ||
            ch.recovery_threshold_celsius > ch.drift_threshold_celsius) {
            error = prefix + "recovery threshold must be in (0, drift threshold]";
            return false;
        }
        if (ch.detection_persistence_frames == 0 || ch.recovery_persistence_frames == 0) {
            error = prefix + "persistence must be at least one frame";
            return false;
        }
        if (ch.neighbor_count > kMaxNeighbors) {
            error = prefix + "too many neighbors";
            return false;
        }
        if (ch.enabled &&
            (ch.minimum_valid_neighbors == 0 || ch.minimum_valid_neighbors > ch.neighbor_count)) {
            error = prefix + "minimum valid neighbors must be between 1 and the neighbor count";
            return false;
        }
        for (std::uint8_t n = 0; n < ch.neighbor_count; ++n) {
            if (ch.neighbors[n] >= kChannelCount || ch.neighbors[n] == i) {
                error = prefix + "invalid neighbor id";
                return false;
            }
        }
    }
    return true;
}

}  // namespace thermolog
