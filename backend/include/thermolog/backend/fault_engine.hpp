#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "thermolog/backend/sqlite.hpp"
#include "thermolog/fault/neighbor_drift_detector.hpp"

namespace thermolog::backend {

struct FaultEngineConfig {
    FaultDetectionConfig detection = FaultDetectionConfig::default_grid();

    // Incidents whose detection frame is older than this (by its acquisition
    // UTC timestamp) are marked historical: they were found while replaying
    // a backlog and must not be presented as new real-time alerts.
    std::int64_t live_window_us = 60'000'000;

    // Frames evaluated per transaction, to keep the writer lock short.
    std::size_t frames_per_transaction = 6'000;
};

struct FaultEvent {
    std::string fault_id;
    std::string device_id;
    std::uint64_t boot_id = 0;
    std::uint8_t channel = 0;
    Transition transition = Transition::None;  // FaultDetected or FaultResolved.
    FaultIncident incident;
    bool historical = false;
};

class IFaultPublisher {
public:
    virtual ~IFaultPublisher() = default;
    virtual void publish_fault(const FaultEvent& event) = 0;
};

struct FaultEngineStats {
    std::uint64_t frames_evaluated = 0;
    std::uint64_t faults_detected = 0;
    std::uint64_t faults_resolved = 0;
};

// Backend fault detection over committed data.
//
// Ordering and idempotence: for every boot the engine evaluates exactly the
// frames in [detector cursor, contiguous ack boundary), in sequence order.
// The detector state, its cursor and any incident rows are written in one
// transaction, so each frame is evaluated once even if it was delivered out
// of order, duplicated, or replayed after an outage, and a backend restart
// resumes where it stopped. Gaps are skipped without resetting persistence.
//
// Incident ids are deterministic (device, boot, channel, onset sequence).
//
// Uses the ingestion writer's connection; not thread-safe.
class FaultEngine {
public:
    FaultEngine(Database& db, FaultEngineConfig config);

    // Evaluates newly committed frames of one boot. Returns the incident
    // transitions that were committed (for publication).
    std::vector<FaultEvent> process_boot(const std::string& device_id, std::uint64_t boot_id,
                                         std::int64_t now_utc_us);

    // Evaluates every boot with unevaluated committed frames (e.g. at startup).
    std::vector<FaultEvent> process_pending(std::int64_t now_utc_us);

    const FaultEngineStats& stats() const { return stats_; }
    const FaultEngineConfig& config() const { return config_; }

private:
    struct BootRow {
        std::int64_t boot_key = 0;
        std::string device_id;
        std::uint64_t boot_id = 0;
        std::uint64_t committed_end = 0;
    };

    void process(const BootRow& boot, std::int64_t now_utc_us, std::vector<FaultEvent>& events);
    bool process_chunk(const BootRow& boot, NeighborDriftDetector& detector,
                       std::int64_t now_utc_us, std::vector<FaultEvent>& events);

    Database& db_;
    FaultEngineConfig config_;
    FaultEngineStats stats_;
};

// Text encoding of a detector snapshot for the fault_detector_state table.
std::string encode_detector_snapshot(const NeighborDriftDetector::Snapshot& snapshot);
bool decode_detector_snapshot(const std::string& text, NeighborDriftDetector::Snapshot& out);

std::string make_fault_id(const std::string& device_id, std::uint64_t boot_id, std::uint8_t channel,
                          std::uint64_t onset_sequence);

// JSON payload for the faults topic.
std::string fault_event_json(const FaultEvent& event);

}  // namespace thermolog::backend
