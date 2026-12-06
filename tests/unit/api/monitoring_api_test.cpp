#include "thermolog/backend/api/monitoring_api.hpp"

#include <filesystem>
#include <fstream>
#include <set>

#include <gtest/gtest.h>

#include "thermolog/backend/log.hpp"
#include "thermolog/backend/sqlite_repository.hpp"
#include "thermolog/util/json.hpp"

#include "support/frames.hpp"
#include "support/temp_dir.hpp"

namespace thermolog::backend::api {
namespace {

using test::make_frame;
using test::TempDir;

constexpr std::int64_t kT0 = 1796552130LL * 1'000'000;  // 2026-12-06T10:15:30Z
constexpr std::int64_t kPeriod = 100'000;               // 10 Hz
constexpr const char* kDevice = "dev-a";
constexpr std::uint64_t kBoot = 0x1;
// Well in the past whatever the clock says, so the report is stale.
constexpr std::int64_t kHealthAt = 1'000'000'000'000'000;  // 2001-09-09

AcquisitionFrame frame_at(std::uint64_t seq) {
    AcquisitionFrame f = make_frame(seq);
    f.utc_timestamp_us = kT0 + static_cast<std::int64_t>(seq) * kPeriod;
    f.timestamp_uncertainty_us = 2000;
    if (seq % 10 == 0) {
        f.status[5] = SensorStatus::OpenCircuit;
        f.temperatures_mc[5] = kNoTemperature;
    }
    return f;
}

struct Reply {
    HttpResponse response;
    JsonValue json;
};

class MonitoringApiTest : public ::testing::Test {
protected:
    void SetUp() override {
        set_log_level(LogLevel::Error);
        db_path_ = dir_.path() + "/api.db";
        SqliteRepository repo(db_path_);
        // Frames 0..99, a reported gap 100..104, then 110..119 out of order
        // (105..109 still awaited).
        DecodedBatch batch{kDevice, kBoot, {}};
        for (std::uint64_t s = 0; s < 100; ++s) {
            batch.records.push_back(Record::of(frame_at(s)));
        }
        batch.records.push_back(Record::of(GapRecord{100, 5, GapReason::QueueOverflow}));
        for (std::uint64_t s = 110; s < 120; ++s) {
            batch.records.push_back(Record::of(frame_at(s)));
        }
        repo.store({&batch}, kT0);
        repo.store_telemetry({
            {TelemetryRecord::Kind::Status, kDevice, R"({"state":"online"})", "online", kT0},
            {TelemetryRecord::Kind::Health, kDevice,
             R"({"storage":{"pendingSequences":12,"usedBytes":4096},"uplink":{"connected":true}})",
             "", kHealthAt},
        });
        repo.database().exec(
            "INSERT INTO sensor_faults (fault_id, device_id, boot_key, channel_id, fault_type, "
            "status, onset_sequence, onset_at_us, detected_sequence, detected_at_us, "
            "temperature_celsius, reference_celsius, deviation_celsius, max_deviation_celsius, "
            "supporting_frames, historical, processed_at_us) VALUES "
            "('f-active', 'dev-a', 1, 3, 'drift', 'active', 40, 1, 45, " +
            std::to_string(kT0 + 4'500'000) +
            ", 25.0, 21.0, 4.0, 4.5, 6, 0, 1), "
            "('f-resolved', 'dev-a', 1, 7, 'offset', 'resolved', 10, 1, 12, " +
            std::to_string(kT0 + 1'200'000) + ", 24.0, 21.0, 3.0, 3.2, 3, 1, 1)");
        repo.database().exec(
            "UPDATE sensor_faults SET resolved_sequence = 30, resolved_at_us = 99, "
            "duration_us = 98 WHERE fault_id = 'f-resolved'");
        MonitoringApiConfig config;
        config.database_path = db_path_;
        config.benchmarks_dir = dir_.path() + "/bench";
        api_ = std::make_unique<MonitoringApi>(config);
    }

    Reply get(const std::string& target) {
        HttpRequest request;
        const std::string raw = "GET " + target + " HTTP/1.1\r\n\r\n";
        EXPECT_EQ(parse_request(raw, 8192, request), ParseResult::Ok) << target;
        Reply reply{api_->handle(request), {}};
        if (reply.response.content_type == "application/json") {
            JsonParseError error;
            reply.json = parse_json(reply.response.body, error);
            EXPECT_FALSE(error.failed) << reply.response.body;
        }
        return reply;
    }

