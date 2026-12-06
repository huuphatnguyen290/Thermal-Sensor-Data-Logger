#include "thermolog/sensor/ads131m08.hpp"

#include "thermolog/sensor/adc_scaling.hpp"

namespace thermolog::ads131m08 {

std::uint16_t read_register_command(std::uint8_t address, std::uint8_t count) {
    // 101a aaaa annn nnnn: n = count - 1.
    return static_cast<std::uint16_t>(0xA000U | ((address & 0x3FU) << 7) | ((count - 1U) & 0x7FU));
}

std::uint16_t write_register_command(std::uint8_t address, std::uint8_t count) {
    // 011a aaaa annn nnnn.
    return static_cast<std::uint16_t>(0x6000U | ((address & 0x3FU) << 7) | ((count - 1U) & 0x7FU));
}

bool is_ads131m08_id(std::uint16_t id_register) {
    return (id_register & 0xFF00U) == 0x2800U;
}

std::uint32_t osr_value(Osr osr) {
    switch (osr) {
        case Osr::X128:
            return 128;
        case Osr::X256:
            return 256;
        case Osr::X512:
            return 512;
        case Osr::X1024:
            return 1024;
        case Osr::X2048:
            return 2048;
        case Osr::X4096:
            return 4096;
        case Osr::X8192:
            return 8192;
        case Osr::X16256:
            return 16256;
    }
    return 1024;
}

double data_rate_hz(double clkin_hz, Osr osr) {
    return clkin_hz / 2.0 / static_cast<double>(osr_value(osr));
}

double group_delay_us(double clkin_hz, Osr osr) {
    return 1.5e6 / data_rate_hz(clkin_hz, osr);
}

std::uint16_t clock_register(std::uint8_t channel_enable_mask, Osr osr, PowerMode power) {
    return static_cast<std::uint16_t>((static_cast<unsigned>(channel_enable_mask) << 8) |
                                      (static_cast<unsigned>(osr) << 2) |
                                      static_cast<unsigned>(power));
}

bool gain_code(unsigned gain, std::uint8_t& code) {
    for (std::uint8_t c = 0; c < 8; ++c) {
        if ((1U << c) == gain) {
            code = c;
            return true;
        }
    }
    return false;
}

std::uint16_t gain_register(std::uint8_t code) {
    const unsigned c = code & 0x7U;
    return static_cast<std::uint16_t>(c | (c << 4) | (c << 8) | (c << 12));
}

std::uint16_t crc16_ccitt(const std::uint8_t* data, std::size_t length, std::uint16_t initial) {
    // Unsigned arithmetic throughout: shifting a uint16_t promotes it to int.
    unsigned crc = initial;
    for (std::size_t i = 0; i < length; ++i) {
        crc ^= static_cast<unsigned>(data[i]) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000U) != 0 ? ((crc << 1) ^ 0x1021U) : (crc << 1);
            crc &= 0xFFFFU;
        }
    }
    return static_cast<std::uint16_t>(crc);
}

std::array<std::uint8_t, kFrameBytes> command_frame(std::uint16_t command) {
    std::array<std::uint8_t, kFrameBytes> frame{};
    frame[0] = static_cast<std::uint8_t>(command >> 8);
    frame[1] = static_cast<std::uint8_t>(command & 0xFFU);
    return frame;
}

DataFrame decode_frame(const std::uint8_t (&bytes)[kFrameBytes]) {
    DataFrame out;
    auto word = [&](std::size_t index) {
        const std::size_t i = index * kWordBytes;
        return (static_cast<std::uint32_t>(bytes[i]) << 16) |
               (static_cast<std::uint32_t>(bytes[i + 1]) << 8) | bytes[i + 2];
    };
    out.status = static_cast<std::uint16_t>(word(0) >> 8);
    for (std::size_t ch = 0; ch < kChannels; ++ch) {
        out.codes[ch] = sign_extend(word(1 + ch), 24);
    }
    const auto received = static_cast<std::uint16_t>(word(kFrameWords - 1) >> 8);
    out.crc_ok = crc16_ccitt(bytes, (kFrameWords - 1) * kWordBytes) == received;
    return out;
}

}  // namespace thermolog::ads131m08

namespace thermolog::tmp117 {

double raw_to_celsius(std::uint16_t raw) {
    return static_cast<double>(static_cast<std::int16_t>(raw)) * 0.0078125;
}

}  // namespace thermolog::tmp117
