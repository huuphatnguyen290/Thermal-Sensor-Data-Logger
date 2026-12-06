// Virtual device -> loopback "broker" -> SqliteRepository -> acknowledgment,
// all in one process. Exercises the same shared acquisition, journal and
// replay code as the firmware against the real backend persistence layer.

#include <memory>

#include <gtest/gtest.h>

#include "thermolog/backend/sqlite_repository.hpp"
#include "thermolog/protocol/batch_codec.hpp"
#include "thermolog/sim/simulated_driver.hpp"
#include "thermolog/sim/virtual_device.hpp"

#include "support/temp_dir.hpp"

namespace thermolog::sim {
namespace {

using backend::SqliteRepository;

constexpr std::int64_t kPeriod = 100'000;

// Stands in for broker + ingestion service: stores each batch, then
// acknowledges it unless acknowledgments are being "lost".
class LoopbackTransport final : public ISampleTransport {
public:
    LoopbackTransport(SqliteRepository& repo, VirtualDevice& device)
        : repo_(repo), device_(device) {}

    bool publish_samples(const std::uint8_t* payload, std::size_t length) override {
        if (!online) {
            return false;
        }
        DecodedBatch batch;
        if (decode_batch(payload, length, batch).error != DecodeError::None) {
            ++decode_errors;
            return true;
        }
        const auto result = repo_.store_one(batch, 0);
        duplicates += result.frames_duplicate;
        ++batches;
        if (!drop_acks) {
            device_.post_ack({batch.boot_id, result.next_expected_sequence});
        }
        return true;
    }

    bool online = true;
    bool drop_acks = false;
    std::uint64_t batches = 0;
    std::uint64_t duplicates = 0;
    std::uint64_t decode_errors = 0;

private:
    SqliteRepository& repo_;
    VirtualDevice& device_;
};

std::int64_t count(SqliteRepository& repo, const char* sql) {
    backend::Statement stmt(repo.database(), sql);
    EXPECT_TRUE(stmt.step());
    return stmt.column_int(0);
}

class VirtualDevicePipeline : public ::testing::Test {
protected:
    void SetUp() override {
        scene_.noise_stddev_celsius = 0.05;
        scene_.seed = 11;
        model_ = std::make_unique<ThermalModel>(scene_);
        driver_ = std::make_unique<SimulatedThermocoupleDriver>(*model_);
        repo_ = std::make_unique<SqliteRepository>(db_dir_.path() + "/test.db");
    }

    VirtualDeviceConfig device_config(std::uint64_t boot_id) const {
        VirtualDeviceConfig config;
        config.device_id = "sim-test";
        config.boot_id = boot_id;
        config.accelerated = true;
        config.journal.root = spool_dir_.path();
        config.journal.segment_max_bytes = 16 * 1024;
        config.replay.ack_timeout_us = 2'000'000;
        return config;
    }

    // Runs slots [first, first + n) at 10 Hz of synthetic time; the uplink
    // clock advances with it.
    static void run(VirtualDevice& device, LoopbackTransport& transport, std::uint64_t first,
                    std::uint64_t n) {
        for (std::uint64_t k = first; k < first + n; ++k) {
            const auto now = static_cast<std::int64_t>(k) * kPeriod;
            device.acquire(now);
            device.store();
            device.poll_uplink(now, transport);
        }
    }

    static void drain(VirtualDevice& device, LoopbackTransport& transport, std::int64_t from_us) {
        for (int i = 0; i < 200; ++i) {
            device.poll_uplink(from_us + i * kPeriod, transport);
        }
    }

