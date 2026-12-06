#include "thermolog/backend/fault_engine.hpp"

#include <memory>

#include <gtest/gtest.h>

#include "thermolog/backend/sqlite_repository.hpp"

#include "support/temp_dir.hpp"

namespace thermolog::backend {
namespace {

constexpr const char* kDevice = "dev-fault";
constexpr std::uint64_t kBoot = 0xABCDEF0012345678ULL;
constexpr std::int64_t kUtcBase = 1'800'000'000'000'000LL;

// Uniform 25 C scene; channel 5 drifts +3 C on [drift_from, drift_to).
AcquisitionFrame scene_frame(std::uint64_t seq, std::uint64_t drift_from, std::uint64_t drift_to) {
    AcquisitionFrame f;
    f.sequence = seq;
    f.scheduled_monotonic_us = static_cast<std::int64_t>(seq) * 100'000;
    f.acquired_monotonic_us = f.scheduled_monotonic_us;
    f.utc_timestamp_us = kUtcBase + f.acquired_monotonic_us;
    f.clock_status = ClockSyncStatus::SntpSynchronized;
    f.temperatures_mc.fill(25'000);
    f.status.fill(SensorStatus::Valid);
    if (seq >= drift_from && seq < drift_to) {
        f.temperatures_mc[5] += 3'000;
    }
    return f;
}

DecodedBatch batch(std::uint64_t first, std::uint64_t count, std::uint64_t drift_from = 100,
                   std::uint64_t drift_to = 400) {
    DecodedBatch b;
    b.device_id = kDevice;
    b.boot_id = kBoot;
    for (std::uint64_t s = first; s < first + count; ++s) {
        b.records.push_back(Record::of(scene_frame(s, drift_from, drift_to)));
    }
    return b;
}

class FaultEngineTest : public ::testing::Test {
protected:
    void SetUp() override { repo_ = std::make_unique<SqliteRepository>(dir_.path() + "/f.db"); }

    std::int64_t scalar(const char* sql) {
        Statement stmt(repo_->database(), sql);
        EXPECT_TRUE(stmt.step());
        return stmt.column_int(0);
    }

    // "Now" shortly after the frames were acquired: they are live data.
    static constexpr std::int64_t kLiveNow = kUtcBase + 60'000'000;

    test::TempDir dir_;
    std::unique_ptr<SqliteRepository> repo_;
};

TEST_F(FaultEngineTest, DetectsAndResolvesIncidentOnce) {
    repo_->store_one(batch(0, 600), 0);
    FaultEngine engine(repo_->database(), {});
    const auto events = engine.process_boot(kDevice, kBoot, kLiveNow);

    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].transition, Transition::FaultDetected);
    EXPECT_EQ(events[0].channel, 5);
    EXPECT_EQ(events[0].incident.onset_sequence, 100U);
    EXPECT_EQ(events[0].incident.detected_sequence, 109U);
    EXPECT_FALSE(events[0].historical);
    EXPECT_EQ(events[1].transition, Transition::FaultResolved);
    EXPECT_EQ(events[1].incident.resolved_sequence, 419U);  // 20 frames in the band

    EXPECT_EQ(scalar("SELECT COUNT(*) FROM sensor_faults"), 1);
    EXPECT_EQ(scalar("SELECT COUNT(*) FROM sensor_faults WHERE status = 'resolved' AND "
                     "channel_id = 5 AND supporting_frames = 300 AND duration_us = 31900000"),
              1);
    EXPECT_EQ(scalar("SELECT next_sequence FROM fault_detector_state"), 600);
    EXPECT_EQ(engine.stats().frames_evaluated, 600U);

    // Nothing new: a second pass evaluates nothing and emits nothing.
    EXPECT_TRUE(engine.process_boot(kDevice, kBoot, kLiveNow).empty());
    EXPECT_EQ(engine.stats().frames_evaluated, 600U);
}

TEST_F(FaultEngineTest, DuplicateDeliveryDoesNotReevaluate) {
    repo_->store_one(batch(0, 300), 0);
    FaultEngine engine(repo_->database(), {});
    EXPECT_EQ(engine.process_boot(kDevice, kBoot, kLiveNow).size(), 1U);
    repo_->store_one(batch(0, 300), 0);  // Replayed after a lost ack.
    EXPECT_TRUE(engine.process_boot(kDevice, kBoot, kLiveNow).empty());
    EXPECT_EQ(scalar("SELECT COUNT(*) FROM sensor_faults"), 1);
}

TEST_F(FaultEngineTest, OutOfOrderArrivalIsEvaluatedInAcquisitionOrder) {
    FaultEngine engine(repo_->database(), {});
    repo_->store_one(batch(300, 300), 0);  // Later frames arrive first.
    EXPECT_TRUE(engine.process_boot(kDevice, kBoot, kLiveNow).empty())
        << "nothing is contiguous yet, so nothing may be evaluated";
    EXPECT_EQ(engine.stats().frames_evaluated, 0U);

    repo_->store_one(batch(0, 300), 0);
    const auto events = engine.process_boot(kDevice, kBoot, kLiveNow);
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].incident.onset_sequence, 100U);
    EXPECT_EQ(events[1].incident.resolved_sequence, 419U);
}

