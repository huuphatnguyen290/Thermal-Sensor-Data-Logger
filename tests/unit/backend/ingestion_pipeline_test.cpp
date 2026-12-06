#include <gtest/gtest.h>

#include <mutex>
#include <vector>

#include "support/frames.hpp"
#include "support/temp_dir.hpp"
#include "thermolog/backend/ingestion_pipeline.hpp"
#include "thermolog/backend/log.hpp"

namespace thermolog::backend {
namespace {

using test::make_frame;
using test::TempDir;

constexpr std::uint64_t kBoot = 0xABCD;

class RecordingAcks final : public IAckPublisher {
public:
    bool publish_ack(const std::string& device_id, const AckMessage& ack) override {
        std::lock_guard<std::mutex> lock(mutex);
        acks.emplace_back(device_id, ack);
        return true;
    }
    std::mutex mutex;
    std::vector<std::pair<std::string, AckMessage>> acks;
};

std::vector<std::uint8_t> encode(const std::string& device, std::uint64_t first, std::uint64_t n) {
    std::vector<std::uint8_t> buf(batch_overhead(device.size()) + n * kMaxRecordSize);
    BatchEncoder enc(buf.data(), buf.size(), device, kBoot);
    for (auto s = first; s < first + n; ++s) {
        enc.add(Record::of(make_frame(s)));
    }
    buf.resize(enc.finish());
    return buf;
}

std::int64_t count(const std::string& path, const char* sql) {
    Database db(path, Database::Mode::ReadOnly);
    Statement stmt(db, sql);
    stmt.step();
    return stmt.column_int(0);
}

class PipelineTest : public ::testing::Test {
protected:
    void SetUp() override { set_log_level(LogLevel::Error); }
    IngestionConfig config() {
        IngestionConfig c;
        c.database_path = dir_.path() + "/ingest.db";
        return c;
    }
    TempDir dir_;
    RecordingAcks acks_;
};

TEST_F(PipelineTest, CommitsThenAcknowledgesContiguousBoundary) {
    const auto cfg = config();
    {
        IngestionPipeline pipeline(cfg, acks_);
        pipeline.start();
        ASSERT_TRUE(pipeline.submit("dev-a", encode("dev-a", 0, 50)));
        ASSERT_TRUE(pipeline.submit("dev-a", encode("dev-a", 50, 50)));
        pipeline.stop();
        EXPECT_EQ(pipeline.metrics().frames_inserted.load(), 100U);
        EXPECT_EQ(pipeline.metrics().measurements_inserted.load(), 1600U);
    }
    ASSERT_FALSE(acks_.acks.empty());
    EXPECT_EQ(acks_.acks.back().first, "dev-a");
    EXPECT_EQ(acks_.acks.back().second.boot_id, kBoot);
    EXPECT_EQ(acks_.acks.back().second.next_expected_sequence, 100U);
    EXPECT_EQ(count(cfg.database_path, "SELECT COUNT(*) FROM measurements"), 1600);
}

TEST_F(PipelineTest, DuplicateDeliveryIsAcknowledgedWithoutNewRows) {
    const auto cfg = config();
    IngestionPipeline pipeline(cfg, acks_);
    pipeline.start();
    const auto payload = encode("dev-a", 0, 20);
    ASSERT_TRUE(pipeline.submit("dev-a", payload));
    ASSERT_TRUE(pipeline.submit("dev-a", payload));
    ASSERT_TRUE(pipeline.submit("dev-a", payload));
    pipeline.stop();
    EXPECT_EQ(pipeline.metrics().frames_inserted.load(), 20U);
    EXPECT_EQ(pipeline.metrics().frames_duplicate.load(), 40U);
    EXPECT_EQ(count(cfg.database_path, "SELECT COUNT(*) FROM frames"), 20);
    // Every acknowledgment says the same thing; re-sent frames are re-acked.
    for (const auto& [device, ack] : acks_.acks) {
        EXPECT_EQ(ack.next_expected_sequence, 20U);
    }
}

TEST_F(PipelineTest, RejectsCorruptPayloadsAndForeignTopics) {
    const auto cfg = config();
    IngestionPipeline pipeline(cfg, acks_);
    pipeline.start();
    auto corrupt = encode("dev-a", 0, 5);
    corrupt[30] ^= 0xFF;
    ASSERT_TRUE(pipeline.submit("dev-a", corrupt));
    ASSERT_TRUE(pipeline.submit("dev-b", encode("dev-a", 0, 5)));  // published into another device's topic
    pipeline.stop();
    EXPECT_EQ(pipeline.metrics().decode_errors.load(), 1U);
    EXPECT_EQ(pipeline.metrics().topic_mismatches.load(), 1U);
    EXPECT_EQ(pipeline.metrics().frames_inserted.load(), 0U);
    EXPECT_TRUE(acks_.acks.empty());
}

TEST_F(PipelineTest, FailedTransactionIsNeverAcknowledged) {
    const auto cfg = config();
    IngestionPipeline pipeline(cfg, acks_);
    pipeline.start();
    {
        Database side(cfg.database_path);
        side.exec("CREATE TRIGGER reject_all BEFORE INSERT ON frames "
                  "BEGIN SELECT RAISE(ABORT, 'disk full (injected)'); END");
    }
    ASSERT_TRUE(pipeline.submit("dev-a", encode("dev-a", 0, 10)));
    pipeline.stop();
    EXPECT_EQ(pipeline.metrics().transaction_failures.load(), 1U);
    EXPECT_TRUE(acks_.acks.empty());
    EXPECT_EQ(count(cfg.database_path, "SELECT COUNT(*) FROM frames"), 0);
}

TEST_F(PipelineTest, RefusesInputBeyondQueueCapacity) {
    auto cfg = config();
    cfg.queue_capacity = 2;
    IngestionPipeline pipeline(cfg, acks_);
    // Not started: nothing drains the queue.
    EXPECT_TRUE(pipeline.submit("dev-a", {1}));
    EXPECT_TRUE(pipeline.submit("dev-a", {2}));
    EXPECT_FALSE(pipeline.submit("dev-a", {3}));
    EXPECT_EQ(pipeline.metrics().messages_rejected_full.load(), 1U);
}

}  // namespace
}  // namespace thermolog::backend
