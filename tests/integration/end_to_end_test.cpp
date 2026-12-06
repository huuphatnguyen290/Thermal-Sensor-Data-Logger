// End-to-end tests against real processes: Mosquitto, thermolog-ingest and
// thermolog-virtual-device (accelerated simulation). Every test reconciles the
// database against the exact set of expected frame identities rather than
// comparing aggregate counts, so a duplicate could not hide a missing frame.
//
// Run with:  ctest --preset integration

#include <algorithm>
#include <fstream>
#include <memory>
#include <sstream>

#include <sys/stat.h>

#include <gtest/gtest.h>

#include "thermolog/backend/sqlite.hpp"
#include "thermolog/protocol/identity.hpp"

#include "process.hpp"
#include "support/temp_dir.hpp"

namespace thermolog::test {
namespace {

using namespace std::chrono_literals;
using backend::Database;
using backend::Statement;

constexpr const char* kDevice = "it-dev-1";

struct BootSummary {
    std::int64_t frames = 0;
    std::int64_t min_sequence = -1;
    std::int64_t max_sequence = -1;
    std::int64_t measurements = 0;
    std::int64_t next_expected = 0;
    std::int64_t gaps = 0;
    std::int64_t conflicts = 0;
};

std::string boot_text(std::uint64_t boot) {
    char text[kBootIdTextLength + 1];
    format_boot_id(boot, text);
    return text;
}

class EndToEnd : public ::testing::Test {
protected:
    void SetUp() override {
        if (::access(MOSQUITTO_BIN, X_OK) != 0) {
            GTEST_SKIP() << "mosquitto not available at " << MOSQUITTO_BIN;
        }
        port_ = free_tcp_port();
        // Run as root, mosquitto drops to its own user; it must still be able
        // to write its persistence file here or a restart loses the sessions.
        ::chmod(dir_.path().c_str(), 0777);
        db_path_ = dir_.path() + "/it.db";
        std::ofstream(dir_.path() + "/mosquitto.conf")
            << "listener " << port_ << " 127.0.0.1\n"
            << "allow_anonymous true\n"
            << "persistence true\n"
            << "persistence_location " << dir_.path() << "/\n"
            << "autosave_interval 1\n"
            << "max_queued_messages 20000\n";
    }

    void TearDown() override {
        if (HasFailure()) {
            for (const char* log : {"/mosquitto.log", "/ingest.log", "/device.log"}) {
                std::ifstream in(dir_.path() + log);
                std::stringstream text;
                text << in.rdbuf();
                const std::string s = text.str();
                std::cerr << "---- " << log << " (tail)\n"
                          << (s.size() > 4000 ? s.substr(s.size() - 4000) : s) << "\n";
            }
        }
    }

    void start_broker() {
        broker_ = std::make_unique<ChildProcess>(
            std::vector<std::string>{MOSQUITTO_BIN, "-c", dir_.path() + "/mosquitto.conf"},
            dir_.path() + "/mosquitto.log");
        ASSERT_TRUE(wait_until([&] { return tcp_port_open(port_); }, 10s))
            << "broker did not start";
    }

    void start_ingest() {
        ingest_ = std::make_unique<ChildProcess>(
            std::vector<std::string>{THERMOLOG_INGEST_BIN, "--db", db_path_, "--broker",
                                     broker_uri(), "--batch-window-ms", "5"},
            dir_.path() + "/ingest.log");
        // The persistent session must exist before devices publish, or the
        // broker has nobody to queue the first batches for.
        ASSERT_TRUE(wait_until([&] { return log_contains("/ingest.log", "mqtt_connected"); }, 15s));
    }

    std::unique_ptr<ChildProcess> start_device(std::uint64_t boot, double duration_s, double speed,
                                               const std::vector<std::string>& extra = {}) {
        std::vector<std::string> argv{THERMOLOG_DEVICE_BIN,
                                      "--device-id",
                                      kDevice,
                                      "--broker",
                                      broker_uri(),
                                      "--spool",
                                      dir_.path() + "/spool",
                                      "--boot-id",
                                      boot_text(boot),
                                      "--mode",
                                      "accelerated",
                                      "--speed",
                                      std::to_string(speed),
                                      "--duration",
                                      std::to_string(duration_s),
                                      "--drain-timeout",
                                      "90",
                                      "--health-interval",
                                      "0"};
        argv.insert(argv.end(), extra.begin(), extra.end());
        return std::make_unique<ChildProcess>(argv, dir_.path() + "/device.log");
    }

