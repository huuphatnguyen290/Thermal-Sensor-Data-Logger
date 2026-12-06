#include "thermolog/protocol/batch_codec.hpp"

#include <cstring>

#include "thermolog/protocol/byte_io.hpp"
#include "thermolog/protocol/crc32c.hpp"
#include "thermolog/protocol/identity.hpp"

namespace thermolog {

BatchEncoder::BatchEncoder(std::uint8_t* buffer, std::size_t capacity, std::string_view device_id,
                           std::uint64_t boot_id)
    : buffer_(buffer), capacity_(capacity) {
    if (buffer == nullptr || !is_valid_device_id(device_id) ||
        capacity < batch_overhead(device_id.size())) {
        return;
    }
    ByteWriter w(buffer_, capacity_);
    w.u32(kBatchMagic);
    w.u8(kBatchVersion);
    w.u8(static_cast<std::uint8_t>(device_id.size()));
    w.u16(0);  // count, patched in finish()
    w.u64(boot_id);
    w.bytes(device_id.data(), device_id.size());
    ok_ = w.ok();
    offset_ = w.size();
}

bool BatchEncoder::can_fit(std::size_t record_size) const {
    return ok_ && count_ < kMaxBatchRecords &&
           offset_ + record_size + kBatchTrailerSize <= capacity_;
}

bool BatchEncoder::add(const Record& record) {
    if (!can_fit(encoded_size(record))) {
        return false;
    }
    const std::size_t written =
        encode_record(record, buffer_ + offset_, capacity_ - offset_ - kBatchTrailerSize);
    if (written == 0) {
        return false;
    }
    offset_ += written;
    ++count_;
    return true;
}

bool BatchEncoder::add_encoded(const std::uint8_t* record, std::size_t length) {
    if (record == nullptr || length == 0 || !can_fit(length)) {
        return false;
    }
    std::memcpy(buffer_ + offset_, record, length);
    offset_ += length;
    ++count_;
    return true;
}

std::size_t BatchEncoder::finish() {
    if (!ok_ || count_ == 0) {
        return 0;
    }
    buffer_[6] = static_cast<std::uint8_t>(count_ & 0xFFU);
    buffer_[7] = static_cast<std::uint8_t>(count_ >> 8);
    ByteWriter w(buffer_ + offset_, kBatchTrailerSize);
    w.u32(crc32c(buffer_, offset_));
    return offset_ + kBatchTrailerSize;
}

BatchDecodeResult decode_batch(const std::uint8_t* data, std::size_t length, DecodedBatch& out) {
    if (data == nullptr || length < kBatchHeaderFixedSize + kBatchTrailerSize) {
        return {DecodeError::Truncated, 0};
    }
    ByteReader r(data, length);
    if (r.u32() != kBatchMagic) {
        return {DecodeError::BadMagic, 0};
    }
    if (r.u8() != kBatchVersion) {
        return {DecodeError::UnsupportedVersion, 0};
    }
    const std::size_t id_length = r.u8();
    const std::size_t count = r.u16();
    const std::uint64_t boot_id = r.u64();
    if (length < batch_overhead(id_length)) {
        return {DecodeError::Truncated, 0};
    }
    ByteReader trailer(data + length - kBatchTrailerSize, kBatchTrailerSize);
    if (crc32c(data, length - kBatchTrailerSize) != trailer.u32()) {
        return {DecodeError::BadChecksum, 0};
    }
    std::string device_id(reinterpret_cast<const char*>(r.cursor()), id_length);
    if (!is_valid_device_id(device_id) || count == 0 || count > kMaxBatchRecords) {
        return {DecodeError::InvalidField, 0};
    }
    r.skip(id_length);

    DecodedBatch batch;
    batch.device_id = std::move(device_id);
    batch.boot_id = boot_id;
    batch.records.reserve(count);

    std::size_t offset = r.position();
    const std::size_t records_end = length - kBatchTrailerSize;
    for (std::size_t i = 0; i < count; ++i) {
        Record record;
        const auto result = decode_record(data + offset, records_end - offset, record);
        if (result.error != DecodeError::None) {
            return {result.error, i};
        }
        offset += result.consumed;
        batch.records.push_back(record);
    }
    if (offset != records_end) {
        return {DecodeError::TrailingBytes, count};
    }
    out = std::move(batch);
    return {DecodeError::None, 0};
}

}  // namespace thermolog
