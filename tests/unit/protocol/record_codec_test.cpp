#include <gtest/gtest.h>

#include <vector>

#include "thermolog/protocol/crc32c.hpp"
#include "thermolog/protocol/record_codec.hpp"

namespace thermolog {
namespace {

AcquisitionFrame sample_frame() {
    AcquisitionFrame f;
    f.sequence = 0x0102030405060708ULL;
    f.scheduled_monotonic_us = 1'000'000;
    f.acquired_monotonic_us = 1'000'137;
    f.utc_timestamp_us = 1'780'000'000'000'000LL;
    f.timestamp_uncertainty_us = 450;
    f.clock_status = ClockSyncStatus::SntpSynchronized;
    f.flags = frame_flags::kSimulated;
    f.fault_channel_mask = 0x0040;
    f.cold_junction_mc = 23'125;
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        f.temperatures_mc[i] = 25'000 + static_cast<std::int32_t>(i) * 125;
        f.status[i] = SensorStatus::Valid;
    }
    f.temperatures_mc[3] = kNoTemperature;
    f.status[3] = SensorStatus::OpenCircuit;
    f.temperatures_mc[5] = -40'500;
    return f;
}

TEST(RecordCodec, FrameRoundTrip) {
    const AcquisitionFrame in = sample_frame();
    std::uint8_t buf[kMaxRecordSize];
    ASSERT_EQ(encode_frame(in, buf, sizeof(buf)), kFrameRecordSize);

    Record out;
    const auto result = decode_record(buf, sizeof(buf), out);
    ASSERT_EQ(result.error, DecodeError::None);
    EXPECT_EQ(result.consumed, kFrameRecordSize);
    ASSERT_EQ(out.type, RecordType::Frame);
    EXPECT_EQ(out.frame, in);
    EXPECT_EQ(out.first_sequence(), in.sequence);
    EXPECT_EQ(out.end_sequence(), in.sequence + 1);
}

TEST(RecordCodec, FrameLayoutIsLittleEndianAndFixed) {
    AcquisitionFrame f = sample_frame();
    std::uint8_t buf[kMaxRecordSize];
    ASSERT_EQ(encode_frame(f, buf, sizeof(buf)), kFrameRecordSize);
    EXPECT_EQ(buf[0], 0x01);  // type
    EXPECT_EQ(buf[1], kFrameFormatVersion);
    EXPECT_EQ(buf[2], kChannelCount);
    // Sequence at offset 5, little-endian.
    EXPECT_EQ(buf[5], 0x08);
    EXPECT_EQ(buf[12], 0x01);
    // First temperature at offset 48: 25000 = 0x61A8.
    EXPECT_EQ(buf[48], 0xA8);
    EXPECT_EQ(buf[49], 0x61);
    // Channel 3 status at offset 112 + 3.
    EXPECT_EQ(buf[115], static_cast<std::uint8_t>(SensorStatus::OpenCircuit));
}

TEST(RecordCodec, ValidMaskExcludesUnusableChannels) {
    const AcquisitionFrame f = sample_frame();
    EXPECT_EQ(f.valid_channel_mask(), 0xFFFF & ~(1U << 3));
}

TEST(RecordCodec, GapRoundTrip) {
    GapRecord gap{1234, 17, GapReason::StorageFull};
    std::uint8_t buf[kMaxRecordSize];
    ASSERT_EQ(encode_gap(gap, buf, sizeof(buf)), kGapRecordSize);
    Record out;
    const auto result = decode_record(buf, kGapRecordSize, out);
    ASSERT_EQ(result.error, DecodeError::None);
    ASSERT_EQ(out.type, RecordType::Gap);
    EXPECT_EQ(out.gap, gap);
    EXPECT_EQ(out.first_sequence(), 1234U);
    EXPECT_EQ(out.end_sequence(), 1251U);
}

TEST(RecordCodec, EncodeFailsWhenBufferTooSmall) {
    std::uint8_t buf[kFrameRecordSize - 1];
    EXPECT_EQ(encode_frame(sample_frame(), buf, sizeof(buf)), 0U);
    std::uint8_t small[kGapRecordSize - 1];
    EXPECT_EQ(encode_gap(GapRecord{1, 1, GapReason::QueueOverflow}, small, sizeof(small)), 0U);
}

TEST(RecordCodec, DetectsEverySingleBitFlip) {
    std::uint8_t buf[kMaxRecordSize];
    ASSERT_EQ(encode_frame(sample_frame(), buf, sizeof(buf)), kFrameRecordSize);
    // Flips in the type or version byte surface as a different decode error;
    // every other flip must be caught by the CRC.
    for (std::size_t byte = 0; byte < kFrameRecordSize; ++byte) {
        for (int bit = 0; bit < 8; ++bit) {
            std::uint8_t copy[kMaxRecordSize];
            std::copy(buf, buf + kFrameRecordSize, copy);
            copy[byte] = static_cast<std::uint8_t>(copy[byte] ^ (1U << bit));
            Record out;
            EXPECT_NE(decode_record(copy, kFrameRecordSize, out).error, DecodeError::None)
                << "byte " << byte << " bit " << bit;
        }
    }
}

TEST(RecordCodec, RejectsTruncatedRecords) {
    std::uint8_t buf[kMaxRecordSize];
    ASSERT_EQ(encode_frame(sample_frame(), buf, sizeof(buf)), kFrameRecordSize);
    Record out;
    for (std::size_t n = 0; n < kFrameRecordSize; ++n) {
        EXPECT_EQ(decode_record(buf, n, out).error, DecodeError::Truncated) << n;
    }
}

TEST(RecordCodec, RejectsUnknownTypeAndVersion) {
    std::uint8_t buf[kMaxRecordSize];
    ASSERT_EQ(encode_frame(sample_frame(), buf, sizeof(buf)), kFrameRecordSize);
    Record out;
    buf[0] = 0x7F;
    EXPECT_EQ(decode_record(buf, kFrameRecordSize, out).error, DecodeError::UnknownRecordType);
    buf[0] = 0x01;
    buf[1] = 2;
    EXPECT_EQ(decode_record(buf, kFrameRecordSize, out).error, DecodeError::UnsupportedVersion);
}

// Re-seal a mutated record with a correct checksum to reach field validation.
void reseal(std::uint8_t* buf, std::size_t size) {
    const std::uint32_t crc = crc32c(buf, size - 4);
    for (int i = 0; i < 4; ++i) {
        buf[size - 4 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(crc >> (8 * i));
    }
}

TEST(RecordCodec, RejectsOutOfRangeEnumsEvenWithValidChecksum) {
    std::uint8_t buf[kMaxRecordSize];
    ASSERT_EQ(encode_frame(sample_frame(), buf, sizeof(buf)), kFrameRecordSize);
    Record out;

    std::uint8_t bad_status[kMaxRecordSize];
    std::copy(buf, buf + kFrameRecordSize, bad_status);
    bad_status[112] = 200;
    reseal(bad_status, kFrameRecordSize);
    EXPECT_EQ(decode_record(bad_status, kFrameRecordSize, out).error, DecodeError::InvalidField);

    std::uint8_t bad_clock[kMaxRecordSize];
    std::copy(buf, buf + kFrameRecordSize, bad_clock);
    bad_clock[41] = 9;
    reseal(bad_clock, kFrameRecordSize);
    EXPECT_EQ(decode_record(bad_clock, kFrameRecordSize, out).error, DecodeError::InvalidField);

    std::uint8_t bad_channels[kMaxRecordSize];
    std::copy(buf, buf + kFrameRecordSize, bad_channels);
    bad_channels[2] = 8;
    reseal(bad_channels, kFrameRecordSize);
    EXPECT_EQ(decode_record(bad_channels, kFrameRecordSize, out).error,
              DecodeError::InvalidField);
}

TEST(RecordCodec, RejectsEmptyOrOverflowingGap) {
    std::uint8_t buf[kMaxRecordSize];
    Record out;
    ASSERT_EQ(encode_gap(GapRecord{5, 0, GapReason::QueueOverflow}, buf, sizeof(buf)),
              kGapRecordSize);
    EXPECT_EQ(decode_record(buf, kGapRecordSize, out).error, DecodeError::InvalidField);

    ASSERT_EQ(encode_gap(GapRecord{~0ULL, 2, GapReason::QueueOverflow}, buf, sizeof(buf)),
              kGapRecordSize);
    EXPECT_EQ(decode_record(buf, kGapRecordSize, out).error, DecodeError::InvalidField);
}

TEST(RecordCodec, DecodesConsecutiveRecordsFromOneBuffer) {
    std::vector<std::uint8_t> stream(kFrameRecordSize + kGapRecordSize);
    ASSERT_EQ(encode_frame(sample_frame(), stream.data(), stream.size()), kFrameRecordSize);
    ASSERT_EQ(encode_gap(GapRecord{9, 3, GapReason::AcquisitionMissed},
                         stream.data() + kFrameRecordSize, kGapRecordSize),
              kGapRecordSize);
    Record a;
    Record b;
    const auto ra = decode_record(stream.data(), stream.size(), a);
    ASSERT_EQ(ra.error, DecodeError::None);
    const auto rb = decode_record(stream.data() + ra.consumed, stream.size() - ra.consumed, b);
    ASSERT_EQ(rb.error, DecodeError::None);
    EXPECT_EQ(a.type, RecordType::Frame);
    EXPECT_EQ(b.type, RecordType::Gap);
}

}  // namespace
}  // namespace thermolog
