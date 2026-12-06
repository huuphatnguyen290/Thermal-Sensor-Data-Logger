#pragma once

#include <cstdint>

#include "thermolog/fault/detection_config.hpp"

namespace thermolog {

enum class FaultState : std::uint8_t {
    Healthy = 0,
    Suspect = 1,     // Above threshold, persistence not yet met.
    Fault = 2,       // Confirmed: an incident is open.
    Recovering = 3,  // Back inside the recovery band, waiting for persistence.
};

const char* to_string(FaultState state);

// What a confirmed incident is most likely to be. A neighbour deviation is
// evidence, not proof: if adjacent sensors deviate the same way, the cause is
// more plausibly a real local temperature difference than one bad sensor.
enum class FaultClass : std::uint8_t {
    SensorDrift = 1,       // Isolated deviation from an otherwise consistent neighbourhood.
    LocalizedAnomaly = 2,  // Neighbours deviate in the same direction (hot/cold spot).
};

const char* to_string(FaultClass fault_class);

// One evaluated frame for one channel.
struct ChannelObservation {
    std::uint64_t sequence = 0;
    std::int64_t timestamp_us = 0;  // Acquisition time (UTC if known, else monotonic).
    double temperature_celsius = 0.0;
    double reference_celsius = 0.0;
    double deviation_celsius = 0.0;  // temperature - reference - baseline offset.
};

// Open or closed drift incident on one channel.
struct FaultIncident {
    FaultClass fault_class = FaultClass::SensorDrift;
    std::uint64_t onset_sequence = 0;  // First frame of the qualifying run.
    std::int64_t onset_timestamp_us = 0;
    std::uint64_t detected_sequence = 0;  // Frame that confirmed the fault.
    std::int64_t detected_timestamp_us = 0;
    double temperature_at_detection_celsius = 0.0;
    double reference_at_detection_celsius = 0.0;
    double deviation_at_detection_celsius = 0.0;
    double max_abs_deviation_celsius = 0.0;
    double max_deviation_celsius = 0.0;   // Signed value of the largest |deviation|.
    std::uint32_t supporting_frames = 0;  // Evaluated frames above threshold.
    bool resolved = false;
    std::uint64_t resolved_sequence = 0;
    std::int64_t resolved_timestamp_us = 0;
};

enum class Transition : std::uint8_t {
    None = 0,
    BecameSuspect,
    SuspicionCleared,
    FaultDetected,  // Incident opened.
    RecoveryStarted,
    RecoveryAborted,
    FaultResolved,  // Incident closed.
};

const char* to_string(Transition transition);

// Persistence and hysteresis for one channel:
//
//   HEALTHY --|dev| > T--> SUSPECT --(N consecutive)--> FAULT
//      ^                      |                           |
//      +----|dev| <= T--------+                     |dev| < R
//      |                                                  v
//      +--------(M consecutive |dev| < R)----------- RECOVERING
//                                                         |
//                              FAULT <---|dev| >= R-------+
//
// T = drift threshold (strict >), R = recovery threshold (< T). Frames that
// cannot be evaluated (invalid sensor, too few neighbours, missing frame)
// neither advance nor reset the counters: persistence counts consecutive
// *evaluated* frames.
class FaultStateMachine {
public:
    // Evaluates one frame. `neighbors_agree` tells whether adjacent channels
    // deviate in the same direction (used only to classify a new incident).
    Transition observe(const ChannelDetectionConfig& config, const ChannelObservation& obs,
                       bool neighbors_agree);

    FaultState state() const { return state_; }
    bool has_incident() const {
        return state_ == FaultState::Fault || state_ == FaultState::Recovering;
    }
    // The open incident, or the one that was just resolved.
    const FaultIncident& incident() const { return incident_; }
    std::uint32_t counter() const { return counter_; }

    // Full state, for persisting the detector across restarts.
    struct Snapshot {
        FaultState state = FaultState::Healthy;
        std::uint32_t counter = 0;
        FaultIncident candidate;  // Run being qualified while SUSPECT.
        FaultIncident incident;
    };
    Snapshot snapshot() const { return {state_, counter_, candidate_, incident_}; }
    void restore(const Snapshot& snapshot);

private:
    FaultState state_ = FaultState::Healthy;
    std::uint32_t counter_ = 0;
    FaultIncident candidate_;
    FaultIncident incident_;
};

}  // namespace thermolog