    test::TempDir db_dir_;
    test::TempDir spool_dir_;
    ThermalModelConfig scene_;
    std::unique_ptr<ThermalModel> model_;
    std::unique_ptr<SimulatedThermocoupleDriver> driver_;
    std::unique_ptr<SqliteRepository> repo_;
    CalibrationTable calibration_;
};

TEST_F(VirtualDevicePipeline, DeliversEveryFrameExactlyOnce) {
    VirtualDevice device(device_config(0x1111), *driver_, calibration_);
    std::string error;
    ASSERT_TRUE(device.open(error)) << error;
    LoopbackTransport transport(*repo_, device);
    device.post_connection_state(true);

    run(device, transport, 0, 600);
    drain(device, transport, 600 * kPeriod);

    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM frames"), 600);
    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM measurements"), 600 * 16);
    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM frames WHERE (flags & 5) != 5"), 0)
        << "every frame must be tagged simulated + accelerated";
    EXPECT_EQ(repo_->next_expected_sequence("sim-test", 0x1111), 600U);
    EXPECT_EQ(transport.decode_errors, 0U);
    EXPECT_FALSE(device.journal().pending().has_pending);
    EXPECT_GT(device.stats().journal.segments_reclaimed, 0U);
}

TEST_F(VirtualDevicePipeline, ReplaysBacklogAfterOutage) {
    VirtualDevice device(device_config(0x2222), *driver_, calibration_);
    std::string error;
    ASSERT_TRUE(device.open(error)) << error;
    LoopbackTransport transport(*repo_, device);
    device.post_connection_state(true);

    run(device, transport, 0, 100);
    device.post_connection_state(false);
    transport.online = false;
    run(device, transport, 100, 1200);  // Two minutes offline.
    EXPECT_GE(device.journal().pending().pending_sequences, 1200U);

    transport.online = true;
    device.post_connection_state(true);
    run(device, transport, 1300, 200);  // Acquisition continues during replay.
    drain(device, transport, 1500 * kPeriod);

    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM frames"), 1500);
    EXPECT_EQ(count(*repo_, "SELECT MIN(frame_sequence) FROM frames"), 0);
    EXPECT_EQ(count(*repo_, "SELECT MAX(frame_sequence) FROM frames"), 1499);
    EXPECT_EQ(repo_->next_expected_sequence("sim-test", 0x2222), 1500U);
    EXPECT_FALSE(device.journal().pending().has_pending);
}

TEST_F(VirtualDevicePipeline, LostAcknowledgmentsCauseDuplicatesButNoExtraRows) {
    VirtualDevice device(device_config(0x3333), *driver_, calibration_);
    std::string error;
    ASSERT_TRUE(device.open(error)) << error;
    LoopbackTransport transport(*repo_, device);
    device.post_connection_state(true);

    transport.drop_acks = true;
    run(device, transport, 0, 100);  // 10 s without acks: timeouts and resends.
    transport.drop_acks = false;
    run(device, transport, 100, 100);
    drain(device, transport, 200 * kPeriod);

    EXPECT_GT(device.stats().replay.rewinds, 0U);
    EXPECT_GT(transport.duplicates, 0U);
    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM frames"), 200);
    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM measurements"), 200 * 16);
    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM frame_conflicts"), 0);
}

TEST_F(VirtualDevicePipeline, UnacknowledgedFramesSurviveDeviceRestart) {
    {
        VirtualDevice device(device_config(0x4444), *driver_, calibration_);
        std::string error;
        ASSERT_TRUE(device.open(error)) << error;
        LoopbackTransport transport(*repo_, device);
        transport.online = false;
        run(device, transport, 0, 300);  // Never connected: all 300 spooled.
    }
    VirtualDevice rebooted(device_config(0x5555), *driver_, calibration_);
    std::string error;
    ASSERT_TRUE(rebooted.open(error)) << error;
    LoopbackTransport transport(*repo_, rebooted);
    rebooted.post_connection_state(true);
    run(rebooted, transport, 0, 50);
    drain(rebooted, transport, 50 * kPeriod);

    EXPECT_EQ(repo_->next_expected_sequence("sim-test", 0x4444), 300U);
    EXPECT_EQ(repo_->next_expected_sequence("sim-test", 0x5555), 50U);
    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM boots"), 2);
    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM frames"), 350);
}

TEST_F(VirtualDevicePipeline, SkippedSlotsArriveAsAcquisitionGaps) {
    VirtualDevice device(device_config(0x6666), *driver_, calibration_);
    std::string error;
    ASSERT_TRUE(device.open(error)) << error;
    LoopbackTransport transport(*repo_, device);
    device.post_connection_state(true);

    run(device, transport, 0, 10);
    // The acquisition task stalls for 0.55 s: slots 10..14 are lost.
    device.acquire(15 * kPeriod + 50'000);
    device.store();
    run(device, transport, 16, 10);
    drain(device, transport, 26 * kPeriod);

    EXPECT_EQ(device.stats().slots_skipped, 5U);
    EXPECT_EQ(count(*repo_, "SELECT COUNT(*) FROM frames"), 21);
    EXPECT_EQ(count(*repo_, "SELECT first_sequence FROM frame_gaps"), 10);
    EXPECT_EQ(count(*repo_, "SELECT count FROM frame_gaps"), 5);
    EXPECT_EQ(count(*repo_, "SELECT reason FROM frame_gaps"),
              static_cast<std::int64_t>(GapReason::AcquisitionMissed));
    // Gaps are committed too, so the cumulative ack covers all 26 sequences.
    EXPECT_EQ(repo_->next_expected_sequence("sim-test", 0x6666), 26U);
}

}  // namespace
}  // namespace thermolog::sim
