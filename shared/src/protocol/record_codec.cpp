#include "thermolog/protocol/record_codec.hpp"

#include "thermolog/protocol/byte_io.hpp"
#include "thermolog/protocol/crc32c.hpp"

namespace thermolog {

bool AcquisitionFrame::operator==(const AcquisitionFrame& other) const {
    return sequence == other.sequence && scheduled_monotonic_us == other.scheduled_monotonic_us &&
           acquired_monotonic_us == other.acquired_monotonic_us &&
           utc_timestamp_us == other.utc_timestamp_us &&
           timestamp_uncertainty_us == other.timestamp_uncertainty_us &&
           clock_status == other.clock_status && flags == other.flags &&
           fault_channel_mask == other.fault_channel_mask &&
           cold_junction_mc == other.cold_junction_mc && temperatures_mc == other.temperatures_mc &&
           status == other.status;
}

const char* to_string(DecodeError error) {
    switch (error) {
        case DecodeError::None:
            return "none";
        case DecodeError::Truncated:
            return "truncated";
        case DecodeError::UnknownRecordType:
            return "unknown_record_type";
        case DecodeError::UnsupportedVersion:
            return "unsupported_version";
        case DecodeError::BadChecksum:
            return "bad_checksum";
        case DecodeError::InvalidField:
            return "invalid_field";
        case DecodeError::BadMagic:
            return "bad_magic";
        case DecodeError::TrailingBytes:
            return "trailing_bytes";
    }
    return "unknown";
}

std::size_t encoded_size(const Record& record) {
    return record.type == RecordType::Frame ? kFrameRecordSize : kGapRecordSize;
}

std::size_t encode_frame(const AcquisitionFrame& frame, std::uint8_t* out, std::size_t capacity) {
    ByteWriter w(out, capacity);
    w.u8(static_cast<std::uint8_t>(RecordType::Frame));
    w.u8(kFrameFormatVersion);
    w.u8(static_cast<std::uint8_t>(kChannelCount));
    w.u16(frame.flags);
    w.u64(frame.sequence);
    w.i64(frame.scheduled_monotonic_us);
    w.i64(frame.acquired_monotonic_us);
    w.i64(frame.utc_timestamp_us);
    w.u32(frame.timestamp_uncertainty_us);
    w.u8(static_cast<std::uint8_t>(frame.clock_status));
    w.u16(frame.fault_channel_mask);
    w.i32(frame.cold_junction_mc);
    for (const std::int32_t t : frame.temperatures_mc) {
        w.i32(t);
    }
    for (const SensorStatus s : frame.status) {
        w.u8(static_cast<std::uint8_t>(s));
    }
    w.u8(0);
    if (!w.ok()) {
        return 0;
    }
    w.u32(crc32c(out, w.size()));
    return w.ok() ? w.size() : 0;
}

std::size_t encode_gap(const GapRecord& gap, std::uint8_t* out, std::size_t capacity) {
    ByteWriter w(out, capacity);
    w.u8(static_cast<std::uint8_t>(RecordType::Gap));
    w.u8(kGapFormatVersion);
    w.u64(gap.first_sequence);
    w.u32(gap.count);
    w.u8(static_cast<std::uint8_t>(gap.reason));
    if (!w.ok()) {
        return 0;
    }
    w.u32(crc32c(out, w.size()));
    return w.ok() ? w.size() : 0;
}

std::size_t encode_record(const Record& record, std::uint8_t* out, std::size_t capacity) {
    return record.type == RecordType::Frame ? encode_frame(record.frame, out, capacity)
                                            : encode_gap(record.gap, out, capacity);
}

namespace {

bool checksum_matches(const std::uint8_t* data, std::size_t record_size) {
    ByteReader trailer(data + record_size - 4, 4);
    return crc32c(data, record_size - 4) == trailer.u32();
}

RecordDecodeResult decode_frame(const std::uint8_t* data, std::size_t length,
                                AcquisitionFrame& out) {
    if (length < kFrameRecordSize) {
        return {DecodeError::Truncated, 0};
    }
    ByteReader r(data, kFrameRecordSize);
    r.u8();  // type, already checked
    if (r.u8() != kFrameFormatVersion) {
        return {DecodeError::UnsupportedVersion, 0};
    }
    if (!checksum_matches(data, kFrameRecordSize)) {
        return {DecodeError::BadChecksum, 0};
    }
    if (r.u8() != kChannelCount) {
        return {DecodeError::InvalidField, 0};
    }
    AcquisitionFrame frame;
    frame.flags = r.u16();
    frame.sequence = r.u64();
    frame.scheduled_monotonic_us = r.i64();
    frame.acquired_monotonic_us = r.i64();
    frame.utc_timestamp_us = r.i64();
    frame.timestamp_uncertainty_us = r.u32();
    const std::uint8_t clock = r.u8();
    frame.fault_channel_mask = r.u16();
    frame.cold_junction_mc = r.i32();
    for (auto& t : frame.temperatures_mc) {
        t = r.i32();
    }
    for (auto& s : frame.status) {
        const std::uint8_t raw = r.u8();
        if (!is_valid_sensor_status(raw)) {
            return {DecodeError::InvalidField, 0};
        }
        s = static_cast<SensorStatus>(raw);
    }
    r.u8();  // reserved
    if (!r.ok() || clock > kMaxClockSyncStatusValue ||
        (frame.flags & ~frame_flags::kKnownMask) != 0) {
        return {DecodeError::InvalidField, 0};
    }
    frame.clock_status = static_cast<ClockSyncStatus>(clock);
    out = frame;
    return {DecodeError::None, kFrameRecordSize};
}

RecordDecodeResult decode_gap(const std::uint8_t* data, std::size_t length, GapRecord& out) {
    if (length < kGapRecordSize) {
        return {DecodeError::Truncated, 0};
    }
    ByteReader r(data, kGapRecordSize);
    r.u8();
    if (r.u8() != kGapFormatVersion) {
        return {DecodeError::UnsupportedVersion, 0};
    }
    if (!checksum_matches(data, kGapRecordSize)) {
        return {DecodeError::BadChecksum, 0};
    }
    GapRecord gap;
    gap.first_sequence = r.u64();
    gap.count = r.u32();
    const std::uint8_t reason = r.u8();
    if (!r.ok() || gap.count == 0 || reason < kMinGapReasonValue || reason > kMaxGapReasonValue ||
        gap.first_sequence + gap.count < gap.first_sequence) {
        return {DecodeError::InvalidField, 0};
    }
    gap.reason = static_cast<GapReason>(reason);
    out = gap;
    return {DecodeError::None, kGapRecordSize};
}

}  // namespace

RecordDecodeResult decode_record(const std::uint8_t* data, std::size_t length, Record& out) {
    if (length < 2) {
        return {DecodeError::Truncated, 0};
    }
    switch (static_cast<RecordType>(data[0])) {
        case RecordType::Frame:
            out.type = RecordType::Frame;
            return decode_frame(data, length, out.frame);
        case RecordType::Gap:
            out.type = RecordType::Gap;
            return decode_gap(data, length, out.gap);
    }
    return {DecodeError::UnknownRecordType, 0};
}

}  // namespace thermolog
