#include "thermolog/storage/journal_format.hpp"

#include <cstdio>
#include <cstring>

#include "thermolog/protocol/byte_io.hpp"
#include "thermolog/protocol/crc32c.hpp"
#include "thermolog/protocol/identity.hpp"

namespace thermolog {

bool encode_segment_header(const SegmentHeader& header, std::uint8_t (&out)[kSegmentHeaderSize]) {
    if (!is_valid_device_id(header.device_id)) {
        return false;
    }
    std::memset(out, 0, sizeof(out));
    ByteWriter w(out, sizeof(out));
    w.u32(kSegmentMagic);
    w.u8(kSegmentVersion);
    w.u8(static_cast<std::uint8_t>(header.device_id.size()));
    w.u16(static_cast<std::uint16_t>(kSegmentHeaderSize));
    w.u64(header.segment_index);
    w.u64(header.boot_id);
    w.bytes(header.device_id.data(), header.device_id.size());
    ByteWriter trailer(out + kSegmentHeaderSize - 4, 4);
    trailer.u32(crc32c(out, kSegmentHeaderSize - 4));
    return w.ok() && trailer.ok();
}

DecodeError decode_segment_header(const std::uint8_t* data, std::size_t length,
                                  SegmentHeader& out) {
    if (length < kSegmentHeaderSize) {
        return DecodeError::Truncated;
    }
    ByteReader r(data, kSegmentHeaderSize);
    if (r.u32() != kSegmentMagic) {
        return DecodeError::BadMagic;
    }
    if (r.u8() != kSegmentVersion) {
        return DecodeError::UnsupportedVersion;
    }
    ByteReader trailer(data + kSegmentHeaderSize - 4, 4);
    if (crc32c(data, kSegmentHeaderSize - 4) != trailer.u32()) {
        return DecodeError::BadChecksum;
    }
    const std::size_t id_length = r.u8();
    if (r.u16() != kSegmentHeaderSize || id_length > kMaxDeviceIdLength) {
        return DecodeError::InvalidField;
    }
    SegmentHeader header;
    header.segment_index = r.u64();
    header.boot_id = r.u64();
    header.device_id.assign(reinterpret_cast<const char*>(r.cursor()), id_length);
    if (!is_valid_device_id(header.device_id)) {
        return DecodeError::InvalidField;
    }
    out = std::move(header);
    return DecodeError::None;
}

std::size_t encode_entry(const std::uint8_t* record, std::size_t record_length, std::uint8_t* out,
                         std::size_t capacity) {
    if (record == nullptr || record_length == 0 || record_length > 0xFFFF) {
        return 0;
    }
    ByteWriter w(out, capacity);
    w.u8(kEntryMarker);
    w.u8(0);
    w.u16(static_cast<std::uint16_t>(record_length));
    w.bytes(record, record_length);
    if (!w.ok()) {
        return 0;
    }
    w.u32(crc32c(out, w.size()));
    return w.ok() ? w.size() : 0;
}

DecodeError decode_entry(const std::uint8_t* data, std::size_t length, EntryView& out) {
    if (length < 4) {
        return DecodeError::Truncated;
    }
    if (data[0] != kEntryMarker || data[1] != 0) {
        return DecodeError::BadMagic;
    }
    const std::size_t record_length =
        static_cast<std::size_t>(data[2]) | (static_cast<std::size_t>(data[3]) << 8);
    if (record_length == 0 || record_length > kMaxRecordSize) {
        return DecodeError::InvalidField;
    }
    const std::size_t entry_length = record_length + kEntryOverhead;
    if (length < entry_length) {
        return DecodeError::Truncated;
    }
    ByteReader trailer(data + 4 + record_length, 4);
    if (crc32c(data, 4 + record_length) != trailer.u32()) {
        return DecodeError::BadChecksum;
    }
    out.record = data + 4;
    out.record_length = record_length;
    out.entry_length = entry_length;
    return DecodeError::None;
}

std::vector<std::uint8_t> encode_checkpoint(const Checkpoint& checkpoint) {
    const std::size_t count = checkpoint.boots.size() < kMaxCheckpointBoots
                                  ? checkpoint.boots.size()
                                  : kMaxCheckpointBoots;
    std::vector<std::uint8_t> out(16 + 16 * count + 4);
    ByteWriter w(out.data(), out.size());
    w.u32(kCheckpointMagic);
    w.u8(kCheckpointVersion);
    w.u8(0);
    w.u16(static_cast<std::uint16_t>(count));
    w.u64(checkpoint.generation);
    // Keep the most recent boots if there are more than fit.
    for (std::size_t i = checkpoint.boots.size() - count; i < checkpoint.boots.size(); ++i) {
        w.u64(checkpoint.boots[i].boot_id);
        w.u64(checkpoint.boots[i].next_expected_sequence);
    }
    w.u32(crc32c(out.data(), w.size()));
    return out;
}

DecodeError decode_checkpoint(const std::uint8_t* data, std::size_t length, Checkpoint& out) {
    if (data == nullptr || length < 20) {
        return DecodeError::Truncated;
    }
    ByteReader r(data, length);
    if (r.u32() != kCheckpointMagic) {
        return DecodeError::BadMagic;
    }
    if (r.u8() != kCheckpointVersion) {
        return DecodeError::UnsupportedVersion;
    }
    r.u8();
    const std::size_t count = r.u16();
    if (count > kMaxCheckpointBoots) {
        return DecodeError::InvalidField;
    }
    const std::size_t expected = 16 + 16 * count + 4;
    if (length < expected) {
        return DecodeError::Truncated;
    }
    if (length > expected) {
        return DecodeError::TrailingBytes;
    }
    ByteReader trailer(data + expected - 4, 4);
    if (crc32c(data, expected - 4) != trailer.u32()) {
        return DecodeError::BadChecksum;
    }
    Checkpoint checkpoint;
    checkpoint.generation = r.u64();
    checkpoint.boots.resize(count);
    for (auto& boot : checkpoint.boots) {
        boot.boot_id = r.u64();
        boot.next_expected_sequence = r.u64();
    }
    out = std::move(checkpoint);
    return DecodeError::None;
}

std::string segment_file_name(std::uint64_t segment_index) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "seg-%08llu.tlj",
                  static_cast<unsigned long long>(segment_index));
    return buf;
}

bool parse_segment_file_name(std::string_view name, std::uint64_t& segment_index) {
    constexpr std::string_view kPrefix = "seg-";
    constexpr std::string_view kSuffix = ".tlj";
    if (name.size() <= kPrefix.size() + kSuffix.size() ||
        name.substr(0, kPrefix.size()) != kPrefix ||
        name.substr(name.size() - kSuffix.size()) != kSuffix) {
        return false;
    }
    const std::string_view digits =
        name.substr(kPrefix.size(), name.size() - kPrefix.size() - kSuffix.size());
    if (digits.size() > 19) {
        return false;
    }
    std::uint64_t value = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    segment_index = value;
    return true;
}

}  // namespace thermolog
