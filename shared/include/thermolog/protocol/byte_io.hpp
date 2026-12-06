#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace thermolog {

// Explicit little-endian encoding helpers. Wire and journal formats never
// memcpy C++ structs, so they are independent of host endianness, struct
// padding and compiler ABI.
class ByteWriter {
public:
    ByteWriter(std::uint8_t* buffer, std::size_t capacity) : buffer_(buffer), capacity_(capacity) {}

    bool ok() const { return ok_; }
    std::size_t size() const { return offset_; }
    std::uint8_t* data() const { return buffer_; }

    void u8(std::uint8_t value) { put(&value, 1); }
    void u16(std::uint16_t value) { put_le(value, 2); }
    void u32(std::uint32_t value) { put_le(value, 4); }
    void u64(std::uint64_t value) { put_le(value, 8); }
    void i32(std::int32_t value) { u32(static_cast<std::uint32_t>(value)); }
    void i64(std::int64_t value) { u64(static_cast<std::uint64_t>(value)); }
    void bytes(const void* data, std::size_t length) { put(data, length); }

private:
    void put_le(std::uint64_t value, std::size_t width) {
        std::uint8_t tmp[8];
        for (std::size_t i = 0; i < width; ++i) {
            tmp[i] = static_cast<std::uint8_t>(value >> (8U * i));
        }
        put(tmp, width);
    }

    void put(const void* data, std::size_t length) {
        if (!ok_ || length > capacity_ - offset_) {
            ok_ = false;
            return;
        }
        if (length > 0) {
            std::memcpy(buffer_ + offset_, data, length);
        }
        offset_ += length;
    }

    std::uint8_t* buffer_;
    std::size_t capacity_;
    std::size_t offset_ = 0;
    bool ok_ = true;
};

class ByteReader {
public:
    ByteReader(const std::uint8_t* data, std::size_t length) : data_(data), length_(length) {}

    bool ok() const { return ok_; }
    std::size_t position() const { return offset_; }
    std::size_t remaining() const { return ok_ ? length_ - offset_ : 0; }
    const std::uint8_t* cursor() const { return data_ + offset_; }

    std::uint8_t u8() { return static_cast<std::uint8_t>(get_le(1)); }
    std::uint16_t u16() { return static_cast<std::uint16_t>(get_le(2)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(get_le(4)); }
    std::uint64_t u64() { return get_le(8); }
    std::int32_t i32() { return static_cast<std::int32_t>(u32()); }
    std::int64_t i64() { return static_cast<std::int64_t>(u64()); }

    void bytes(void* out, std::size_t length) {
        if (!ok_ || length > length_ - offset_) {
            ok_ = false;
            return;
        }
        if (length > 0) {
            std::memcpy(out, data_ + offset_, length);
        }
        offset_ += length;
    }

    void skip(std::size_t length) {
        if (!ok_ || length > length_ - offset_) {
            ok_ = false;
            return;
        }
        offset_ += length;
    }

private:
    std::uint64_t get_le(std::size_t width) {
        if (!ok_ || width > length_ - offset_) {
            ok_ = false;
            return 0;
        }
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < width; ++i) {
            value |= static_cast<std::uint64_t>(data_[offset_ + i]) << (8U * i);
        }
        offset_ += width;
        return value;
    }

    const std::uint8_t* data_;
    std::size_t length_;
    std::size_t offset_ = 0;
    bool ok_ = true;
};

}  // namespace thermolog
