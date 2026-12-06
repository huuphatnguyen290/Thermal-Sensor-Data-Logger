#include "thermolog/backend/api/params.hpp"

#include <gtest/gtest.h>

namespace thermolog::backend::api {
namespace {

TEST(ApiParams, ParsesIsoAndIntegerTimes) {
    EXPECT_EQ(parse_utc_time("1970-01-01T00:00:00Z"), 0);
    EXPECT_EQ(parse_utc_time("2026-12-06T10:15:30Z"), 1796552130LL * 1'000'000);
    EXPECT_EQ(parse_utc_time("2026-12-06T10:15:30.25Z"), 1796552130LL * 1'000'000 + 250'000);
    EXPECT_EQ(parse_utc_time("2026-12-06T10:15:30.000001+00:00"),
              1796552130LL * 1'000'000 + 1);
    EXPECT_EQ(parse_utc_time("2024-02-29T00:00:00Z"), 1709164800LL * 1'000'000);
    EXPECT_EQ(parse_utc_time("1796552130000000"), 1796552130LL * 1'000'000);
}

TEST(ApiParams, RejectsAmbiguousOrInvalidTimes) {
    for (const char* bad : {"", "2026-12-06", "2026-12-06T10:15:30", "2026-12-06T10:15:30+01:00",
                            "2026-13-01T00:00:00Z", "2025-02-29T00:00:00Z", "2026-12-06T24:00:00Z",
                            "2026-12-06T10:15:30.Z", "2026-12-06T10:15:30.1234567Z", "-5",
                            "12abc", "1969-12-31T23:59:59Z"}) {
        EXPECT_FALSE(parse_utc_time(bad).has_value()) << bad;
    }
}

TEST(ApiParams, FormatsAndRoundTripsTimes) {
    EXPECT_EQ(format_utc_time(0), "1970-01-01T00:00:00.000000Z");
    const std::int64_t t = 1796552130LL * 1'000'000 + 250'000;
    EXPECT_EQ(format_utc_time(t), "2026-12-06T10:15:30.250000Z");
    EXPECT_EQ(parse_utc_time(format_utc_time(t)), t);
    EXPECT_EQ(format_utc_time(-1), "1969-12-31T23:59:59.999999Z");
}

TEST(ApiParams, ChannelLists) {
    EXPECT_EQ(parse_channel_mask("0"), 0x0001);
    EXPECT_EQ(parse_channel_mask("0,3,5-7"), 0x00E9);
    EXPECT_EQ(parse_channel_mask("0-15"), 0xFFFF);
    for (const char* bad : {"", "16", "-1", "3-1", "1,,2", "1,", "a", "1-", "0-16", "1.5"}) {
        EXPECT_FALSE(parse_channel_mask(bad).has_value()) << bad;
    }
}

TEST(ApiParams, BoundedIntegersAndSeconds) {
    EXPECT_EQ(parse_int("42", 1, 100), 42);
    EXPECT_FALSE(parse_int("0", 1, 100).has_value());
    EXPECT_FALSE(parse_int("+5", 1, 100).has_value());
    EXPECT_FALSE(parse_int("5x", 1, 100).has_value());
    EXPECT_FALSE(parse_int("99999999999999999999", 0, 100).has_value());
    EXPECT_EQ(parse_seconds("0.5", 1000, 1'000'000'000), 500'000);
    EXPECT_EQ(parse_seconds("60", 1000, 1'000'000'000), 60'000'000);
    EXPECT_FALSE(parse_seconds("0.0001", 1000, 1'000'000'000).has_value());
    EXPECT_FALSE(parse_seconds("-1", 1000, 1'000'000'000).has_value());
    EXPECT_FALSE(parse_seconds("inf", 1000, 1'000'000'000).has_value());
    EXPECT_FALSE(parse_seconds("1e300", 1000, 1'000'000'000).has_value());
}

TEST(ApiParams, CursorRoundTripAndValidation) {
    const FrameCursor c{1796552130000000, 7, 12345};
    const auto back = decode_cursor(encode_cursor(c));
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(back->utc_us, c.utc_us);
    EXPECT_EQ(back->boot_key, c.boot_key);
    EXPECT_EQ(back->sequence, c.sequence);
    for (const char* bad : {"", "1.2", "1.2.3.4", "a.b.c", "-1.2.3", "1..3"}) {
        EXPECT_FALSE(decode_cursor(bad).has_value()) << bad;
    }
}

}  // namespace
}  // namespace thermolog::backend::api
