#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "thermolog/protocol/frame.hpp"
#include "thermolog/util/json.hpp"

namespace thermolog {

inline constexpr std::size_t kMaxNeighbors = 8;

// Neighbour-based drift detection settings for one channel.
//
// Neighbours are listed explicitly: channel numbering says nothing about
// physical placement, so adjacency always comes from configuration.
struct ChannelDetectionConfig {
    bool enabled = true;
    std::array<std::uint8_t, kMaxNeighbors> neighbors{};
    std::uint8_t neighbor_count = 0;

    // A frame is a drift candidate when |deviation| > drift_threshold
    // (strictly greater: exactly 2.000 C does not qualify).
    double drift_threshold_celsius = 2.0;
    // A fault starts recovering once |deviation| < recovery_threshold. The
    // gap between the two thresholds is the hysteresis band.
    double recovery_threshold_celsius = 1.5;

    // Reference requires at least this many valid, non-faulted neighbours.
    std::uint8_t minimum_valid_neighbors = 3;

    // Consecutive evaluated frames above threshold before SUSPECT -> FAULT,
    // and consecutive frames below the recovery threshold before
    // RECOVERING -> HEALTHY. At 10 Hz, 10 frames is ~1 s.
    std::uint32_t detection_persistence_frames = 10;
    std::uint32_t recovery_persistence_frames = 20;

    // Expected steady-state difference (sensor - neighbour median) caused by
    // a legitimate spatial gradient. Subtracted before thresholding.
    double baseline_offset_celsius = 0.0;

    bool has_neighbor(std::uint8_t channel) const;
};

struct FaultDetectionConfig {
    std::array<ChannelDetectionConfig, kChannelCount> channels{};

    // Default 4x4 grid (row-major, channel 0 top-left) with 4-connected
    // adjacency:
    //
    //   0 -- 1 -- 2 -- 3
    //   |    |    |    |
    //   4 -- 5 -- 6 -- 7
    //   |    |    |    |
    //   8 -- 9 -- 10 - 11
    //   |    |    |    |
    //   12 - 13 - 14 - 15
    //
    // Corners have two neighbours, so their minimum is two; edges and the
    // interior require three.
    static FaultDetectionConfig default_grid();

    // Overrides from JSON:
    //   {"defaults": {"driftThresholdCelsius": 2.0, "recoveryThresholdCelsius": 1.5,
    //                 "detectionPersistenceFrames": 10, "recoveryPersistenceFrames": 20,
    //                 "minimumValidNeighbors": 3},
    //    "channels": [{"channelId": 5, "neighbors": [1, 4, 6, 9],
    //                  "minimumValidNeighbors": 3, "baselineOffsetCelsius": 0.4,
    //                  "enabled": true, ...}]}
    // "defaults" apply to every channel (minimumValidNeighbors is capped at
    // the channel's neighbour count); per-channel entries override them.
    // Each channel's neighbour list is used as given; symmetry is not
    // required. Returns false and leaves the config unchanged on error.
    bool load_json(const JsonValue& document, std::string& error);

    // Checks internal consistency (thresholds, persistence, neighbour ids).
    bool validate(std::string& error) const;
};

}  // namespace thermolog
