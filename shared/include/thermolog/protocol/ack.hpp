#pragma once

#include <cstddef>
#include <cstdint>

#include "thermolog/protocol/record_codec.hpp"

namespace thermolog {

// Application-level acknowledgment published by the backend on
// thermolog/v1/devices/{deviceId}/ack after a SQLite transaction commits.
//
// The acknowledgment is cumulative: every sequence number strictly below
// `next_expected_sequence` for `boot_id` has been durably committed, either as
// a frame or as an explicitly reported gap. It is therefore idempotent and
// safe to lose, duplicate or reorder: the device only ever moves its replay
// checkpoint forward.
//
// Ack v1 layout (28 bytes, little-endian):
//     0  4  magic "TLA1"
//     4  1  version = 1
//     5  1  reserved (0)
//     6  2  reserved (0)
//     8  8  boot id
//    16  8  next expected sequence
//    24  4  crc32c over bytes 0..23
inline constexpr std::uint32_t kAckMagic = 0x31414C54U;  // "TLA1" in byte order
inline constexpr std::uint8_t kAckVersion = 1;
inline constexpr std::size_t kAckSize = 28;

struct AckMessage {
    std::uint64_t boot_id = 0;
    std::uint64_t next_expected_sequence = 0;

    bool operator==(const AckMessage& other) const {
        return boot_id == other.boot_id && next_expected_sequence == other.next_expected_sequence;
    }
};

std::size_t encode_ack(const AckMessage& ack, std::uint8_t* out, std::size_t capacity);
DecodeError decode_ack(const std::uint8_t* data, std::size_t length, AckMessage& out);

}  // namespace thermolog
