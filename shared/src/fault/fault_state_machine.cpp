#include "thermolog/fault/fault_state_machine.hpp"

#include <cmath>

namespace thermolog {

const char* to_string(FaultState state) {
    switch (state) {
        case FaultState::Healthy:
            return "healthy";
        case FaultState::Suspect:
            return "suspect";
        case FaultState::Fault:
            return "fault";
        case FaultState::Recovering:
            return "recovering";
    }
    return "unknown";
}

const char* to_string(FaultClass fault_class) {
    switch (fault_class) {
        case FaultClass::SensorDrift:
            return "sensor_drift";
        case FaultClass::LocalizedAnomaly:
            return "localized_anomaly";
    }
    return "unknown";
}

const char* to_string(Transition transition) {
    switch (transition) {
        case Transition::None:
            return "none";
        case Transition::BecameSuspect:
            return "became_suspect";
        case Transition::SuspicionCleared:
            return "suspicion_cleared";
        case Transition::FaultDetected:
            return "fault_detected";
        case Transition::RecoveryStarted:
            return "recovery_started";
        case Transition::RecoveryAborted:
            return "recovery_aborted";
        case Transition::FaultResolved:
            return "fault_resolved";
    }
    return "unknown";
}

namespace {

void track(FaultIncident& incident, const ChannelObservation& obs, bool above) {
    const double magnitude = std::fabs(obs.deviation_celsius);
    if (magnitude > incident.max_abs_deviation_celsius) {
        incident.max_abs_deviation_celsius = magnitude;
        incident.max_deviation_celsius = obs.deviation_celsius;
    }
    if (above) {
        ++incident.supporting_frames;
    }
}

}  // namespace

Transition FaultStateMachine::observe(const ChannelDetectionConfig& config,
                                      const ChannelObservation& obs, bool neighbors_agree) {
    const double magnitude = std::fabs(obs.deviation_celsius);
    const bool above = magnitude > config.drift_threshold_celsius;
    const bool recovered = magnitude < config.recovery_threshold_celsius;

    auto confirm = [&]() {
        incident_ = candidate_;
        incident_.fault_class =
            neighbors_agree ? FaultClass::LocalizedAnomaly : FaultClass::SensorDrift;
        incident_.detected_sequence = obs.sequence;
        incident_.detected_timestamp_us = obs.timestamp_us;
        incident_.temperature_at_detection_celsius = obs.temperature_celsius;
        incident_.reference_at_detection_celsius = obs.reference_celsius;
        incident_.deviation_at_detection_celsius = obs.deviation_celsius;
        state_ = FaultState::Fault;
        counter_ = 0;
        return Transition::FaultDetected;
    };
    auto resolve = [&]() {
        incident_.resolved = true;
        incident_.resolved_sequence = obs.sequence;
        incident_.resolved_timestamp_us = obs.timestamp_us;
        state_ = FaultState::Healthy;
        counter_ = 0;
        return Transition::FaultResolved;
    };

    switch (state_) {
        case FaultState::Healthy:
            if (!above) {
                return Transition::None;
            }
            candidate_ = FaultIncident{};
            candidate_.onset_sequence = obs.sequence;
            candidate_.onset_timestamp_us = obs.timestamp_us;
            track(candidate_, obs, true);
            counter_ = 1;
            if (counter_ >= config.detection_persistence_frames) {
                return confirm();
            }
            state_ = FaultState::Suspect;
            return Transition::BecameSuspect;

        case FaultState::Suspect:
            if (!above) {
                // A brief excursion (noise spike) never becomes an incident.
                state_ = FaultState::Healthy;
                counter_ = 0;
                return Transition::SuspicionCleared;
            }
            track(candidate_, obs, true);
            if (++counter_ >= config.detection_persistence_frames) {
                return confirm();
            }
            return Transition::None;

        case FaultState::Fault:
            track(incident_, obs, above);
            if (!recovered) {
                return Transition::None;
            }
            counter_ = 1;
            if (counter_ >= config.recovery_persistence_frames) {
                return resolve();
            }
            state_ = FaultState::Recovering;
            return Transition::RecoveryStarted;

        case FaultState::Recovering:
            track(incident_, obs, above);
            if (!recovered) {
                state_ = FaultState::Fault;
                counter_ = 0;
                return Transition::RecoveryAborted;
            }
            if (++counter_ >= config.recovery_persistence_frames) {
                return resolve();
            }
            return Transition::None;
    }
    return Transition::None;
}

void FaultStateMachine::restore(const Snapshot& snapshot) {
    state_ = snapshot.state;
    counter_ = snapshot.counter;
    candidate_ = snapshot.candidate;
    incident_ = snapshot.incident;
}

}  // namespace thermolog