    TempDir dir_;
    std::string db_path_;
    std::unique_ptr<MonitoringApi> api_;
};

std::int64_t num(const JsonValue& v, const char* key) {
    return v.get_int(key, -999);
}

TEST_F(MonitoringApiTest, LivenessAndReadiness) {
    EXPECT_EQ(get("/health").response.status, 200);
    const Reply ready = get("/ready");
    EXPECT_EQ(ready.response.status, 200);
    EXPECT_EQ(num(ready.json, "schemaVersion"), kSchemaVersion);

    MonitoringApiConfig missing;
    missing.database_path = dir_.path() + "/nope.db";
    MonitoringApi api(missing);
    HttpRequest request;
    parse_request("GET /ready HTTP/1.1\r\n\r\n", 8192, request);
    EXPECT_EQ(api.handle(request).status, 503);
    parse_request("GET /health HTTP/1.1\r\n\r\n", 8192, request);
    EXPECT_EQ(api.handle(request).status, 200) << "liveness must not depend on the database";
}

TEST_F(MonitoringApiTest, RejectsUnknownRoutesParametersAndBadIds) {
    EXPECT_EQ(get("/api/nothing").response.status, 404);
    EXPECT_EQ(get("/api/devices/dev-a/nothing").response.status, 404);
    EXPECT_EQ(get("/api/devices/unknown-dev").response.status, 404);
    EXPECT_EQ(get("/api/devices/bad%20id").response.status, 400);
    const Reply unknown = get("/api/devices?limt=5");
    EXPECT_EQ(unknown.response.status, 400);
    EXPECT_NE(unknown.response.body.find("limt"), std::string::npos);
    EXPECT_EQ(get("/api/devices?limit=1&limit=2").response.status, 400);
    EXPECT_EQ(get("/api/devices?limit=0").response.status, 400);
    EXPECT_EQ(get("/api/devices?limit=1001").response.status, 400) << "no silent clamping";
}

TEST_F(MonitoringApiTest, ListsAndDescribesDevices) {
    const Reply list = get("/api/devices");
    ASSERT_EQ(list.response.status, 200);
    EXPECT_EQ(num(list.json, "total"), 1);
    const JsonValue& dev = list.json.find("devices")->as_array().at(0);
    EXPECT_EQ(dev.get_string("deviceId", ""), "dev-a");
    EXPECT_EQ(dev.get_string("connectionState", ""), "online");
    EXPECT_EQ(num(dev, "activeFaults"), 1);

    const Reply detail = get("/api/devices/dev-a");
    ASSERT_EQ(detail.response.status, 200);
    const JsonValue& boot = detail.json.find("boots")->as_array().at(0);
    EXPECT_EQ(boot.get_string("bootId", ""), "0000000000000001");
    EXPECT_EQ(num(boot, "frames"), 110);
    EXPECT_EQ(num(boot, "nextExpectedSequence"), 105);
    EXPECT_EQ(num(boot, "firstUtcUs"), kT0);
    const JsonValue& totals = *detail.json.find("totals");
    EXPECT_EQ(num(totals, "frames"), 110);
    EXPECT_EQ(num(totals, "framesReportedLost"), 5);
    EXPECT_EQ(num(totals, "faults"), 2);
}

TEST_F(MonitoringApiTest, SensorsShowLatestReadingAndActiveFault) {
    const Reply r = get("/api/devices/dev-a/sensors");
    ASSERT_EQ(r.response.status, 200);
    EXPECT_EQ(num(*r.json.find("latestFrame"), "sequence"), 119);
    const auto& sensors = r.json.find("sensors")->as_array();
    ASSERT_EQ(sensors.size(), 16U);
    // make_frame: 20 C + 0.1 C per channel + 1 mC per sequence.
    EXPECT_DOUBLE_EQ(sensors[2].find("latest")->get_number("temperatureCelsius", 0), 20.319);
    EXPECT_TRUE(sensors[2].find("activeFault")->is_null());
    EXPECT_EQ(sensors[3].find("activeFault")->get_string("faultId", ""), "f-active");
    EXPECT_TRUE(sensors[7].find("activeFault")->is_null()) << "resolved faults are not active";
}

TEST_F(MonitoringApiTest, PagesThroughEveryFrameExactlyOnce) {
    std::set<std::int64_t> seen;
    std::string target = "/api/devices/dev-a/measurements?limit=40&channels=0";
    int pages = 0;
    while (true) {
        const Reply r = get(target);
        ASSERT_EQ(r.response.status, 200) << r.response.body;
        ++pages;
        for (const JsonValue& f : r.json.find("frames")->as_array()) {
            EXPECT_TRUE(seen.insert(num(f, "sequence")).second) << "duplicate frame";
            EXPECT_EQ(f.find("readings")->as_array().size(), 1U);
        }
        const JsonValue* next = r.json.find("nextCursor");
        if (next->is_null()) {
            break;
        }
        target = "/api/devices/dev-a/measurements?limit=40&channels=0&cursor=" + next->as_string();
    }
    EXPECT_EQ(pages, 3);
    EXPECT_EQ(seen.size(), 110U);
    EXPECT_EQ(get("/api/devices/dev-a/measurements?cursor=garbage").response.status, 400);
}

TEST_F(MonitoringApiTest, FiltersByTimeAndChannelAndKeepsInvalidReadings) {
    const Reply r = get(
        "/api/devices/dev-a/measurements?from=2026-12-06T10:15:31Z&to=2026-12-06T10:15:32Z"
        "&channels=0,5");
    ASSERT_EQ(r.response.status, 200) << r.response.body;
    const auto& frames = r.json.find("frames")->as_array();
    ASSERT_EQ(frames.size(), 10U);  // Sequences 10..19; `to` is exclusive.
    EXPECT_EQ(num(frames.front(), "sequence"), 10);
    const auto& readings = frames.front().find("readings")->as_array();
    ASSERT_EQ(readings.size(), 2U);
    EXPECT_TRUE(readings[1].find("temperatureCelsius")->is_null());
    EXPECT_EQ(readings[1].get_string("status", ""), "open_circuit");
    EXPECT_EQ(get("/api/devices/dev-a/measurements?from=2026-12-06T10:15:32Z"
                  "&to=2026-12-06T10:15:31Z")
                  .response.status,
              400);
    EXPECT_EQ(get("/api/devices/dev-a/measurements?from=yesterday").response.status, 400);
    EXPECT_EQ(get("/api/devices/dev-a/measurements?channels=16").response.status, 400);
}

TEST_F(MonitoringApiTest, ExportsMeasurementsAsCsv) {
    const Reply r = get("/api/devices/dev-a/measurements?format=csv&limit=5&channels=0-1");
    ASSERT_EQ(r.response.status, 200);
    EXPECT_EQ(r.response.content_type, "text/csv; charset=utf-8");
    const std::string& body = r.response.body;
    EXPECT_EQ(body.rfind("boot_id,sequence,utc_timestamp_us,utc_time,channel,temperature_c,status\n",
                         0),
              0U);
    EXPECT_EQ(std::count(body.begin(), body.end(), '\n'), 1 + 5 * 2);
    EXPECT_NE(body.find("0000000000000001,0," + std::to_string(kT0) +
                        ",2026-12-06T10:15:30.000000Z,0,20,valid\n"),
              std::string::npos)
        << body;
    bool has_cursor = false;
    for (const auto& [name, value] : r.response.headers) {
        has_cursor = has_cursor || name == "X-Next-Cursor";
    }
    EXPECT_TRUE(has_cursor);
}

TEST_F(MonitoringApiTest, DownsamplesUsableReadingsIntoBuckets) {
    const Reply r = get("/api/devices/dev-a/measurements?interval=1&channels=0,5");
    ASSERT_EQ(r.response.status, 200) << r.response.body;
    EXPECT_EQ(num(r.json, "from"), kT0);
    const auto& buckets = r.json.find("buckets")->as_array();
    // Seconds 0..9 (frames 0..99) and 11 (frames 110..119); second 10 empty.
    ASSERT_EQ(buckets.size(), 11U);
    const auto& first = buckets[0].find("channels")->as_array();
    EXPECT_EQ(num(first[0], "count"), 10);
    EXPECT_DOUBLE_EQ(first[0].get_number("minCelsius", 0), 20.0);
    EXPECT_DOUBLE_EQ(first[0].get_number("maxCelsius", 0), 20.009);
    EXPECT_NEAR(first[0].get_number("meanCelsius", 0), 20.0045, 1e-9);
    EXPECT_EQ(num(first[1], "count"), 9) << "the open-circuit reading is not a temperature";
    EXPECT_EQ(num(buckets.back(), "startUs"), kT0 + 11'000'000);

    EXPECT_EQ(get("/api/devices/dev-a/measurements?interval=0.001&from=0&to=86400000000")
                  .response.status,
              400);
    EXPECT_EQ(get("/api/devices/dev-a/measurements?interval=1&limit=5").response.status, 400);
    EXPECT_EQ(get("/api/devices/dev-a/measurements?interval=1&from=0&to=999999999999999")
                  .response.status,
              400)
        << "aggregate range is bounded";
}

TEST_F(MonitoringApiTest, StatisticsPerChannel) {
    const Reply r = get("/api/devices/dev-a/statistics?channels=0,5&from=" + std::to_string(kT0) +
                        "&to=" + std::to_string(kT0 + 20'000'000));
    ASSERT_EQ(r.response.status, 200) << r.response.body;
    EXPECT_EQ(num(r.json, "frames"), 110);
    const auto& stats = r.json.find("statistics")->as_array();
    ASSERT_EQ(stats.size(), 2U);
    EXPECT_EQ(num(stats[0], "readings"), 110);
    EXPECT_DOUBLE_EQ(stats[0].get_number("minCelsius", 0), 20.0);
    EXPECT_DOUBLE_EQ(stats[0].get_number("maxCelsius", 0), 20.119);
    EXPECT_EQ(num(stats[1], "usableReadings"), 99);
    EXPECT_EQ(num(*stats[1].find("statusCounts"), "open_circuit"), 11);
    EXPECT_EQ(num(*stats[1].find("statusCounts"), "valid"), 99);

    // Default window: the last hour of data, which here is all of it.
    const Reply d = get("/api/devices/dev-a/statistics");
    EXPECT_EQ(num(d.json, "frames"), 110);
}

TEST_F(MonitoringApiTest, ListsAndExportsFaults) {
    const Reply all = get("/api/devices/dev-a/faults");
    ASSERT_EQ(all.response.status, 200);
    EXPECT_EQ(num(all.json, "total"), 2);
    const auto& faults = all.json.find("faults")->as_array();
    EXPECT_EQ(faults[0].get_string("faultId", ""), "f-active") << "newest first";
    EXPECT_TRUE(faults[0].find("resolvedAtUs")->is_null());
    EXPECT_EQ(num(faults[1], "durationUs"), 98);

    EXPECT_EQ(num(get("/api/devices/dev-a/faults?status=active").json, "total"), 1);
    EXPECT_EQ(num(get("/api/devices/dev-a/faults?channels=7").json, "total"), 1);
    EXPECT_EQ(get("/api/devices/dev-a/faults?status=open").response.status, 400);

    const Reply csv = get("/api/devices/dev-a/faults?format=csv&status=resolved");
    EXPECT_EQ(std::count(csv.response.body.begin(), csv.response.body.end(), '\n'), 2);
    EXPECT_NE(csv.response.body.find("f-resolved,0000000000000001,7,offset,resolved,10,"),
              std::string::npos)
        << csv.response.body;
}

TEST_F(MonitoringApiTest, HealthEmbedsTheDeviceReport) {
    const Reply r = get("/api/devices/dev-a/health");
    ASSERT_EQ(r.response.status, 200);
    EXPECT_EQ(r.json.get_string("connectionState", ""), "online");
    EXPECT_TRUE(r.json.get_bool("stale", false)) << "the seeded report is from the past";
    EXPECT_EQ(num(*r.json.find("health")->find("storage"), "pendingSequences"), 12);
}

TEST_F(MonitoringApiTest, ReplayReconcilesTheAcknowledgmentBoundary) {
    const Reply r = get("/api/devices/dev-a/replay");
    ASSERT_EQ(r.response.status, 200) << r.response.body;
    const JsonValue& boot = r.json.find("boots")->as_array().at(0);
    EXPECT_EQ(num(boot, "nextExpectedSequence"), 105);
    EXPECT_EQ(num(boot, "framesStored"), 110);
    EXPECT_EQ(num(boot, "highestSequence"), 119);
    EXPECT_EQ(num(boot, "framesAboveBoundary"), 10);
    EXPECT_EQ(num(boot, "sequencesAwaited"), 5);
    EXPECT_FALSE(boot.get_bool("contiguous", true));
    const JsonValue& gap = boot.find("gaps")->as_array().at(0);
    EXPECT_EQ(num(gap, "firstSequence"), 100);
    EXPECT_EQ(gap.get_string("reason", ""), "queue_overflow");
    EXPECT_EQ(num(*r.json.find("deviceReported")->find("storage"), "pendingSequences"), 12);
    EXPECT_TRUE(r.json.find("deviceReported")->find("uplink")->get_bool("connected", false));
}

TEST_F(MonitoringApiTest, ServesOnlyValidBenchmarkFiles) {
    EXPECT_TRUE(get("/api/benchmarks").json.find("benchmarks")->as_array().empty());
    std::filesystem::create_directories(dir_.path() + "/bench");
    std::ofstream(dir_.path() + "/bench/drift.json") << R"({"passed":20,"runs":20})";
    std::ofstream(dir_.path() + "/bench/broken.json") << "{nope";
    std::ofstream(dir_.path() + "/bench/notes.txt") << "ignored";
    const Reply r = get("/api/benchmarks");
    const auto& list = r.json.find("benchmarks")->as_array();
    ASSERT_EQ(list.size(), 1U);
    EXPECT_EQ(list[0].get_string("name", ""), "drift");
    EXPECT_EQ(num(*list[0].find("result"), "passed"), 20);
}

}  // namespace
}  // namespace thermolog::backend::api
