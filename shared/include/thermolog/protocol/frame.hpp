#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "thermolog/types/sensor_status.hpp"

namespace thermolog {

inline constexpr std::size_t kChannelCount = 16;

// Sentinel for "no temperature value available" (e.g. communication error).
// Fixed-point millidegrees: 25.375 C == 25375. The representation resolution
// says nothing about the physical accuracy of the measurement chain.
inline constexpr std::int32_t kNoTemperature = std::numeric_limits<std::int32_t>::min();

// Sentinel for "UTC unknown" (device clock not synchronised yet).
inline constexpr std::int64_t kUtcUnknown = std::numeric_limits<std::int64_t>::min();

enum class ClockSyncStatus : std::uint8_t {
    Unsynchronized = 0,     // No UTC mapping; only monotonic timestamps are meaningful.
    SntpSynchronized = 1,   // UTC derived from a recent SNTP exchange.
    SntpHoldover = 2,       // Last SNTP sync is older than the holdover limit.
    ExternalReference = 3,  // Disciplined by an external reference (e.g. GNSS PPS).
};

inline constexpr std::uint8_t kMaxClockSyncStatusValue = 3;

// Frame-level flags.
namespace frame_flags {
inline constexpr std::uint16_t kSimulated = 1U << 0;       // Produced by a simulated driver.
inline constexpr std::uint16_t kDeadlineMissed = 1U << 1;  // Acquired later than its deadline.
inline constexpr std::uint16_t kAcceleratedTime =
    1U << 2;  // Timestamps are synthetic (accelerated sim).
inline constexpr std::uint16_t kKnownMask = kSimulated | kDeadlineMissed | kAcceleratedTime;
}  // namespace frame_flags

// One acquisition of all channels.
//
// Identity: (device_id, boot_id, sequence). device_id and boot_id are carried
// once per batch / journal segment rather than repeated in every frame.
//
// sequence is the index of the *scheduled acquisition slot* since boot, so a
// skipped slot leaves a hole in the sequence space that is reported explicitly
// (see GapRecord) instead of being silently renumbered.
struct AcquisitionFrame {
    std::uint64_t sequence = 0;
    std::int64_t scheduled_monotonic_us =
        0;                                   // Deadline of this slot on the device monotonic clock.
    std::int64_t acquired_monotonic_us = 0;  // Best estimate of the physical sample instant.
    std::int64_t utc_timestamp_us =
        kUtcUnknown;  // Derived from acquired_monotonic_us via the sync model.
    std::uint32_t timestamp_uncertainty_us = 0;  // Bound on |acquired - true sample instant|.
    ClockSyncStatus clock_status = ClockSyncStatus::Unsynchronized;
    std::uint16_t flags = 0;
    std::uint16_t fault_channel_mask = 0;  // Channels flagged by on-device fault detection.
    std::int32_t cold_junction_mc = kNoTemperature;
    std::array<std::int32_t, kChannelCount> temperatures_mc{};
    std::array<SensorStatus, kChannelCount> status{};

    // Bit i set when channel i carries a usable temperature.
    std::uint16_t valid_channel_mask() const {
        std::uint16_t mask = 0;
        for (std::size_t i = 0; i < kChannelCount; ++i) {
            if (has_usable_temperature(status[i]) && temperatures_mc[i] != kNoTemperature) {
                mask = static_cast<std::uint16_t>(mask | (1U << i));
            }
        }
        return mask;
    }

    bool operator==(const AcquisitionFrame& other) const;
    bool operator!=(const AcquisitionFrame& other) const { return !(*this == other); }
};

enum class GapReason : std::uint8_t {
    AcquisitionMissed = 1,  // Scheduler skipped the slot (deadline overrun).
    QueueOverflow = 2,      // In-memory acquisition queue was full.
    StorageFull = 3,        // Persistent spool refused the frame (no overwrite of unacked data).
    StorageError = 4,       // Write to persistent storage failed.
};

inline constexpr std::uint8_t kMinGapReasonValue = 1;
inline constexpr std::uint8_t kMaxGapReasonValue = 4;

// Explicit report that `count` consecutive sequence numbers starting at
// `first_sequence` will never be delivered. Lets the backend distinguish
// acquisition/storage loss from transport loss and keep acknowledging.
struct GapRecord {
    std::uint64_t first_sequence = 0;
    std::uint32_t count = 0;
    GapReason reason = GapReason::AcquisitionMissed;

    bool operator==(const GapRecord& other) const {
        return first_sequence == other.first_sequence && count == other.count &&
               reason == other.reason;
    }
};

const char* to_string(ClockSyncStatus status);
const char* to_string(GapReason reason);

}  // namespace thermolog
