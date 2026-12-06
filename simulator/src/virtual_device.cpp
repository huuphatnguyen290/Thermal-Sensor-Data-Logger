#include "thermolog/sim/virtual_device.hpp"

#include <random>
#include <utility>

namespace thermolog::sim {

std::uint64_t random_boot_id() {
    std::random_device rd;
    std::uint64_t id = 0;
    while (id == 0) {
        id = (static_cast<std::uint64_t>(rd()) << 32U) ^ rd();
    }
    return id;
}

namespace {

VirtualDeviceConfig normalized(VirtualDeviceConfig config) {
    if (config.boot_id == 0) {
        config.boot_id = random_boot_id();
    }
    config.journal.device_id = config.device_id;
    config.journal.boot_id = config.boot_id;
    return config;
}

}  // namespace

VirtualDevice::VirtualDevice(VirtualDeviceConfig config, ISensorDriver& driver,
                             const CalibrationTable& calibration, const ITimeMapper* time_mapper)
    : config_(normalized(std::move(config))),
      driver_(driver),
      validator_(config_.validation),
      assembler_(driver_, calibration, validator_, time_mapper),
      scheduler_(config_.start_us, config_.period_us, config_.late_tolerance_us),
      journal_(config_.journal),
      replay_(journal_, config_.device_id, config_.replay) {
}

bool VirtualDevice::open(std::string& error) {
    if (!driver_.initialize()) {
        error = std::string("sensor driver '") + driver_.name() + "' failed to initialise";
        return false;
    }
    return journal_.open(error);
}

bool VirtualDevice::push(const Record& record) {
    // An earlier overflow must be reported before anything newer, otherwise
    // the journal would see the sequence jump without knowing why.
    if (overflow_count_ > 0) {
        const GapRecord gap{overflow_first_, overflow_count_, GapReason::QueueOverflow};
        if (!ring_.try_push(Record::of(gap))) {
            return false;
        }
        overflow_count_ = 0;
    }
    return ring_.try_push(record);
}

bool VirtualDevice::acquire(std::int64_t now_us) {
    DeadlineScheduler::Slot slot;
    if (!scheduler_.on_wakeup(now_us, slot)) {
        return false;
    }
    if (slot.skipped_count > 0) {
        slots_skipped_.fetch_add(slot.skipped_count, std::memory_order_relaxed);
        const GapRecord gap{slot.skipped_first, slot.skipped_count, GapReason::AcquisitionMissed};
        if (!push(Record::of(gap))) {
            // The skipped slots and this one are folded into one overflow gap.
            if (overflow_count_ == 0) {
                overflow_first_ = slot.skipped_first;
            }
            overflow_count_ += slot.skipped_count;
        }
    }

    // Accelerated runs evaluate the scene at the scheduled instant; there is
    // no real wake-up latency to account for.
    const std::int64_t trigger_us = config_.accelerated ? slot.scheduled_us : now_us;
    assembler_.assemble(slot, trigger_us, frame_scratch_);
    if (config_.accelerated) {
        frame_scratch_.flags |= frame_flags::kAcceleratedTime;
    }
    if (slot.late) {
        late_frames_.fetch_add(1, std::memory_order_relaxed);
    }
    if (!push(Record::of(frame_scratch_))) {
        if (overflow_count_ == 0) {
            overflow_first_ = slot.sequence;
        }
        ++overflow_count_;
    }
    slots_acquired_.fetch_add(1, std::memory_order_relaxed);
    last_sequence_.store(slot.sequence, std::memory_order_relaxed);
    return true;
}

std::size_t VirtualDevice::store() {
    std::size_t stored = 0;
    Record record;
    while (ring_.try_pop(record)) {
        const AppendStatus status = journal_.append(record);
        if (record.type != RecordType::Frame) {
            continue;
        }
        if (status == AppendStatus::Ok) {
            frames_journaled_.fetch_add(1, std::memory_order_relaxed);
            ++stored;
        } else {
            // The journal turns the hole into a StorageFull/StorageError gap
            // ahead of the next record it accepts.
            frames_rejected_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Make everything durable before it can be published (durable before
    // transmit). The journal also flushes on its own every N records.
    if (stored > 0) {
        journal_.flush();
    }
    return stored;
}

void VirtualDevice::post_ack(const AckMessage& ack) {
    std::lock_guard<std::mutex> lock(mailbox_mutex_);
    pending_acks_.push_back(ack);
}

void VirtualDevice::post_connection_state(bool connected) {
    std::lock_guard<std::mutex> lock(mailbox_mutex_);
    pending_connection_ = connected ? 1 : 0;
}

std::size_t VirtualDevice::poll_uplink(std::int64_t now_us, ISampleTransport& transport) {
    std::vector<AckMessage> acks;
    int connection = -1;
    {
        std::lock_guard<std::mutex> lock(mailbox_mutex_);
        acks.swap(pending_acks_);
        connection = pending_connection_;
        pending_connection_ = -1;
    }
    if (connection == 0) {
        replay_.on_disconnected();
    } else if (connection == 1) {
        replay_.on_connected(now_us);
    }
    for (const AckMessage& ack : acks) {
        replay_.on_ack(ack, now_us);
    }
    const std::size_t sent = replay_.poll(now_us, transport);
    std::lock_guard<std::mutex> lock(mailbox_mutex_);
    replay_stats_snapshot_ = replay_.stats();
    return sent;
}

VirtualDeviceStats VirtualDevice::stats() const {
    VirtualDeviceStats s;
    s.slots_acquired = slots_acquired_.load(std::memory_order_relaxed);
    s.slots_skipped = slots_skipped_.load(std::memory_order_relaxed);
    s.late_frames = late_frames_.load(std::memory_order_relaxed);
    s.ring_overflows = ring_.overflow_count();
    s.ring_high_water = ring_.high_water_mark();
    s.frames_journaled = frames_journaled_.load(std::memory_order_relaxed);
    s.frames_rejected_by_journal = frames_rejected_.load(std::memory_order_relaxed);
    s.last_sequence = last_sequence_.load(std::memory_order_relaxed);
    s.journal = journal_.stats();
    s.pending = journal_.pending();
    {
        std::lock_guard<std::mutex> lock(mailbox_mutex_);
        s.replay = replay_stats_snapshot_;
    }
    return s;
}

}  // namespace thermolog::sim
