#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "thermolog/protocol/ack.hpp"
#include "thermolog/storage/persistent_journal.hpp"

namespace thermolog {

// Publishing side of the device uplink, independent of the MQTT client.
class ISampleTransport {
public:
    virtual ~ISampleTransport() = default;

    // Hands one encoded batch to the MQTT client for QoS 1 publication on the
    // `samples` topic. Must not block; returns false if the client cannot
    // accept more right now (outbox full, not connected).
    virtual bool publish_samples(const std::uint8_t* payload, std::size_t length) = 0;
};

struct ReplayConfig {
    std::size_t max_records_per_batch = 50;  // 50 frames = 5 s of data, ~6.7 KB.
    std::size_t max_inflight_batches = 4;    // Unacknowledged batches on the wire.
    std::uint32_t max_batches_per_second = 10;
    std::int64_t ack_timeout_us = 5'000'000;
    std::int64_t max_ack_timeout_us = 60'000'000;
};

struct ReplayStats {
    std::uint64_t batches_published = 0;
    std::uint64_t records_published = 0;
    std::uint64_t frames_published = 0;
    std::uint64_t republished_records = 0;  // Records sent again after a rewind.
    std::uint64_t publish_rejections = 0;    // Transport refused a batch.
    std::uint64_t acks_received = 0;
    std::uint64_t acks_advanced = 0;
    std::uint64_t ack_timeouts = 0;
    std::uint64_t rewinds = 0;
    std::int64_t last_ack_latency_us = -1;
    std::int64_t max_ack_latency_us = -1;
    std::uint32_t inflight_batches = 0;
};

// Drains the journal oldest-first.
//
// Ordering policy: batches are always built from the oldest unacknowledged
// durable record. New frames are appended behind any backlog, so they can
// never starve historical replay; the price is that live data is delayed by
// the time it takes to clear the backlog. Replay throughput is bounded by
// max_records_per_batch * max_batches_per_second (500 frames/s by default,
// 50x the acquisition rate), so a one-hour outage (36,000 frames) drains in
// roughly 75 s if the link and backend keep up.
//
// Delivery: at-least-once. If an acknowledgment does not arrive within the
// (backed-off) timeout the cursor rewinds to the oldest unacknowledged record
// and everything after it is sent again; the backend deduplicates by frame
// identity. Not thread-safe: call from the single uplink task.
class ReplayManager {
public:
    ReplayManager(PersistentJournal& journal, std::string device_id, ReplayConfig config = {});

    // Session (re)established: start from the oldest unacknowledged record.
    void on_connected(std::int64_t now_us);
    void on_disconnected();

    // Applies a backend acknowledgment (any order, any number of times).
    void on_ack(const AckMessage& ack, std::int64_t now_us);

    // Publishes as many batches as the window and rate limit allow and
    // handles acknowledgment timeouts. Returns the number of batches sent.
    std::size_t poll(std::int64_t now_us, ISampleTransport& transport);

    const ReplayStats& stats() const { return stats_; }
    bool connected() const { return connected_; }

private:
    struct InflightBatch {
        std::uint64_t boot_id = 0;
        std::uint64_t end_sequence = 0;  // One past the last sequence in the batch.
        std::int64_t published_us = 0;
        std::uint32_t records = 0;
    };

    void rewind();
    bool rate_allows(std::int64_t now_us);

    PersistentJournal& journal_;
    std::string device_id_;
    ReplayConfig config_;

    bool connected_ = false;
    ReplayCursor cursor_;
    std::deque<InflightBatch> inflight_;
    std::int64_t current_timeout_us_;

    // Token bucket for the batch rate limit.
    double tokens_ = 0.0;
    std::int64_t last_refill_us_ = 0;

    // Highest sequence ever published per boot, to count re-sent records.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> published_high_water_;

    std::vector<StoredRecord> scratch_records_;
    std::vector<std::uint8_t> batch_buffer_;
    ReplayStats stats_;
};

}  // namespace thermolog
