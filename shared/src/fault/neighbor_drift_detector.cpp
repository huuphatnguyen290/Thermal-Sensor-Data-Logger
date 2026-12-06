#include "thermolog/fault/neighbor_drift_detector.hpp"

#include <cmath>

namespace thermolog {

namespace {

bool usable(const AcquisitionFrame& frame, std::size_t channel) {
    return has_usable_temperature(frame.status[channel]) &&
           frame.temperatures_mc[channel] != kNoTemperature;
}

double celsius(std::int32_t mc) {
    return static_cast<double>(mc) / 1000.0;
}

}  // namespace

bool NeighborDriftDetector::neighbor_reference(const ChannelDetectionConfig& config,
                                               const AcquisitionFrame& frame,
                                               std::uint16_t exclude_mask,
                                               double& reference_celsius,
                                               std::uint8_t& valid_neighbors) {
    // Work in integer millidegrees so the strict threshold comparison is
    // exact: the median of two integers is a multiple of 0.5 mC, which a
    // double represents exactly.
    std::array<std::int32_t, kMaxNeighbors> values{};
    std::size_t n = 0;
    for (std::uint8_t i = 0; i < config.neighbor_count; ++i) {
        const std::uint8_t ch = config.neighbors[i];
        if ((exclude_mask & (1U << ch)) != 0 || !usable(frame, ch)) {
            continue;
        }
        // Insertion sort: at most eight values.
        std::size_t pos = n++;
        while (pos > 0 && values[pos - 1] > frame.temperatures_mc[ch]) {
            values[pos] = values[pos - 1];
            --pos;
        }
        values[pos] = frame.temperatures_mc[ch];
    }
    valid_neighbors = static_cast<std::uint8_t>(n);
    if (n == 0 || n < config.minimum_valid_neighbors) {
        return false;
    }
    const double median_mc =
        (n % 2 == 1)
            ? static_cast<double>(values[n / 2])
            : (static_cast<double>(values[n / 2 - 1]) + static_cast<double>(values[n / 2])) / 2.0;
    reference_celsius = median_mc / 1000.0;
    return true;
}

NeighborDriftDetector::NeighborDriftDetector(const FaultDetectionConfig& config) : config_(config) {
}

void NeighborDriftDetector::skip_to(std::uint64_t next_sequence) {
    if (next_sequence > next_sequence_) {
        next_sequence_ = next_sequence;
    }
}

bool NeighborDriftDetector::process(const AcquisitionFrame& frame, DetectionResult& out) {
    if (frame.sequence < next_sequence_) {
        return false;
    }
    out = DetectionResult{};
    out.sequence = frame.sequence;
    out.timestamp_us = frame.utc_timestamp_us != kUtcUnknown ? frame.utc_timestamp_us
                                                             : frame.acquired_monotonic_us;

    // Confirmed faults (as of the previous frame) are excluded from every
    // reference so one bad sensor cannot drag its neighbours' medians.
    std::uint16_t faulted = 0;
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        if (machines_[ch].has_incident()) {
            faulted = static_cast<std::uint16_t>(faulted | (1U << ch));
        }
    }

