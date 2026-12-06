#include "thermolog/protocol/crc32c.hpp"

#include <cstring>

#include <gtest/gtest.h>

namespace thermolog {
namespace {

TEST(Crc32c, MatchesStandardCheckValue) {
    // Standard CRC-32C check value from the CRC catalogue ("123456789").
    const char* text = "123456789";
    EXPECT_EQ(crc32c(text, std::strlen(text)), 0xE3069283U);
}

TEST(Crc32c, EmptyInputIsZero) {
    EXPECT_EQ(crc32c(nullptr, 0), 0U);
}

TEST(Crc32c, MatchesRfc3720ZeroAndOnesVectors) {
    // RFC 3720 (iSCSI) appendix B.4 test vectors.
    std::uint8_t zeros[32] = {};
    std::uint8_t ones[32];
    std::memset(ones, 0xFF, sizeof(ones));
    EXPECT_EQ(crc32c(zeros, sizeof(zeros)), 0x8A9136AAU);
    EXPECT_EQ(crc32c(ones, sizeof(ones)), 0x62A8AB43U);
}

TEST(Crc32c, ChainingEqualsSinglePass) {
    const char* text = "thermocouple frame payload";
    const std::size_t n = std::strlen(text);
    const std::uint32_t whole = crc32c(text, n);
    const std::uint32_t first = crc32c(text, 10);
    EXPECT_EQ(crc32c(text + 10, n - 10, first), whole);
}

}  // namespace
}  // namespace thermolog
