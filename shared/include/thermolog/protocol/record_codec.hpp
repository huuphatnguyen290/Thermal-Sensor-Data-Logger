#pragma once

#include <cstddef>
#include <cstdint>

#include "thermolog/protocol/frame.hpp"

namespace thermolog {

// Binary encoding of the two record kinds that flow from device to backend.
//
// Every record starts with a one-byte type tag and ends with a CRC-32C over
// all preceding bytes of the record, so a record can be validated on its own
// whether it is read back from the device journal or received inside an MQTT
// batch. All integers are little-endian.
//
// Frame record, v1 (133 bytes):
//   off  size  field
//     0     1  type = 0x01
//     1     1  format version = 1
//     2     1  channel count = 16
//     3     2  flags
//     5     8  sequence
//    13     8  scheduled monotonic us
//    21     8  acquired monotonic us
//    29     8  utc us (INT64_MIN = unknown)
//    37     4  timestamp uncertainty us
//    41     1  clock sync status
//    42     2  fault channel mask
//    44     4  cold junction mC (INT32_MIN = unknown)
//    48    64  16 x temperature mC (INT32_MIN = no value)
//   112    16  16 x sensor status
//   128     1  reserved (0)
//   129     4  crc32c(bytes 0..128)
//
// Gap record, v1 (19 bytes):
//     0     1  type = 0x02
//     1     1  format version = 1
//     2     8  first sequence
//    10     4  count
//    14     1  reason
//    15     4  crc32c(bytes 0..14)

enum class RecordType : std::uint8_t {
    Frame = 0x01,
    Gap = 0x02,
};

inline constexpr std::uint8_t kFrameFormatVersion = 1;
inline constexpr std::uint8_t kGapFormatVersion = 1;
inline constexpr std::size_t kFrameRecordSize = 133;
inline constexpr std::size_t kGapRecordSize = 19;
inline constexpr std::size_t kMaxRecordSize = kFrameRecordSize;

enum class DecodeError : std::uint8_t {
    None = 0,
    Truncated,
    UnknownRecordType,
    UnsupportedVersion,
    BadChecksum,
    InvalidField,
    BadMagic,
    TrailingBytes,
};

const char* to_string(DecodeError error);

// A decoded record of either kind (no heap, no std::variant so it is usable in
// ESP-IDF builds with minimal RTTI/exceptions).
struct Record {
    RecordType type = RecordType::Frame;
    AcquisitionFrame frame;
    GapRecord gap;

    static Record of(const AcquisitionFrame& frame) {
        Record record;
        record.type = RecordType::Frame;
        record.frame = frame;
        return record;
    }
    static Record of(const GapRecord& gap) {
        Record record;
        record.type = RecordType::Gap;
        record.gap = gap;
        return record;
    }

    // Lowest sequence number covered by this record.
    std::uint64_t first_sequence() const {
        return type == RecordType::Frame ? frame.sequence : gap.first_sequence;
    }
    // One past the highest sequence number covered by this record.
    std::uint64_t end_sequence() const {
        return type == RecordType::Frame ? frame.sequence + 1 : gap.first_sequence + gap.count;
    }
};

std::size_t encoded_size(const Record& record);

// Encode into `out`. Returns bytes written, or 0 if `capacity` is too small.
std::size_t encode_frame(const AcquisitionFrame& frame, std::uint8_t* out, std::size_t capacity);
std::size_t encode_gap(const GapRecord& gap, std::uint8_t* out, std::size_t capacity);
std::size_t encode_record(const Record& record, std::uint8_t* out, std::size_t capacity);

struct RecordDecodeResult {
    DecodeError error = DecodeError::None;
    std::size_t consumed = 0;  // Bytes consumed on success.
};

// Decode one record from the start of `data`. Trailing bytes are left for the
// caller (consumed reports the record length).
RecordDecodeResult decode_record(const std::uint8_t* data, std::size_t length, Record& out);

}  // namespace thermolog
