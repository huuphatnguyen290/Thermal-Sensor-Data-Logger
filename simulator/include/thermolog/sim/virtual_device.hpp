#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "thermolog/acquisition/deadline_scheduler.hpp"
#include "thermolog/acquisition/frame_assembler.hpp"
#include "thermolog/acquisition/spsc_ring.hpp"
#include "thermolog/protocol/ack.hpp"
#include "thermolog/protocol/record_codec.hpp"
#include "thermolog/sensor/calibration.hpp"
#include "thermolog/sensor/validation.hpp"
#include "thermolog/storage/persistent_journal.hpp"
#include "thermolog/uplink/replay_manager.hpp"

namespace thermolog::sim {

// Fixed linear mapping from the device monotonic clock to UTC. Used by the
// virtual device in place of an SNTP-disciplined ClockSyncModel: the host
// clock is the reference, and in accelerated runs the UTC timeline is
// synthetic (frames are flagged kAcceleratedTime).
class LinearTimeMapper final : public ITimeMapper {
public:
    LinearTimeMapper(std::int64_t utc_minus_monotonic_us, std::uint32_t uncertainty_us,
                     ClockSyncStatus status)
        : offset_us_(utc_minus_monotonic_us), uncertainty_us_(uncertainty_us), status_(status) {}

    Mapping to_utc(std::int64_t monotonic_us) const override {
        return {monotonic_us + offset_us_, uncertainty_us_, status_};
    }

private:
    std::int64_t offset_us_;
    std::uint32_t uncertainty_us_;
    ClockSyncStatus status_;
};

struct VirtualDeviceConfig {
    std::string device_id = "sim-001";
    std::uint64_t boot_id = 0;  // 0: pick a random boot id at construction.

    std::int64_t period_us = 100'000;  // 10 Hz
    std::int64_t start_us = 0;         // Monotonic time of slot 0.
    std::int64_t late_tolerance_us = 20'000;

    // Timestamps are synthetic (simulation runs faster or slower than real
    // time). Every frame is then tagged frame_flags::kAcceleratedTime.
    bool accelerated = false;

    JournalConfig journal;  // device_id and boot_id are filled in from above.
    ReplayConfig replay;
    ValidationConfig validation;
};

struct VirtualDeviceStats {
    std::uint64_t slots_acquired = 0;
    std::uint64_t slots_skipped = 0;  // Deadline overruns (become AcquisitionMissed gaps).
    std::uint64_t late_frames = 0;
    std::uint64_t ring_overflows = 0;  // Frames dropped by the level-1 queue.
    std::uint32_t ring_high_water = 0;
    std::uint64_t frames_journaled = 0;
    std::uint64_t frames_rejected_by_journal = 0;  // Storage full / IO error.
    std::uint64_t last_sequence = 0;
    JournalStats journal;
    PendingSummary pending;
    ReplayStats replay;
};

// A software device that runs the same shared code as the ESP32 firmware:
//
//   acquire()      acquisition task: DeadlineScheduler -> FrameAssembler -> SpscRing
//   store()        storage task:     SpscRing -> PersistentJournal (append + flush)
//   poll_uplink()  MQTT task:        PersistentJournal -> ReplayManager -> transport
//
// Each method must be called from one thread only (they may be the same
// thread). post_ack() and post_connection_state() are thread-safe and may be
// called from the MQTT client's callback thread; the events are applied on
// the next poll_uplink().
class VirtualDevice {
public:
    VirtualDevice(VirtualDeviceConfig config, ISensorDriver& driver,
                  const CalibrationTable& calibration, const ITimeMapper* time_mapper = nullptr);

    // Initialises the driver and opens (and recovers) the journal.
    bool open(std::string& error);

    // Acquisition task. Handles the wake-up at monotonic time `now_us`:
    // acquires the due slot, reports skipped slots as a gap and queues the
    // records. Returns false if no slot was due.
    bool acquire(std::int64_t now_us);

    // Storage task. Moves queued records into the journal and makes them
    // durable. Returns the number of records stored.
    std::size_t store();

    // MQTT task. Applies posted connection changes and acks, then publishes
    // what the replay window and rate limit allow.
    std::size_t poll_uplink(std::int64_t now_us, ISampleTransport& transport);

    void post_ack(const AckMessage& ack);
    void post_connection_state(bool connected);

    std::int64_t next_deadline_us() const { return scheduler_.next_deadline_us(); }
    VirtualDeviceStats stats() const;

    const std::string& device_id() const { return config_.device_id; }
    std::uint64_t boot_id() const { return config_.boot_id; }
    PersistentJournal& journal() { return journal_; }
    const AcquisitionCounters& acquisition_counters() const { return assembler_.counters(); }

private:
    static constexpr std::size_t kRingCapacity = 64;  // 6.4 s of frames at 10 Hz.

    bool push(const Record& record);

    VirtualDeviceConfig config_;
    ISensorDriver& driver_;
    SensorValidator validator_;
    FrameAssembler assembler_;
    DeadlineScheduler scheduler_;
    SpscRing<Record, kRingCapacity> ring_;
    PersistentJournal journal_;
    ReplayManager replay_;

    // Acquisition-task state: frames lost to a full ring, reported as one
    // QueueOverflow gap as soon as the ring has room again.
    std::uint64_t overflow_first_ = 0;
    std::uint32_t overflow_count_ = 0;
    AcquisitionFrame frame_scratch_;

    std::atomic<std::uint64_t> slots_acquired_{0};
    std::atomic<std::uint64_t> slots_skipped_{0};
    std::atomic<std::uint64_t> late_frames_{0};
    std::atomic<std::uint64_t> last_sequence_{0};
    std::atomic<std::uint64_t> frames_journaled_{0};
    std::atomic<std::uint64_t> frames_rejected_{0};

    mutable std::mutex mailbox_mutex_;
    std::vector<AckMessage> pending_acks_;
    int pending_connection_ = -1;  // -1: no change, 0: lost, 1: established.
    ReplayStats replay_stats_snapshot_;
};

std::uint64_t random_boot_id();

}  // namespace thermolog::sim