    std::string broker_uri() const { return "tcp://127.0.0.1:" + std::to_string(port_); }

    bool log_contains(const char* log, const char* needle) const {
        std::ifstream in(dir_.path() + log);
        std::stringstream text;
        text << in.rdbuf();
        return text.str().find(needle) != std::string::npos;
    }

    BootSummary summary(std::uint64_t boot) const {
        BootSummary s;
        try {
            Database db(db_path_, Database::Mode::ReadOnly);
            Statement q(db,
                        "SELECT COUNT(*), MIN(f.frame_sequence), MAX(f.frame_sequence), "
                        "b.next_expected_sequence, "
                        "(SELECT COUNT(*) FROM measurements m WHERE m.boot_key = b.boot_key), "
                        "(SELECT COUNT(*) FROM frame_gaps g WHERE g.boot_key = b.boot_key), "
                        "(SELECT COUNT(*) FROM frame_conflicts c WHERE c.boot_key = b.boot_key) "
                        "FROM boots b LEFT JOIN frames f ON f.boot_key = b.boot_key "
                        "WHERE b.device_id = ? AND b.boot_id = ? GROUP BY b.boot_key");
            q.bind(1, std::string_view(kDevice)).bind(2, boot_text(boot));
            if (q.step()) {
                s.frames = q.column_int(0);
                s.min_sequence = q.is_null(1) ? -1 : q.column_int(1);
                s.max_sequence = q.is_null(2) ? -1 : q.column_int(2);
                s.next_expected = q.column_int(3);
                s.measurements = q.column_int(4);
                s.gaps = q.column_int(5);
                s.conflicts = q.column_int(6);
            }
        } catch (const std::exception&) {
            // Database not created yet.
        }
        return s;
    }

    std::string telemetry(const char* column) const {
        try {
            Database db(db_path_, Database::Mode::ReadOnly);
            Statement q(db, std::string("SELECT ") + column +
                                " FROM device_telemetry WHERE device_id = ?");
            q.bind(1, std::string_view(kDevice));
            if (q.step() && !q.is_null(0)) {
                return q.column_text(0);
            }
        } catch (const std::exception&) {
        }
        return {};
    }

    // Exactly frames 0..n-1 of the boot, each once, all 16 channels, no gaps.
    void expect_complete(std::uint64_t boot, std::int64_t n) const {
        const BootSummary s = summary(boot);
        EXPECT_EQ(s.frames, n);
        EXPECT_EQ(s.min_sequence, 0);
        EXPECT_EQ(s.max_sequence, n - 1);
        EXPECT_EQ(s.measurements, n * 16);
        EXPECT_EQ(s.next_expected, n);
        EXPECT_EQ(s.gaps, 0);
        EXPECT_EQ(s.conflicts, 0);
    }

