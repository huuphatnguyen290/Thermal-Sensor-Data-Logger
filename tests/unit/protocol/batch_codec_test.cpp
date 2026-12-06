#include "thermolog/protocol/batch_codec.hpp"

#include <vector>

#include <gtest/gtest.h>

#include "thermolog/protocol/ack.hpp"
#include "thermolog/protocol/identity.hpp"
#include "thermolog/protocol/topics.hpp"

namespace thermolog {
namespace {

AcquisitionFrame frame_with_sequence(std::uint64_t seq) {
    AcquisitionFrame f;
    f.sequence = seq;
    f.scheduled_monotonic_us = static_cast<std::int64_t>(seq) * 100'000;
    f.acquired_monotonic_us = f.scheduled_monotonic_us + 50;
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        f.temperatures_mc[i] = 20'000 + static_cast<std::int32_t>(i);
        f.status[i] = SensorStatus::Valid;
    }
    return f;
}

TEST(BatchCodec, RoundTripsFramesAndGaps) {
    std::vector<std::uint8_t> buf(4096);
    BatchEncoder enc(buf.data(), buf.size(), "bench-01", 0xDEADBEEFCAFEF00DULL);
    ASSERT_TRUE(enc.ok());
    ASSERT_TRUE(enc.add(Record::of(frame_with_sequence(10))));
    ASSERT_TRUE(enc.add(Record::of(GapRecord{11, 2, GapReason::QueueOverflow})));
    ASSERT_TRUE(enc.add(Record::of(frame_with_sequence(13))));
    const std::size_t size = enc.finish();
    EXPECT_EQ(size, batch_overhead(8) + 2 * kFrameRecordSize + kGapRecordSize);

    DecodedBatch batch;
    const auto result = decode_batch(buf.data(), size, batch);
    ASSERT_EQ(result.error, DecodeError::None);
    EXPECT_EQ(batch.device_id, "bench-01");
    EXPECT_EQ(batch.boot_id, 0xDEADBEEFCAFEF00DULL);
    ASSERT_EQ(batch.records.size(), 3U);
    EXPECT_EQ(batch.records[0].frame, frame_with_sequence(10));
    EXPECT_EQ(batch.records[1].type, RecordType::Gap);
    EXPECT_EQ(batch.records[1].gap.count, 2U);
    EXPECT_EQ(batch.records[2].frame.sequence, 13U);
}

TEST(BatchCodec, AddEncodedCopiesJournalBytesVerbatim) {
    std::uint8_t record[kMaxRecordSize];
    ASSERT_EQ(encode_frame(frame_with_sequence(7), record, sizeof(record)), kFrameRecordSize);
    std::vector<std::uint8_t> buf(1024);
    BatchEncoder enc(buf.data(), buf.size(), "dev", 1);
    ASSERT_TRUE(enc.add_encoded(record, kFrameRecordSize));
    const std::size_t size = enc.finish();
    DecodedBatch batch;
    ASSERT_EQ(decode_batch(buf.data(), size, batch).error, DecodeError::None);
    EXPECT_EQ(batch.records.at(0).frame, frame_with_sequence(7));
}

TEST(BatchCodec, RefusesRecordsBeyondCapacity) {
    const std::size_t capacity = batch_overhead(3) + 2 * kFrameRecordSize;
    std::vector<std::uint8_t> buf(capacity);
    BatchEncoder enc(buf.data(), buf.size(), "dev", 1);
    EXPECT_TRUE(enc.add(Record::of(frame_with_sequence(0))));
    EXPECT_TRUE(enc.add(Record::of(frame_with_sequence(1))));
    EXPECT_FALSE(enc.add(Record::of(frame_with_sequence(2))));
    EXPECT_EQ(enc.record_count(), 2U);
    EXPECT_EQ(enc.finish(), capacity);
}

TEST(BatchCodec, EmptyBatchCannotBeFinished) {
    std::vector<std::uint8_t> buf(256);
    BatchEncoder enc(buf.data(), buf.size(), "dev", 1);
    EXPECT_EQ(enc.finish(), 0U);
}

TEST(BatchCodec, RejectsInvalidDeviceId) {
    std::vector<std::uint8_t> buf(256);
    EXPECT_FALSE(BatchEncoder(buf.data(), buf.size(), "bad/id", 1).ok());
    EXPECT_FALSE(BatchEncoder(buf.data(), buf.size(), "", 1).ok());
    EXPECT_FALSE(BatchEncoder(buf.data(), buf.size(), std::string(33, 'a'), 1).ok());
}

TEST(BatchCodec, DetectsCorruptionAndTruncation) {
    std::vector<std::uint8_t> buf(1024);
    BatchEncoder enc(buf.data(), buf.size(), "dev", 99);
    ASSERT_TRUE(enc.add(Record::of(frame_with_sequence(1))));
    const std::size_t size = enc.finish();
    DecodedBatch batch;

    auto corrupt = buf;
    corrupt[40] ^= 0x10;
    EXPECT_EQ(decode_batch(corrupt.data(), size, batch).error, DecodeError::BadChecksum);
    EXPECT_EQ(decode_batch(buf.data(), size - 1, batch).error, DecodeError::BadChecksum);
    EXPECT_EQ(decode_batch(buf.data(), 10, batch).error, DecodeError::Truncated);

    auto bad_magic = buf;
    bad_magic[0] = 'X';
    EXPECT_EQ(decode_batch(bad_magic.data(), size, batch).error, DecodeError::BadMagic);
}

TEST(Ack, RoundTripAndValidation) {
    const AckMessage ack{0x0123456789ABCDEFULL, 864'000};
    std::uint8_t buf[kAckSize];
    ASSERT_EQ(encode_ack(ack, buf, sizeof(buf)), kAckSize);
    AckMessage out;
    ASSERT_EQ(decode_ack(buf, sizeof(buf), out), DecodeError::None);
    EXPECT_EQ(out, ack);

    buf[20] ^= 1;
    EXPECT_EQ(decode_ack(buf, sizeof(buf), out), DecodeError::BadChecksum);
    EXPECT_EQ(decode_ack(buf, kAckSize - 1, out), DecodeError::Truncated);
}

TEST(Identity, BootIdTextRoundTrip) {
    char text[kBootIdTextLength + 1];
    format_boot_id(0x00ff10a0b0c0d0e1ULL, text);
    EXPECT_STREQ(text, "00ff10a0b0c0d0e1");
    std::uint64_t value = 0;
    ASSERT_TRUE(parse_boot_id(text, value));
    EXPECT_EQ(value, 0x00ff10a0b0c0d0e1ULL);
    EXPECT_FALSE(parse_boot_id("00FF10A0B0C0D0E1", value));  // uppercase not canonical
    EXPECT_FALSE(parse_boot_id("123", value));
}

TEST(Topics, BuildsAndParsesVersionedTopics) {
    EXPECT_EQ(make_topic("lab-7", TopicKind::Samples), "thermolog/v1/devices/lab-7/samples");
    EXPECT_EQ(make_topic("lab-7", TopicKind::Ack), "thermolog/v1/devices/lab-7/ack");
    EXPECT_EQ(make_topic("bad id", TopicKind::Ack), "");
    EXPECT_EQ(wildcard_topic(TopicKind::Health), "thermolog/v1/devices/+/health");

    std::string id;
    TopicKind kind = TopicKind::Config;
    ASSERT_TRUE(parse_topic("thermolog/v1/devices/lab-7/samples", id, kind));
    EXPECT_EQ(id, "lab-7");
    EXPECT_EQ(kind, TopicKind::Samples);
    EXPECT_FALSE(parse_topic("thermolog/v2/devices/lab-7/samples", id, kind));
    EXPECT_FALSE(parse_topic("thermolog/v1/devices/lab-7/unknown", id, kind));
    EXPECT_FALSE(parse_topic("thermolog/v1/devices/lab-7", id, kind));
}

}  // namespace
}  // namespace thermolog
