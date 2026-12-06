#include <gtest/gtest.h>

#include <fstream>
#include <sstream>

#include "thermolog/sensor/calibration.hpp"

namespace thermolog {
namespace {

JsonValue parse(std::string_view text) {
    JsonParseError error;
    JsonValue v = parse_json(text, error);
    EXPECT_FALSE(error.failed) << error.message;
    return v;
}

TEST(Calibration, DefaultsAreNominalAndLabelled) {
    const CalibrationTable table;
    EXPECT_EQ(table.channel(0).name, "S01");
    EXPECT_EQ(table.channel(15).name, "S16");
    EXPECT_EQ(table.channel(4).status, CalibrationStatus::Uncalibrated);
    EXPECT_DOUBLE_EQ(table.channel(4).apply(25.0), 25.0);
    EXPECT_EQ(table.enabled_mask(), 0xFFFF);
}

TEST(Calibration, AppliesGainThenOffset) {
    ChannelCalibration cal;
    cal.gain = 1.002;
    cal.offset_celsius = -0.15;
    EXPECT_NEAR(cal.apply(100.0), 100.05, 1e-9);
    EXPECT_EQ(cal.apply_millicelsius(100'000), 100'050);
    EXPECT_EQ(cal.apply_millicelsius(kNoTemperature), kNoTemperature);
}

TEST(Calibration, LoadsChannelsWithMetadata) {
    CalibrationTable table;
    std::string error;
    ASSERT_TRUE(table.load_json(parse(R"({"channels": [
        {"channelId": 3, "sensorType": "K", "offsetCelsius": -0.15, "gain": 1.002,
         "enabled": true,
         "calibration": {"date": "2026-11-02", "referenceTemperatureCelsius": 100.0,
                         "method": "dry-block comparison against reference PRT",
                         "rangeCelsius": [0, 400], "status": "calibrated"}},
        {"channelId": 7, "enabled": false}
    ]})"),
                                error))
        << error;
    const auto& c3 = table.channel(3);
    EXPECT_DOUBLE_EQ(c3.gain, 1.002);
    EXPECT_DOUBLE_EQ(c3.offset_celsius, -0.15);
    EXPECT_EQ(c3.status, CalibrationStatus::Calibrated);
    EXPECT_EQ(c3.calibration_date, "2026-11-02");
    EXPECT_TRUE(c3.has_reference_temperature);
    EXPECT_DOUBLE_EQ(c3.reference_temperature_celsius, 100.0);
    EXPECT_TRUE(c3.in_calibrated_range(250.0));
    EXPECT_FALSE(c3.in_calibrated_range(500.0));
    EXPECT_FALSE(table.channel(7).enabled);
    EXPECT_EQ(table.enabled_mask(), 0xFFFF & ~(1U << 7));
}

TEST(Calibration, OffsetWithoutMetadataIsProvisional) {
    CalibrationTable table;
    std::string error;
    ASSERT_TRUE(table.load_json(parse(R"({"channels":[{"channelId":0,"offsetCelsius":0.3}]})"),
                                error));
    EXPECT_EQ(table.channel(0).status, CalibrationStatus::Provisional);
}

TEST(Calibration, RejectsInvalidEntriesAtomically) {
    CalibrationTable table;
    std::string error;
    const char* invalid[] = {
        R"({"channels":[{"channelId":16}]})",
        R"({"channels":[{"channelId":1.5}]})",
        R"({"channels":[{"channelId":1},{"channelId":1}]})",
        R"({"channels":[{"channelId":1,"gain":1.5}]})",
        R"({"channels":[{"channelId":1,"offsetCelsius":25}]})",
        R"({"channels":[{"channelId":1,"sensorType":"J"}]})",
        R"({"channels":[{"channelId":1,"calibration":{"status":"calibrated"}}]})",
        R"({"channels":[{"channelId":1,"calibration":{"rangeCelsius":[400,0]}}]})",
        R"({"channels":[{"channelId":1,"calibration":{"status":"great"}}]})",
        R"({"sensors":[]})",
    };
    for (const char* doc : invalid) {
        EXPECT_FALSE(table.load_json(parse(doc), error)) << doc;
    }
    // A valid entry before an invalid one must not be applied.
    EXPECT_FALSE(table.load_json(
        parse(R"({"channels":[{"channelId":0,"offsetCelsius":1.0},{"channelId":99}]})"), error));
    EXPECT_DOUBLE_EQ(table.channel(0).offset_celsius, 0.0);
}

TEST(Calibration, ExampleConfigurationLoads) {
    std::ifstream in(THERMOLOG_SOURCE_DIR "/configs/calibration.example.json");
    ASSERT_TRUE(in.good());
    std::stringstream text;
    text << in.rdbuf();
    CalibrationTable table;
    std::string error;
    ASSERT_TRUE(table.load_json(parse(text.str()), error)) << error;
    EXPECT_EQ(table.channel(3).status, CalibrationStatus::Calibrated);
    EXPECT_FALSE(table.channel(15).enabled);
}

}  // namespace
}  // namespace thermolog
