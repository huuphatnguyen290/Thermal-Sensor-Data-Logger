#include "thermolog/uplink/replay_manager.hpp"

#include <set>
#include <vector>

#include <gtest/gtest.h>

#include "thermolog/protocol/batch_codec.hpp"

#include "support/frames.hpp"
#include "support/temp_dir.hpp"

namespace thermolog {
namespace {

using test::make_frame;
using test::TempDir;

constexpr std::uint64_t kBoot = 0xC0FFEE;

// Captures published batches; can be told to refuse.
class RecordingTransport final : public ISampleTransport {
public:
    bool publish_samples(const std::uint8_t* payload, std::size_t length) override {
        if (refuse) {
            return false;
        }
        DecodedBatch batch;
        EXPECT_EQ(decode_batch(payload, length, batch).error, DecodeError::None);
        batches.push_back(batch);
        return true;
    }
    bool refuse = false;
    std::vector<DecodedBatch> batches;
};

// Minimal stand-in for the backend: records every sequence it has seen and
// acknowledges the contiguous prefix.
struct FakeBackend {
    std::set<std::uint64_t> seen;
    std::uint64_t duplicates = 0;

    AckMessage receive(const DecodedBatch& batch) {
        for (const auto& r : batch.records) {
            for (auto s = r.first_sequence(); s < r.end_sequence(); ++s) {
                if (!seen.insert(s).second) {
                    ++duplicates;
                }
            }
        }
        std::uint64_t next = 0;
        while (seen.count(next) != 0) {
            ++next;
        }
        return {batch.boot_id, next};
    }
};

class ReplayManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        JournalConfig c;
        c.root = dir_.path();
        c.device_id = "replay-dev";
        c.boot_id = kBoot;
        c.flush_every_records = 1;
        journal_ = std::make_unique<PersistentJournal>(c);
        std::string error;
        ASSERT_TRUE(journal_->open(error)) << error;
    }

    void acquire(std::uint64_t from, std::uint64_t to) {
        for (auto s = from; s < to; ++s) {
            ASSERT_EQ(journal_->append(Record::of(make_frame(s))), AppendStatus::Ok);
        }
    }

    TempDir dir_;
    std::unique_ptr<PersistentJournal> journal_;
    RecordingTransport transport_;
    FakeBackend backend_;
};

