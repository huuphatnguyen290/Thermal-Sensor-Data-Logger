#include "thermolog/protocol/frame.hpp"
#include "thermolog/types/sensor_status.hpp"

namespace thermolog {

const char* to_string(SensorStatus status) {
    switch (status) {
        case SensorStatus::Valid:
            return "valid";
        case SensorStatus::Disconnected:
            return "disconnected";
        case SensorStatus::OpenCircuit:
            return "open_circuit";
        case SensorStatus::ShortCircuit:
            return "short_circuit";
        case SensorStatus::OutOfRange:
            return "out_of_range";
        case SensorStatus::StaleReading:
            return "stale_reading";
        case SensorStatus::CommunicationError:
            return "communication_error";
        case SensorStatus::DriftDetected:
            return "drift_detected";
        case SensorStatus::Saturated:
            return "saturated";
        case SensorStatus::RateOfChangeExceeded:
            return "rate_of_change_exceeded";
        case SensorStatus::Disabled:
            return "disabled";
        case SensorStatus::Missing:
            return "missing";
    }
    return "unknown";
}

const char* to_string(ClockSyncStatus status) {
    switch (status) {
        case ClockSyncStatus::Unsynchronized:
            return "unsynchronized";
        case ClockSyncStatus::SntpSynchronized:
            return "sntp_synchronized";
        case ClockSyncStatus::SntpHoldover:
            return "sntp_holdover";
        case ClockSyncStatus::ExternalReference:
            return "external_reference";
    }
    return "unknown";
}

const char* to_string(GapReason reason) {
    switch (reason) {
        case GapReason::AcquisitionMissed:
            return "acquisition_missed";
        case GapReason::QueueOverflow:
            return "queue_overflow";
        case GapReason::StorageFull:
            return "storage_full";
        case GapReason::StorageError:
            return "storage_error";
    }
    return "unknown";
}

}  // namespace thermolog
