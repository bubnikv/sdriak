#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace qmxserver {
    constexpr int kSampleRate = 48000;
    constexpr int kIqSamples = 512;
    constexpr uint8_t kIqChannel = 0;
    constexpr uint8_t kCatChannel = 1;

    using IqBlock = std::array<int16_t, 2 * kIqSamples>;

    // CAT SetFreq is the two-byte command ID 0 followed by a signed
    // little-endian 64-bit frequency in Hz.
    inline std::array<uint8_t, 10> encodeFrequency(int64_t frequency) {
        std::array<uint8_t, 10> command{};
        const auto hz = static_cast<uint64_t>(frequency);
        for (std::size_t i = 0; i < sizeof(hz); ++i) { command[2 + i] = uint8_t(hz >> (8 * i)); }
        return command;
    }
}
