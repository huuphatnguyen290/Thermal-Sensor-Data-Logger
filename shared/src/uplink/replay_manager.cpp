#include "thermolog/uplink/replay_manager.hpp"

#include <algorithm>

#include "thermolog/protocol/batch_codec.hpp"

namespace thermolog {

ReplayManager::ReplayManager(PersistentJournal& journal, std::string device_id,
                             ReplayConfig config)
    : journal_(journal),
      device_id_(std::move(device_id)),
      config_(config),
      current_timeout_us_(config.ack_timeout_us) {
    config_.max_records_per_batch =
        std::clamp<std::size_t>(config_.max_records_per_batch, 1, kMaxBatchRecords);
    config_.max_inflight_batches = std::max<std::size_t>(config_.max_inflight_batches, 1);
    config_.max_batches_per_second = std::max<std::uint32_t>(config_.max_batches_per_second, 1);
    scratch_records_.reserve(config_.max_records_per_batch);
    batch_buffer_.resize(batch_overhead(device_id_.size()) +
                         config_.max_records_per_batch * kMaxRecordSize);
}

void ReplayManager::on_connected(std::int64_t now_us) {
    connected_ = true;
    rewind();
    tokens_ = 1.0;
    last_refill_us_ = now_us;
    current_timeout_us_ = config_.ack_timeout_us;
}

void ReplayManager::on_disconnected() {
    connected_ = false;
    // Anything in flight may or may not have reached the backend; the next
    // session restarts from the journal's acknowledged position.
    inflight_.clear();
    stats_.inflight_batches = 0;
}

void ReplayManager::rewind() {
    cursor_ = ReplayCursor{};
    inflight_.clear();
    stats_.inflight_batches = 0;
}

void ReplayManager::on_ack(const AckMessage& ack, std::int64_t now_us) {
    ++stats_.acks_received;
    if (journal_.acknowledge(ack.boot_id, ack.next_expected_sequence)) {
        ++stats_.acks_advanced;
    }
    bool completed_any = false;
    while (!inflight_.empty()) {
        const InflightBatch& front = inflight_.front();
        const bool done = front.boot_id == ack.boot_id
                              ? front.end_sequence <= ack.next_expected_sequence
                              : journal_.acknowledged_through(front.boot_id) >= front.end_sequence;
        if (!done) {
            break;
        }
        const std::int64_t latency = now_us - front.published_us;
        stats_.last_ack_latency_us = latency;
        stats_.max_ack_latency_us = std::max(stats_.max_ack_latency_us, latency);
        inflight_.pop_front();
        completed_any = true;
    }
    if (completed_any) {
        current_timeout_us_ = config_.ack_timeout_us;
    }
    stats_.inflight_batches = static_cast<std::uint32_t>(inflight_.size());
}

bool ReplayManager::rate_allows(std::int64_t now_us) {
    const double per_us = static_cast<double>(config_.max_batches_per_second) / 1e6;
    tokens_ = std::min(static_cast<double>(config_.max_batches_per_second),
                       tokens_ + static_cast<double>(now_us - last_refill_us_) * per_us);
    last_refill_us_ = now_us;
    return tokens_ >= 1.0;
}

std::size_t ReplayManager::poll(std::int64_t now_us, ISampleTransport& transport) {
    if (!connected_) {
        return 0;
    }
    if (!inflight_.empty() && now_us - inflight_.front().published_us > current_timeout_us_) {
        // Lost publication or lost acknowledgment (or the backend is down):
        // send everything unacknowledged again, backing off the timeout so a
        // stalled backend is not flooded.
        ++stats_.ack_timeouts;
        ++stats_.rewinds;
        rewind();
        current_timeout_us_ = std::min(current_timeout_us_ * 2, config_.max_ack_timeout_us);
    }

    std::size_t sent = 0;
    while (inflight_.size() < config_.max_inflight_batches && rate_allows(now_us)) {
        ReplayCursor next = cursor_;
        scratch_records_.clear();
        if (journal_.read_unacknowledged(next, config_.max_records_per_batch, scratch_records_) ==
            0) {
            cursor_ = next;
            break;
        }
        const std::uint64_t boot = scratch_records_.front().boot_id;
        BatchEncoder encoder(batch_buffer_.data(), batch_buffer_.size(), device_id_, boot);
        std::uint64_t end_sequence = 0;
        std::uint32_t frames = 0;
        for (const auto& r : scratch_records_) {
            encoder.add_encoded(r.raw, r.raw_length);
            end_sequence = std::max(end_sequence, r.record.end_sequence());
            frames += r.record.type == RecordType::Frame ? 1U : 0U;
        }
        const std::size_t length = encoder.finish();
        if (length == 0 || !transport.publish_samples(batch_buffer_.data(), length)) {
            // Leave the cursor where it was; retry on the next poll.
            ++stats_.publish_rejections;
            break;
        }
        cursor_ = next;
        tokens_ -= 1.0;
        inflight_.push_back(
            {boot, end_sequence, now_us, static_cast<std::uint32_t>(scratch_records_.size())});

        // Count records published before (duplicates caused by rewinds).
        auto hw = std::find_if(published_high_water_.begin(), published_high_water_.end(),
                               [&](const auto& p) { return p.first == boot; });
        if (hw == published_high_water_.end()) {
            published_high_water_.emplace_back(boot, 0);
            hw = std::prev(published_high_water_.end());
            if (published_high_water_.size() > kMaxCheckpointBoots) {
                published_high_water_.erase(published_high_water_.begin());
                hw = std::prev(published_high_water_.end());
            }
        }
        for (const auto& r : scratch_records_) {
            if (r.record.end_sequence() <= hw->second) {
                ++stats_.republished_records;
            }
        }
        hw->second = std::max(hw->second, end_sequence);

        ++stats_.batches_published;
        stats_.records_published += scratch_records_.size();
        stats_.frames_published += frames;
        ++sent;
    }
    stats_.inflight_batches = static_cast<std::uint32_t>(inflight_.size());
    return sent;
}

}  // namespace thermolog
