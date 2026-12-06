#pragma once

#include <array>
#include <cstdint>

#include "thermolog/fault/detection_config.hpp"
#include "thermolog/fault/fault_state_machine.hpp"
#include "thermolog/protocol/frame.hpp"

namespace thermolog {

struct ChannelEvaluation {
    enum class Outcome : std::uint8_t {
        Evaluated = 0,
        Disabled,               // Detection switched off for this channel.
        SensorInvalid,          // The channel itself has no usable reading.
        InsufficientNeighbors,  // Too few valid, healthy neighbours for a reference.
        ContaminatedReference,  // Most neighbours deviate the opposite way (see process()).
    };

    Outcome outcome = Outcome::Disabled;
    std::uint8_t valid_neighbors = 0;
    double temperature_celsius = 0.0;
    double reference_celsius = 0.0;
    double deviation_celsius = 0.0;
    FaultState state = FaultState::Healthy;
    Transition transition = Transition::None;
};

struct DetectionResult {
    std::uint64_t sequence = 0;
    std::int64_t timestamp_us = 0;
    std::array<ChannelEvaluation, kChannelCount> channels{};
    std::uint16_t fault_mask = 0;  // Channels with an open incident (FAULT or RECOVERING).
    std::uint8_t transitions = 0;  // Channels whose state changed in this frame.
};

// Neighbour-median drift detector for one device boot.
//
//   reference = median(temperatures of valid neighbours that are not
//                      themselves in FAULT/RECOVERING)
//   deviation = temperature - reference - baseline_offset
//   candidate = |deviation| > threshold          (strict)
//
// The target sensor never contributes to its own reference, and a sensor
// with a confirmed fault stops contributing to its neighbours' references,
// so several simultaneous faults are still detected as long as each faulty
// channel keeps enough healthy neighbours.
//
// Ordering: frames must be presented in acquisition (sequence) order. Older
// or repeated sequences are refused, so replayed or duplicated frames can
// never be evaluated twice. Missing frames are skipped without touching the
// persistence counters.
//
// Fixed-size state, no allocation: suitable for the optional on-device
// fault task as well as the backend.
class NeighborDriftDetector {
public:
    explicit NeighborDriftDetector(const FaultDetectionConfig& config);

    // Returns false (and leaves state untouched) for an out-of-order frame.
    bool process(const AcquisitionFrame& frame, DetectionResult& out);

    // Records that sequences below `next_sequence` will never arrive (gap).
    void skip_to(std::uint64_t next_sequence);

    std::uint64_t next_sequence() const { return next_sequence_; }
    const FaultStateMachine& machine(std::size_t channel) const { return machines_.at(channel); }
    const FaultDetectionConfig& config() const { return config_; }
    // Frames on which `channel` could not be judged: too few neighbours or a
    // contaminated reference.
    std::uint64_t insufficient_reference_frames(std::size_t channel) const {
        return insufficient_.at(channel);
    }

    // Persistence across restarts (backend) and replays.
    struct Snapshot {
        std::uint64_t next_sequence = 0;
        std::array<FaultStateMachine::Snapshot, kChannelCount> channels{};
        std::array<std::uint64_t, kChannelCount> insufficient{};
    };
    Snapshot snapshot() const;
    void restore(const Snapshot& snapshot);

    // Median of the usable neighbour readings of `channel`, skipping channels
    // whose bit is set in `exclude_mask`. Returns false if fewer than the
    // configured minimum are available.
    static bool neighbor_reference(const ChannelDetectionConfig& config,
                                   const AcquisitionFrame& frame, std::uint16_t exclude_mask,
                                   double& reference_celsius, std::uint8_t& valid_neighbors);

private:
    FaultDetectionConfig config_;
    std::array<FaultStateMachine, kChannelCount> machines_{};
    std::array<std::uint64_t, kChannelCount> insufficient_{};
    std::uint64_t next_sequence_ = 0;
};

// Learns per-channel baseline offsets (the expected sensor - neighbour
// median difference under normal operation, e.g. from a static gradient)
// from a fault-free calibration recording. Apply the result before running
// the detector on acceptance data; never fit it on the data being evaluated.
class BaselineEstimator {
public:
    explicit BaselineEstimator(const FaultDetectionConfig& config) : config_(config) {}

    void add(const AcquisitionFrame& frame);

    // Sets baseline_offset_celsius for every channel with at least
    // `min_samples` evaluated frames; returns the number of channels updated.
    std::size_t apply(FaultDetectionConfig& config, std::uint64_t min_samples = 100) const;

    std::uint64_t samples(std::size_t channel) const { return count_.at(channel); }
    double mean_offset(std::size_t channel) const;

private:
    FaultDetectionConfig config_;
    std::array<double, kChannelCount> sum_{};
    std::array<std::uint64_t, kChannelCount> count_{};
};

}  // namespace thermolog
