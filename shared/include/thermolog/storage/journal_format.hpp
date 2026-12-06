#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "thermolog/protocol/record_codec.hpp"

namespace thermolog {

// On-disk formats of the device spool. All little-endian, all checksummed.
//
// Directory layout under the journal root:
//   segments/seg-<index:08>.tlj   append-only segment files
//   meta/ckpt-a.bin, ckpt-b.bin   alternating acknowledgment checkpoints
//
// Segment file:
//   [segment header, 64 bytes][entry][entry]...
// Every segment belongs to exactly one device boot, so a replay batch built
// from consecutive records of one segment always has a single boot id.
//
// Segment header v1 (64 bytes):
//     0  4  magic "TLJ1"
//     4  1  version = 1
//     5  1  device id length
//     6  2  header size = 64
//     8  8  segment index
//    16  8  boot id
//    24 32  device id (zero padded)
//    56  4  reserved (0)
//    60  4  crc32c over bytes 0..59
//
// Entry:
//     0  1  marker 0xE7
//     1  1  reserved (0)
//     2  2  record length L
//     4  L  record (record_codec.hpp, itself CRC protected)
//   4+L  4  crc32c over bytes 0..3+L
// The outer CRC also covers the length prefix, so a torn write that leaves a
// plausible-looking length is still detected.

inline constexpr std::uint32_t kSegmentMagic = 0x314A4C54U;  // "TLJ1"
inline constexpr std::uint8_t kSegmentVersion = 1;
inline constexpr std::size_t kSegmentHeaderSize = 64;
inline constexpr std::uint8_t kEntryMarker = 0xE7;
inline constexpr std::size_t kEntryOverhead = 8;
inline constexpr std::size_t kMaxEntrySize = kMaxRecordSize + kEntryOverhead;

struct SegmentHeader {
    std::uint64_t segment_index = 0;
    std::uint64_t boot_id = 0;
    std::string device_id;
};

bool encode_segment_header(const SegmentHeader& header, std::uint8_t (&out)[kSegmentHeaderSize]);
DecodeError decode_segment_header(const std::uint8_t* data, std::size_t length,
                                  SegmentHeader& out);

// Writes one entry wrapping an encoded record. Returns bytes written or 0.
std::size_t encode_entry(const std::uint8_t* record, std::size_t record_length,
                         std::uint8_t* out, std::size_t capacity);

struct EntryView {
    const std::uint8_t* record = nullptr;
    std::size_t record_length = 0;
    std::size_t entry_length = 0;
};

// Validates framing and outer CRC of the entry at the start of `data`.
// Truncated means "need more bytes" (possibly a torn tail).
DecodeError decode_entry(const std::uint8_t* data, std::size_t length, EntryView& out);

// Acknowledgment checkpoint: for every boot still present in the journal, the
// cumulative next-expected sequence acknowledged by the backend.
//
// Checkpoint v1:
//     0  4  magic "TLC1"
//     4  1  version = 1
//     5  1  reserved
//     6  2  entry count N
//     8  8  generation (monotonic counter; newest valid slot wins)
//    16 16N entries: boot id (8), next expected sequence (8)
//  16+16N 4 crc32c over all preceding bytes
inline constexpr std::uint32_t kCheckpointMagic = 0x31434C54U;  // "TLC1"
inline constexpr std::uint8_t kCheckpointVersion = 1;
inline constexpr std::size_t kMaxCheckpointBoots = 64;

struct BootAck {
    std::uint64_t boot_id = 0;
    std::uint64_t next_expected_sequence = 0;

    bool operator==(const BootAck& other) const {
        return boot_id == other.boot_id && next_expected_sequence == other.next_expected_sequence;
    }
};

struct Checkpoint {
    std::uint64_t generation = 0;
    std::vector<BootAck> boots;
};

std::vector<std::uint8_t> encode_checkpoint(const Checkpoint& checkpoint);
DecodeError decode_checkpoint(const std::uint8_t* data, std::size_t length, Checkpoint& out);

// File name helpers.
std::string segment_file_name(std::uint64_t segment_index);
bool parse_segment_file_name(std::string_view name, std::uint64_t& segment_index);

}  // namespace thermolog
