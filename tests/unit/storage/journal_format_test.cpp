#include "thermolog/storage/journal_format.hpp"

#include <gtest/gtest.h>

namespace thermolog {
namespace {

TEST(JournalFormat, SegmentHeaderRoundTrip) {
    SegmentHeader in{42, 0xFEEDFACECAFEBEEFULL, "lab-device-01"};
    std::uint8_t buf[kSegmentHeaderSize];
    ASSERT_TRUE(encode_segment_header(in, buf));
    SegmentHeader out;
    ASSERT_EQ(decode_segment_header(buf, sizeof(buf), out), DecodeError::None);
    EXPECT_EQ(out.segment_index, 42U);
    EXPECT_EQ(out.boot_id, 0xFEEDFACECAFEBEEFULL);
    EXPECT_EQ(out.device_id, "lab-device-01");

    buf[30] ^= 0x01;
    EXPECT_EQ(decode_segment_header(buf, sizeof(buf), out), DecodeError::BadChecksum);
    EXPECT_EQ(decode_segment_header(buf, 10, out), DecodeError::Truncated);
}

TEST(JournalFormat, EntryRoundTripAndTornWrites) {
    std::uint8_t record[kMaxRecordSize];
    const std::size_t record_length =
        encode_gap(GapRecord{100, 3, GapReason::QueueOverflow}, record, sizeof(record));
    ASSERT_GT(record_length, 0U);

    std::uint8_t entry[kMaxEntrySize];
    const std::size_t n = encode_entry(record, record_length, entry, sizeof(entry));
    ASSERT_EQ(n, record_length + kEntryOverhead);

    EntryView view;
    ASSERT_EQ(decode_entry(entry, n, view), DecodeError::None);
    EXPECT_EQ(view.record_length, record_length);
    EXPECT_EQ(view.entry_length, n);

    // Every strict prefix is a torn write and must never decode as valid.
    for (std::size_t len = 0; len < n; ++len) {
        EXPECT_EQ(decode_entry(entry, len, view), DecodeError::Truncated) << len;
    }
    // A corrupted length prefix fails the outer CRC.
    std::uint8_t corrupt[kMaxEntrySize];
    std::copy(entry, entry + n, corrupt);
    corrupt[2] = static_cast<std::uint8_t>(corrupt[2] - 1);
    EXPECT_NE(decode_entry(corrupt, n, view), DecodeError::None);
    // Zero-filled space (preallocated or erased) is not an entry.
    std::uint8_t zeros[kMaxEntrySize] = {};
    EXPECT_EQ(decode_entry(zeros, sizeof(zeros), view), DecodeError::BadMagic);
}

TEST(JournalFormat, CheckpointRoundTrip) {
    Checkpoint in;
    in.generation = 77;
    in.boots = {{1, 864'000}, {0xABCDEF, 12}};
    const auto bytes = encode_checkpoint(in);
    Checkpoint out;
    ASSERT_EQ(decode_checkpoint(bytes.data(), bytes.size(), out), DecodeError::None);
    EXPECT_EQ(out.generation, 77U);
    EXPECT_EQ(out.boots, in.boots);

    auto corrupt = bytes;
    corrupt[20] ^= 0x80;
    EXPECT_EQ(decode_checkpoint(corrupt.data(), corrupt.size(), out), DecodeError::BadChecksum);
    EXPECT_EQ(decode_checkpoint(bytes.data(), bytes.size() - 1, out), DecodeError::Truncated);
}

TEST(JournalFormat, SegmentFileNames) {
    EXPECT_EQ(segment_file_name(1), "seg-00000001.tlj");
    std::uint64_t index = 0;
    ASSERT_TRUE(parse_segment_file_name("seg-00000123.tlj", index));
    EXPECT_EQ(index, 123U);
    EXPECT_FALSE(parse_segment_file_name("seg-.tlj", index));
    EXPECT_FALSE(parse_segment_file_name("seg-12a.tlj", index));
    EXPECT_FALSE(parse_segment_file_name("ckpt-a.bin", index));
}

}  // namespace
}  // namespace thermolog