    // Pass 1: references and deviations for every channel.
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        const ChannelDetectionConfig& cfg = config_.channels[ch];
        ChannelEvaluation& ev = out.channels[ch];
        if (!cfg.enabled) {
            ev.outcome = ChannelEvaluation::Outcome::Disabled;
            continue;
        }
        if (!usable(frame, ch)) {
            ev.outcome = ChannelEvaluation::Outcome::SensorInvalid;
            continue;
        }
        ev.temperature_celsius = celsius(frame.temperatures_mc[ch]);
        if (!neighbor_reference(cfg, frame, faulted, ev.reference_celsius, ev.valid_neighbors)) {
            ev.outcome = ChannelEvaluation::Outcome::InsufficientNeighbors;
            ++insufficient_[ch];
            continue;
        }
        ev.outcome = ChannelEvaluation::Outcome::Evaluated;
        // Millidegree arithmetic keeps the threshold test exact: a sensor exactly
        // 2.000 C from its reference yields a deviation of exactly 2.0.
        // The median is a multiple of 0.5 mC; recover it exactly from the
        // celsius value before subtracting.
        const double reference_mc = std::round(ev.reference_celsius * 2000.0) / 2.0;
        const double deviation_mc = static_cast<double>(frame.temperatures_mc[ch]) - reference_mc -
                                    cfg.baseline_offset_celsius * 1000.0;
        ev.deviation_celsius = deviation_mc / 1000.0;
    }

    // Pass 1b: contaminated references. When at least half of a candidate's
    // valid neighbours are themselves candidates deviating the other way, the
    // median is more likely pulled by those neighbours than the candidate is
    // wrong (e.g. a healthy sensor between two drifting ones, or a corner
    // whose two-point median contains one large fault). The frame is then
    // treated like an insufficient reference: counters hold, nothing is blamed.
    std::uint16_t contaminated = 0;
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        const ChannelDetectionConfig& cfg = config_.channels[ch];
        const ChannelEvaluation& ev = out.channels[ch];
        if (ev.outcome != ChannelEvaluation::Outcome::Evaluated ||
            !(std::fabs(ev.deviation_celsius) > cfg.drift_threshold_celsius)) {
            continue;
        }
        std::uint32_t opposing = 0;
        for (std::uint8_t i = 0; i < cfg.neighbor_count; ++i) {
            const std::uint8_t n = cfg.neighbors[i];
            const ChannelEvaluation& nb = out.channels[n];
            if (nb.outcome == ChannelEvaluation::Outcome::Evaluated && (faulted & (1U << n)) == 0 &&
                std::fabs(nb.deviation_celsius) > config_.channels[n].drift_threshold_celsius &&
                nb.deviation_celsius * ev.deviation_celsius < 0.0) {
                ++opposing;
            }
        }
        if (opposing > 0 && 2 * opposing >= ev.valid_neighbors) {
            contaminated = static_cast<std::uint16_t>(contaminated | (1U << ch));
        }
    }
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        if ((contaminated & (1U << ch)) != 0) {
            out.channels[ch].outcome = ChannelEvaluation::Outcome::ContaminatedReference;
            ++insufficient_[ch];
        }
    }

    // Pass 2: advance the state machines.
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        const ChannelDetectionConfig& cfg = config_.channels[ch];
        ChannelEvaluation& ev = out.channels[ch];
        if (ev.outcome == ChannelEvaluation::Outcome::Evaluated) {
            // Same-direction deviation on a neighbour suggests a real local
            // temperature difference rather than a single drifting sensor.
            bool agree = false;
            for (std::uint8_t i = 0; i < cfg.neighbor_count && !agree; ++i) {
                const ChannelEvaluation& nb = out.channels[cfg.neighbors[i]];
                agree = nb.outcome == ChannelEvaluation::Outcome::Evaluated &&
                        nb.deviation_celsius * ev.deviation_celsius > 0.0 &&
                        std::fabs(nb.deviation_celsius) > 0.5 * cfg.drift_threshold_celsius;
            }
            ChannelObservation obs;
            obs.sequence = frame.sequence;
            obs.timestamp_us = out.timestamp_us;
            obs.temperature_celsius = ev.temperature_celsius;
            obs.reference_celsius = ev.reference_celsius;
            obs.deviation_celsius = ev.deviation_celsius;
            ev.transition = machines_[ch].observe(cfg, obs, agree);
            if (ev.transition != Transition::None) {
                ++out.transitions;
            }
        }
        ev.state = machines_[ch].state();
        if (machines_[ch].has_incident()) {
            out.fault_mask = static_cast<std::uint16_t>(out.fault_mask | (1U << ch));
        }
    }
    next_sequence_ = frame.sequence + 1;
    return true;
}

NeighborDriftDetector::Snapshot NeighborDriftDetector::snapshot() const {
    Snapshot s;
    s.next_sequence = next_sequence_;
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        s.channels[ch] = machines_[ch].snapshot();
    }
    s.insufficient = insufficient_;
    return s;
}

void NeighborDriftDetector::restore(const Snapshot& snapshot) {
    next_sequence_ = snapshot.next_sequence;
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        machines_[ch].restore(snapshot.channels[ch]);
    }
    insufficient_ = snapshot.insufficient;
}

void BaselineEstimator::add(const AcquisitionFrame& frame) {
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        const ChannelDetectionConfig& cfg = config_.channels[ch];
        if (!cfg.enabled || !usable(frame, ch)) {
            continue;
        }
        double reference = 0.0;
        std::uint8_t valid = 0;
        if (!NeighborDriftDetector::neighbor_reference(cfg, frame, 0, reference, valid)) {
            continue;
        }
        sum_[ch] += celsius(frame.temperatures_mc[ch]) - reference;
        ++count_[ch];
    }
}

double BaselineEstimator::mean_offset(std::size_t channel) const {
    return count_.at(channel) == 0 ? 0.0
                                   : sum_.at(channel) / static_cast<double>(count_.at(channel));
}

std::size_t BaselineEstimator::apply(FaultDetectionConfig& config,
                                     std::uint64_t min_samples) const {
    std::size_t updated = 0;
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        if (count_[ch] >= min_samples && count_[ch] > 0) {
            config.channels[ch].baseline_offset_celsius = mean_offset(ch);
            ++updated;
        }
    }
    return updated;
}

}  // namespace thermolog
