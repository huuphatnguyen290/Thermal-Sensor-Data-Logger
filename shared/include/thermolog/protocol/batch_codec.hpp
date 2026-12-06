#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "thermolog/protocol/record_codec.hpp"

namespace thermolog {

// MQTT `samples` payload: a batch of records (frames and gap reports) from one
// device boot. Publishing frames in batches rather than one message per reading
// keeps broker and backend overhead proportional to frames, not readings.
//
// Batch v1 layout (little-endian):
//   off  size  field
//     0     4  magic "TLB1"
//     4     1  batch version = 1
//     5     1  device id length N (1..32)
//     6     2  record count (1..kMaxBatchRecords)
//     8     8  boot id
//    16     N  device id (ASCII, see is_valid_device_id)
//  16+N     *  records (record_codec.hpp), each self-checksummed
//   end     4  crc32c over all preceding bytes
inline constexpr std::uint32_t kBatchMagic = 0x31424C54U;  // "TLB1" in byte order
inline constexpr std::uint8_t kBatchVersion = 1;
inline constexpr std::size_t kMaxBatchRecords = 512;
inline constexpr std::size_t kBatchHeaderFixedSize = 16;
inline constexpr std::size_t kBatchTrailerSize = 4;

inline constexpr std::size_t batch_overhead(std::size_t device_id_length) {
    return kBatchHeaderFixedSize + device_id_length + kBatchTrailerSize;
}

// Builds a batch in a caller-owned buffer (no allocation), so the firmware can
// reuse one static publish buffer.
class BatchEncoder {
public:
    BatchEncoder(std::uint8_t* buffer, std::size_t capacity, std::string_view device_id,
                 std::uint64_t boot_id);

    // False if the device id is invalid or the buffer cannot hold an empty batch.
    bool ok() const { return ok_; }

    // Append a record. Returns false (and leaves the batch unchanged) if it
    // does not fit or the record limit is reached.
    bool add(const Record& record);

    // Append an already-encoded record (e.g. copied verbatim from the journal).
    // The bytes must be one complete, valid record.
    bool add_encoded(const std::uint8_t* record, std::size_t length);

    bool can_fit(std::size_t record_size) const;
    std::size_t record_count() const { return count_; }

    // Seals the batch (writes count and CRC). Returns total size, or 0 if the
    // batch is empty or the encoder is not ok.
    std::size_t finish();

private:
    std::uint8_t* buffer_;
    std::size_t capacity_;
    std::size_t offset_ = 0;
    std::size_t count_ = 0;
    bool ok_ = false;
};

struct DecodedBatch {
    std::string device_id;
    std::uint64_t boot_id = 0;
    std::vector<Record> records;
};

struct BatchDecodeResult {
    DecodeError error = DecodeError::None;
    std::size_t failed_record_index = 0;  // Valid when a record failed to decode.
};

// Validates the envelope checksum first, then every record. A batch is
// accepted or rejected as a whole.
BatchDecodeResult decode_batch(const std::uint8_t* data, std::size_t length, DecodedBatch& out);

}  // namespace thermolog