TEST_F(FaultEngineTest, StateSurvivesEngineRestartMidIncident) {
    repo_->store_one(batch(0, 105), 0);  // Suspect but not yet confirmed.
    {
        FaultEngine engine(repo_->database(), {});
        EXPECT_TRUE(engine.process_boot(kDevice, kBoot, kLiveNow).empty());
    }
    repo_->store_one(batch(105, 495), 0);
    FaultEngine restarted(repo_->database(), {});
    const auto events = restarted.process_pending(kLiveNow);
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].incident.onset_sequence, 100U);
    EXPECT_EQ(events[0].incident.detected_sequence, 109U);
}

TEST_F(FaultEngineTest, ChunkingDoesNotChangeTheOutcome) {
    repo_->store_one(batch(0, 600), 0);
    FaultEngineConfig config;
    config.frames_per_transaction = 7;
    FaultEngine engine(repo_->database(), config);
    const auto events = engine.process_boot(kDevice, kBoot, kLiveNow);
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].incident.detected_sequence, 109U);
    EXPECT_EQ(events[1].incident.resolved_sequence, 419U);
}

TEST_F(FaultEngineTest, CommittedGapsAreSkipped) {
    DecodedBatch b = batch(0, 50);
    b.records.push_back(Record::of(GapRecord{50, 100, GapReason::AcquisitionMissed}));
    for (std::uint64_t s = 150; s < 200; ++s) {
        b.records.push_back(Record::of(scene_frame(s, 0, 1000)));
    }
    repo_->store_one(b, 0);
    FaultEngine engine(repo_->database(), {});
    engine.process_boot(kDevice, kBoot, kLiveNow);
    EXPECT_EQ(engine.stats().frames_evaluated, 100U);
    EXPECT_EQ(scalar("SELECT next_sequence FROM fault_detector_state"), 200);
}

TEST_F(FaultEngineTest, BacklogReplayIsMarkedHistorical) {
    repo_->store_one(batch(0, 300), 0);
    FaultEngine engine(repo_->database(), {});
    const std::int64_t much_later = kUtcBase + 3'600'000'000LL;
    const auto events = engine.process_boot(kDevice, kBoot, much_later);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(events[0].historical);
    EXPECT_EQ(scalar("SELECT historical FROM sensor_faults"), 1);
}

TEST(FaultEngineCodec, SnapshotRoundTrips) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    DetectionResult r;
    for (std::uint64_t s = 0; s < 15; ++s) {
        ASSERT_TRUE(detector.process(scene_frame(s, 3, 1000), r));
    }
    const auto snapshot = detector.snapshot();
    NeighborDriftDetector::Snapshot decoded;
    ASSERT_TRUE(decode_detector_snapshot(encode_detector_snapshot(snapshot), decoded));
    EXPECT_EQ(decoded.next_sequence, 15U);
    EXPECT_EQ(decoded.channels[5].state, FaultState::Fault);
    EXPECT_EQ(decoded.channels[5].incident.onset_sequence, 3U);
    EXPECT_DOUBLE_EQ(decoded.channels[5].incident.max_deviation_celsius,
                     snapshot.channels[5].incident.max_deviation_celsius);
    EXPECT_FALSE(decode_detector_snapshot("tlfd1 5 garbage", decoded));
    EXPECT_FALSE(decode_detector_snapshot("", decoded));
}

TEST(FaultEngineCodec, EventJson) {
    FaultEvent e;
    e.fault_id = make_fault_id("dev", 1, 5, 100);
    e.device_id = "dev";
    e.boot_id = 1;
    e.channel = 5;
    e.transition = Transition::FaultDetected;
    e.incident.deviation_at_detection_celsius = 3.0;
    const std::string json = fault_event_json(e);
    EXPECT_EQ(e.fault_id, "dev:0000000000000001:5:100");
    EXPECT_NE(json.find("\"event\":\"fault_detected\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"faultType\":\"sensor_drift\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"deviationCelsius\":3"), std::string::npos) << json;
    JsonParseError err;
    parse_json(json, err);
    EXPECT_FALSE(err.failed) << json;
}

}  // namespace
}  // namespace thermolog::backend
