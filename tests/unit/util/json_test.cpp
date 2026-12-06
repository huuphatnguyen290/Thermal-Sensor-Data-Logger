#include "thermolog/util/json.hpp"

#include <string>

#include <gtest/gtest.h>

namespace thermolog {
namespace {

JsonValue parse_ok(std::string_view text) {
    JsonParseError error;
    JsonValue value = parse_json(text, error);
    EXPECT_FALSE(error.failed) << error.message << " at " << error.offset;
    return value;
}

bool parse_fails(std::string_view text) {
    JsonParseError error;
    parse_json(text, error);
    return error.failed;
}

TEST(Json, ParsesCalibrationLikeDocument) {
    const JsonValue doc = parse_ok(R"({
        "channelId": 3,
        "sensorType": "K",
        "offsetCelsius": -0.15,
        "gain": 1.002,
        "enabled": true,
        "neighbors": [1, 4, 6, 9],
        "note": null
    })");
    ASSERT_TRUE(doc.is_object());
    EXPECT_EQ(doc.get_int("channelId", -1), 3);
    EXPECT_EQ(doc.get_string("sensorType", ""), "K");
    EXPECT_DOUBLE_EQ(doc.get_number("offsetCelsius", 0), -0.15);
    EXPECT_DOUBLE_EQ(doc.get_number("gain", 0), 1.002);
    EXPECT_TRUE(doc.get_bool("enabled", false));
    ASSERT_NE(doc.find("neighbors"), nullptr);
    EXPECT_EQ(doc.find("neighbors")->as_array().size(), 4U);
    EXPECT_TRUE(doc.find("note")->is_null());
    EXPECT_EQ(doc.find("missing"), nullptr);
    EXPECT_EQ(doc.get_int("missing", 42), 42);
}

TEST(Json, GetIntRejectsFractions) {
    const JsonValue doc = parse_ok(R"({"n": 2.5})");
    bool ok = true;
    EXPECT_EQ(doc.get_int("n", -1, &ok), -1);
    EXPECT_FALSE(ok);
}

TEST(Json, DecodesEscapesAndUnicode) {
    const JsonValue v = parse_ok(R"("a\"b\\c\/d\n\u00b0C \ud83d\ude00")");
    EXPECT_EQ(v.as_string(),
              "a\"b\\c/d\n\xC2\xB0"
              "C \xF0\x9F\x98\x80");
}

TEST(Json, ParsesNumbers) {
    EXPECT_DOUBLE_EQ(parse_ok("-0").as_number(1), 0.0);
    EXPECT_DOUBLE_EQ(parse_ok("1e3").as_number(), 1000.0);
    EXPECT_DOUBLE_EQ(parse_ok("-2.5E-2").as_number(), -0.025);
    EXPECT_DOUBLE_EQ(parse_ok("864000").as_number(), 864000.0);
}

TEST(Json, RejectsMalformedInput) {
    EXPECT_TRUE(parse_fails(""));
    EXPECT_TRUE(parse_fails("{"));
    EXPECT_TRUE(parse_fails("[1,]"));
    EXPECT_TRUE(parse_fails("{\"a\":1,}"));
    EXPECT_TRUE(parse_fails("01"));
    EXPECT_TRUE(parse_fails("1."));
    EXPECT_TRUE(parse_fails("tru"));
    EXPECT_TRUE(parse_fails("\"unterminated"));
    EXPECT_TRUE(parse_fails("\"bad \\x escape\""));
    EXPECT_TRUE(parse_fails("{\"a\":1} extra"));
    EXPECT_TRUE(parse_fails("{\"a\":1,\"a\":2}"));
    EXPECT_TRUE(parse_fails("1e999"));
    EXPECT_TRUE(parse_fails("\"\\udc00\""));
}

TEST(Json, LimitsNestingDepth) {
    const std::string deep(kMaxJsonDepth + 2, '[');
    EXPECT_TRUE(parse_fails(deep + std::string(kMaxJsonDepth + 2, ']')));
    const std::string ok(kMaxJsonDepth, '[');
    EXPECT_FALSE(parse_fails(ok + std::string(kMaxJsonDepth, ']')));
}

TEST(Json, ReportsErrorOffset) {
    JsonParseError error;
    parse_json("{\"a\": [1, 2, x]}", error);
    ASSERT_TRUE(error.failed);
    EXPECT_EQ(error.offset, 13U);
}

}  // namespace
}  // namespace thermolog
