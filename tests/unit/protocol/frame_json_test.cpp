#include "thermolog/protocol/frame_json.hpp"

#include <gtest/gtest.h>

namespace thermolog {
namespace {

TEST(FrameJson, RendersMissingValuesAsNull) {
    AcquisitionFrame f;
    f.sequence = 42;
    f.scheduled_monotonic_us = 4'200'000;
    f.acquired_monotonic_us = 4'200'120;
    f.flags = frame_flags::kSimulated;
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        f.temperatures_mc[i] = 25'375;
        f.status[i] = SensorStatus::Valid;
    }
    f.temperatures_mc[15] = kNoTemperature;
    f.status[15] = SensorStatus::CommunicationError;

    const std::string json = frame_to_json("lab-1", 0xabcULL, f);
    EXPECT_NE(json.find("\"deviceId\":\"lab-1\""), std::string::npos);
    EXPECT_NE(json.find("\"bootId\":\"0000000000000abc\""), std::string::npos);
    EXPECT_NE(json.find("\"sequence\":42"), std::string::npos);
    EXPECT_NE(json.find("\"utcUs\":null"), std::string::npos);
    EXPECT_NE(json.find("\"simulated\":true"), std::string::npos);
    EXPECT_NE(json.find("\"coldJunctionMc\":null"), std::string::npos);
    EXPECT_NE(json.find("25375,null]"), std::string::npos);
    EXPECT_NE(json.find("\"communication_error\"]"), std::string::npos);
    EXPECT_NE(json.find("\"validMask\":32767"), std::string::npos);
}

TEST(FrameJson, RendersGap) {
    const std::string json = gap_to_json("d", 1, GapRecord{100, 5, GapReason::StorageFull});
    EXPECT_EQ(json,
              "{\"deviceId\":\"d\",\"bootId\":\"0000000000000001\",\"type\":\"gap\","
              "\"firstSequence\":100,\"count\":5,\"reason\":\"storage_full\"}");
}

TEST(FrameJson, EscapesStrings) {
    std::string out;
    append_json_string(out, "a\"b\\c\n\x01");
    EXPECT_EQ(out, "\"a\\\"b\\\\c\\n\\u0001\"");
}

}  // namespace
}  // namespace thermolog