TEST_F(ReplayManagerTest, PublishesOldestFirstWithinWindow) {
    acquire(0, 500);
    ReplayConfig cfg;
    cfg.max_records_per_batch = 50;
    cfg.max_inflight_batches = 3;
    cfg.max_batches_per_second = 1000;
    ReplayManager replay(*journal_, "replay-dev", cfg);
    replay.on_connected(0);

    EXPECT_EQ(replay.poll(1'000'000, transport_), 3U);  // window limit
    ASSERT_EQ(transport_.batches.size(), 3U);
    EXPECT_EQ(transport_.batches[0].records.front().frame.sequence, 0U);
    EXPECT_EQ(transport_.batches[2].records.back().frame.sequence, 149U);
    EXPECT_EQ(replay.poll(1'000'001, transport_), 0U);  // still waiting for acks

    replay.on_ack(backend_.receive(transport_.batches[0]), 1'200'000);
    EXPECT_EQ(replay.stats().last_ack_latency_us, 200'000);
    EXPECT_EQ(replay.poll(1'300'000, transport_), 1U);
    EXPECT_EQ(transport_.batches.back().records.front().frame.sequence, 150U);
}

TEST_F(ReplayManagerTest, DrainsBacklogWhileAcquisitionContinues) {
    acquire(0, 3000);  // 5-minute outage worth of frames
    ReplayConfig cfg;
    ReplayManager replay(*journal_, "replay-dev", cfg);
    replay.on_connected(0);

    std::uint64_t next_seq = 3000;
    std::int64_t now = 0;
    std::int64_t cleared_at = -1;
    // Simulate 30 s at 100 ms steps: acquisition keeps appending 1 frame per
    // step while replay publishes and the backend acknowledges immediately.
    for (int step = 0; step < 300; ++step) {
        now += 100'000;
        acquire(next_seq, next_seq + 1);
        ++next_seq;
        const std::size_t before = transport_.batches.size();
        replay.poll(now, transport_);
        for (std::size_t i = before; i < transport_.batches.size(); ++i) {
            replay.on_ack(backend_.receive(transport_.batches[i]), now + 5'000);
        }
        if (cleared_at < 0 && !journal_->pending().has_pending) {
            cleared_at = now;
        }
    }
    // 3000 backlog frames at <= 500 frames/s while 10 frames/s keep arriving:
    // cleared in about 6 s of simulated time.
    ASSERT_GE(cleared_at, 0);
    EXPECT_LT(cleared_at, 8'000'000);
    EXPECT_FALSE(journal_->pending().has_pending);
    // Nothing missing or duplicated.
    EXPECT_EQ(backend_.seen.size(), next_seq);
    EXPECT_EQ(backend_.duplicates, 0U);
}

TEST_F(ReplayManagerTest, RewindsAndRepublishesAfterAckTimeout) {
    acquire(0, 100);
    ReplayConfig cfg;
    cfg.max_records_per_batch = 50;
    cfg.max_inflight_batches = 2;
    cfg.ack_timeout_us = 1'000'000;
    ReplayManager replay(*journal_, "replay-dev", cfg);
    replay.on_connected(0);
    ASSERT_EQ(replay.poll(0, transport_), 1U);  // token bucket starts with one token
    ASSERT_EQ(replay.poll(200'000, transport_), 1U);
    // Acks are lost; after the timeout everything is sent again.
    EXPECT_EQ(replay.poll(1'500'000, transport_), 2U);
    EXPECT_EQ(replay.stats().ack_timeouts, 1U);
    EXPECT_EQ(replay.stats().republished_records, 100U);
    EXPECT_EQ(transport_.batches[2].records.front().frame.sequence, 0U);

    // Timeout backs off: no second rewind 1.1 s later.
    replay.poll(2'600'000, transport_);
    EXPECT_EQ(replay.stats().ack_timeouts, 1U);
}

TEST_F(ReplayManagerTest, DuplicateAndStaleAcksAreHarmless) {
    acquire(0, 60);
    ReplayManager replay(*journal_, "replay-dev");
    replay.on_connected(0);
    replay.poll(0, transport_);
    const AckMessage ack = backend_.receive(transport_.batches.at(0));
    replay.on_ack(ack, 10);
    replay.on_ack(ack, 20);
    replay.on_ack({kBoot, 3}, 30);
    EXPECT_EQ(replay.stats().acks_received, 3U);
    EXPECT_EQ(replay.stats().acks_advanced, 1U);
    EXPECT_EQ(journal_->acknowledged_through(kBoot), 50U);
}

TEST_F(ReplayManagerTest, TransportRefusalKeepsCursor) {
    acquire(0, 10);
    ReplayManager replay(*journal_, "replay-dev");
    replay.on_connected(0);
    transport_.refuse = true;
    EXPECT_EQ(replay.poll(0, transport_), 0U);
    EXPECT_EQ(replay.stats().publish_rejections, 1U);
    transport_.refuse = false;
    EXPECT_EQ(replay.poll(200'000, transport_), 1U);
    EXPECT_EQ(transport_.batches.at(0).records.front().frame.sequence, 0U);
}

TEST_F(ReplayManagerTest, ReconnectRestartsFromAcknowledgedPosition) {
    acquire(0, 120);
    ReplayConfig cfg;
    cfg.max_records_per_batch = 40;
    ReplayManager replay(*journal_, "replay-dev", cfg);
    replay.on_connected(0);
    replay.poll(0, transport_);
    replay.on_ack(backend_.receive(transport_.batches.at(0)), 1);  // 0..39 committed
    replay.poll(500'000, transport_);                              // 40..79 sent, ack lost
    replay.on_disconnected();
    EXPECT_EQ(replay.poll(600'000, transport_), 0U);  // nothing while disconnected

    replay.on_connected(5'000'000);
    replay.poll(5'000'000, transport_);
    EXPECT_EQ(transport_.batches.back().records.front().frame.sequence, 40U);
}

}  // namespace
}  // namespace thermolog