    TempDir dir_;
    int port_ = 0;
    std::string db_path_;
    std::unique_ptr<ChildProcess> broker_;
    std::unique_ptr<ChildProcess> ingest_;
};

TEST_F(EndToEnd, DeliversEveryFrameOnce) {
    start_broker();
    start_ingest();
    auto device = start_device(0x1001, 60.0, 30.0, {"--health-interval", "0.5"});
    EXPECT_EQ(device->wait_for_exit(120s), 0) << "device did not drain its journal";
    ASSERT_TRUE(wait_until([&] { return summary(0x1001).frames == 600; }, 10s));
    expect_complete(0x1001, 600);
    // Telemetry: the last health snapshot, and the clean-shutdown status.
    EXPECT_TRUE(wait_until([&] { return telemetry("connection_state") == "offline"; }, 10s));
    EXPECT_NE(telemetry("health_json").find("\"deviceId\":\"it-dev-1\""), std::string::npos);
}

// The monitoring API, as a separate read-only process, reports the delivered
// boot as complete and contiguous.
TEST_F(EndToEnd, MonitoringApiReportsDeliveredData) {
    start_broker();
    start_ingest();
    auto device = start_device(0x7007, 30.0, 30.0, {"--health-interval", "0.5"});
    ASSERT_EQ(device->wait_for_exit(120s), 0);
    ASSERT_TRUE(wait_until([&] { return summary(0x7007).frames == 300; }, 10s));

    const int api_port = free_tcp_port();
    ChildProcess api({THERMOLOG_API_BIN, "--db", db_path_, "--port", std::to_string(api_port)},
                     dir_.path() + "/api.log");
    ASSERT_TRUE(wait_until([&] { return tcp_port_open(api_port); }, 10s));
    EXPECT_NE(http_get(api_port, "/ready").find("HTTP/1.1 200"), std::string::npos);
    const std::string replay = http_get(api_port, "/api/devices/it-dev-1/replay");
    EXPECT_NE(replay.find("\"framesStored\":300"), std::string::npos) << replay;
    EXPECT_NE(replay.find("\"nextExpectedSequence\":300"), std::string::npos) << replay;
    EXPECT_NE(replay.find("\"contiguous\":true"), std::string::npos) << replay;
    const std::string csv =
        http_get(api_port, "/api/devices/it-dev-1/measurements?format=csv&limit=300");
    // Header line plus 300 frames x 16 channels.
    const std::size_t body = csv.find("\r\n\r\n");
    ASSERT_NE(body, std::string::npos);
    EXPECT_EQ(std::count(csv.begin() + static_cast<std::ptrdiff_t>(body) + 4, csv.end(), '\n'),
              1 + 300 * 16)
        << csv.substr(0, 300);
}

TEST_F(EndToEnd, BrokerRestartLosesNothing) {
    start_broker();
    start_ingest();
    auto device = start_device(0x2002, 120.0, 10.0);  // ~12 s of wall time
    std::this_thread::sleep_for(3s);
    broker_->send(SIGTERM);
    ASSERT_GE(broker_->wait_for_exit(10s), 0);
    std::this_thread::sleep_for(3s);  // Device keeps acquiring and spooling.
    start_broker();
    EXPECT_EQ(device->wait_for_exit(150s), 0);
    ASSERT_TRUE(wait_until([&] { return summary(0x2002).frames == 1200; }, 20s));
    expect_complete(0x2002, 1200);
}

TEST_F(EndToEnd, IngestCrashLosesNothingAndDuplicatesNothing) {
    start_broker();
    start_ingest();
    auto device = start_device(0x3003, 120.0, 10.0);
    std::this_thread::sleep_for(4s);
    ingest_->send(SIGKILL);  // No graceful drain: in-flight batches are lost.
    ASSERT_GE(ingest_->wait_for_exit(10s), 0);
    std::this_thread::sleep_for(2s);
    start_ingest();
    EXPECT_EQ(device->wait_for_exit(150s), 0);
    ASSERT_TRUE(wait_until([&] { return summary(0x3003).frames == 1200; }, 20s));
    expect_complete(0x3003, 1200);
}

TEST_F(EndToEnd, ReplaysBacklogAfterNetworkOutage) {
    std::ofstream(dir_.path() + "/faults.json")
        << R"({"networkOutages": [{"startSeconds": 20, "durationSeconds": 40}]})";
    start_broker();
    start_ingest();
    auto device = start_device(0x4004, 90.0, 10.0, {"--faults", dir_.path() + "/faults.json"});
    EXPECT_EQ(device->wait_for_exit(150s), 0);
    ASSERT_TRUE(wait_until([&] { return summary(0x4004).frames == 900; }, 20s));
    expect_complete(0x4004, 900);
    EXPECT_TRUE(log_contains("/device.log", "network_outage_started"));
}

TEST_F(EndToEnd, DeviceCrashResumesFromJournal) {
    // First boot runs with no broker at all and is killed without warning.
    // Everything it had made durable must arrive once the next boot connects.
    auto first = start_device(0x5005, 600.0, 20.0);
    std::this_thread::sleep_for(4s);
    first->send(SIGKILL);
    ASSERT_GE(first->wait_for_exit(10s), 0);

    start_broker();
    start_ingest();
    auto second = start_device(0x6006, 10.0, 10.0);
    EXPECT_EQ(second->wait_for_exit(120s), 0);
    ASSERT_TRUE(wait_until([&] { return summary(0x6006).frames == 100; }, 10s));
    expect_complete(0x6006, 100);

    const BootSummary s = summary(0x5005);
    EXPECT_GT(s.frames, 100) << "the first boot should have journaled several seconds";
    // Contiguous from 0: whatever was durable was delivered without holes.
    // Frames acquired after the last journal flush may be lost on a crash.
    EXPECT_EQ(s.min_sequence, 0);
    EXPECT_EQ(s.max_sequence, s.frames - 1);
    EXPECT_EQ(s.next_expected, s.frames);
    EXPECT_EQ(s.measurements, s.frames * 16);
}

}  // namespace
}  // namespace thermolog::test
