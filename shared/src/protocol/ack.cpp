#include "thermolog/protocol/ack.hpp"

#include "thermolog/protocol/byte_io.hpp"
#include "thermolog/protocol/crc32c.hpp"

namespace thermolog {

std::size_t encode_ack(const AckMessage& ack, std::uint8_t* out, std::size_t capacity) {
    ByteWriter w(out, capacity);
    w.u32(kAckMagic);
    w.u8(kAckVersion);
    w.u8(0);
    w.u16(0);
    w.u64(ack.boot_id);
    w.u64(ack.next_expected_sequence);
    if (!w.ok()) {
        return 0;
    }
    w.u32(crc32c(out, w.size()));
    return w.ok() ? w.size() : 0;
}

DecodeError decode_ack(const std::uint8_t* data, std::size_t length, AckMessage& out) {
    if (data == nullptr || length < kAckSize) {
        return DecodeError::Truncated;
    }
    if (length > kAckSize) {
        return DecodeError::TrailingBytes;
    }
    ByteReader r(data, length);
    if (r.u32() != kAckMagic) {
        return DecodeError::BadMagic;
    }
    if (r.u8() != kAckVersion) {
        return DecodeError::UnsupportedVersion;
    }
    ByteReader trailer(data + kAckSize - 4, 4);
    if (crc32c(data, kAckSize - 4) != trailer.u32()) {
        return DecodeError::BadChecksum;
    }
    r.skip(3);
    AckMessage ack;
    ack.boot_id = r.u64();
    ack.next_expected_sequence = r.u64();
    if (!r.ok()) {
        return DecodeError::Truncated;
    }
    out = ack;
    return DecodeError::None;
}

}  // namespace thermolog
