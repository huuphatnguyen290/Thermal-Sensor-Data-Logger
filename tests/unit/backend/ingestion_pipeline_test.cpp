#include "thermolog/backend/ingestion_pipeline.hpp"

#include <mutex>
#include <vector>

#include <gtest/gtest.h>

#include "thermolog/backend/log.hpp"

#include "support/frames.hpp"
#include "support/temp_dir.hpp"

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
    ASSERT_TRUE(
        pipeline.submit("dev-b", encode("dev-a", 0, 5)));  // published into another device's topic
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
        side.exec(
            "CREATE TRIGGER reject_all BEFORE INSERT ON frames "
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

class RecordingFaults final : public IFaultPublisher {
public:
    void publish_fault(const FaultEvent& event) override { events.push_back(event); }
    std::vector<FaultEvent> events;  // Called on the writer thread only.
};

TEST_F(PipelineTest, EvaluatesDriftAfterCommitAndPublishesTransitions) {
    std::vector<std::uint8_t> buf(batch_overhead(5) + 100 * kMaxRecordSize);
    BatchEncoder enc(buf.data(), buf.size(), "dev-f", kBoot);
    for (std::uint64_t s = 0; s < 100; ++s) {
        AcquisitionFrame f = make_frame(s);
        f.temperatures_mc[5] += 3'000;
        ASSERT_TRUE(enc.add(Record::of(f)));
    }
    buf.resize(enc.finish());

    const auto cfg = config();
    RecordingFaults faults;
    {
        IngestionPipeline pipeline(cfg, acks_);
        pipeline.set_fault_publisher(&faults);
        pipeline.start();
        ASSERT_TRUE(pipeline.submit("dev-f", buf));
        ASSERT_TRUE(pipeline.submit("dev-f", buf));  // Duplicate delivery.
        pipeline.stop();
        EXPECT_EQ(pipeline.metrics().frames_evaluated.load(), 100U);
        EXPECT_EQ(pipeline.metrics().faults_detected.load(), 1U);
    }
    ASSERT_EQ(faults.events.size(), 1U);
    EXPECT_EQ(faults.events[0].channel, 5);
    EXPECT_EQ(faults.events[0].transition, Transition::FaultDetected);
    EXPECT_EQ(count(cfg.database_path, "SELECT COUNT(*) FROM sensor_faults"), 1);

    // A restarted service has nothing left to evaluate.
    RecordingFaults after_restart;
    IngestionPipeline restarted(cfg, acks_);
    restarted.set_fault_publisher(&after_restart);
    restarted.start();
    restarted.stop();
    EXPECT_TRUE(after_restart.events.empty());
}

std::vector<std::uint8_t> bytes(const std::string& text) {
    return {text.begin(), text.end()};
}

std::string text_of(const std::string& path, const char* sql) {
    Database db(path, Database::Mode::ReadOnly);
    Statement stmt(db, sql);
    return stmt.step() && !stmt.is_null(0) ? stmt.column_text(0) : std::string("<null>");
}

TEST_F(PipelineTest, StoresLatestHealthAndStatusWithoutAcknowledging) {
    const auto cfg = config();
    IngestionPipeline pipeline(cfg, acks_);
    pipeline.start();
    ASSERT_TRUE(pipeline.submit("dev-a", TopicKind::Status, bytes(R"({"state":"online"})")));
    ASSERT_TRUE(pipeline.submit("dev-a", TopicKind::Health, bytes(R"({"uptime":1})")));
    ASSERT_TRUE(pipeline.submit("dev-a", TopicKind::Health, bytes(R"({"uptime":2})")));
    ASSERT_TRUE(pipeline.submit("dev-a", TopicKind::Status,
                                bytes(R"({"state":"offline","reason":"connection_lost"})")));
    pipeline.stop();
    EXPECT_EQ(pipeline.metrics().telemetry_stored.load(), 4U);
    EXPECT_TRUE(acks_.acks.empty());
    EXPECT_EQ(text_of(cfg.database_path, "SELECT health_json FROM device_telemetry"),
              R"({"uptime":2})");
    EXPECT_EQ(text_of(cfg.database_path, "SELECT connection_state FROM device_telemetry"),
              "offline");
    // Health counts as the device being seen; it registers the device.
    EXPECT_EQ(count(cfg.database_path, "SELECT COUNT(*) FROM devices WHERE last_seen_at_us > 0"),
              1);
}

TEST_F(PipelineTest, RejectsMalformedTelemetry) {
    const auto cfg = config();
    IngestionPipeline pipeline(cfg, acks_);
    pipeline.start();
    ASSERT_TRUE(pipeline.submit("dev-a", TopicKind::Health, bytes("not json")));
    ASSERT_TRUE(pipeline.submit("dev-a", TopicKind::Health, bytes("[1,2]")));
    ASSERT_TRUE(pipeline.submit("dev-a", TopicKind::Status, bytes(R"({"state":"sleeping"})")));
    ASSERT_TRUE(pipeline.submit(
        "dev-a", TopicKind::Health,
        bytes("{\"pad\":\"" + std::string(IngestionPipeline::kMaxTelemetryBytes, 'x') + "\"}")));
    pipeline.stop();
    EXPECT_EQ(pipeline.metrics().telemetry_rejected.load(), 4U);
    EXPECT_EQ(pipeline.metrics().telemetry_stored.load(), 0U);
    EXPECT_EQ(count(cfg.database_path, "SELECT COUNT(*) FROM device_telemetry"), 0);
}

TEST_F(PipelineTest, TelemetryAndSamplesInOneCycleAreBothStored) {
    const auto cfg = config();
    IngestionPipeline pipeline(cfg, acks_);
    pipeline.start();
    ASSERT_TRUE(pipeline.submit("dev-a", TopicKind::Health, bytes(R"({"uptime":5})")));
    ASSERT_TRUE(pipeline.submit("dev-a", encode("dev-a", 0, 10)));
    pipeline.stop();
    EXPECT_EQ(count(cfg.database_path, "SELECT COUNT(*) FROM frames"), 10);
    EXPECT_EQ(count(cfg.database_path, "SELECT COUNT(*) FROM device_telemetry"), 1);
    ASSERT_FALSE(acks_.acks.empty());
    EXPECT_EQ(acks_.acks.back().second.next_expected_sequence, 10U);
}

}  // namespace
}  // namespace thermolog::backend
