#pragma once
// IMA ADPCM decoding as KiwiSDR codes its waterfall (and its compressed audio):
// rx/csdr/ima_adpcm.cpp in jks-prv/KiwiSDR, taken from csdr. 4-bit codes, two
// to a byte with the low nibble first; the predictor starts at 0 with step
// index 0 and is clamped to the stream's value range.

#include <cstddef>
#include <cstdint>

namespace ima_adpcm {

    class Decoder {
    public:
        // Values are clamped to [lo, hi]: 0..255 for waterfall bytes,
        // -32768..32767 for audio.
        Decoder(int lo, int hi) : m_lo(lo), m_hi(hi) {}

        void reset() {
            m_previous = 0;
            m_index = 0;
        }

        int decode(uint8_t code) {
            static constexpr int kStep[89] = {
                7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34,
                37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
                157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494,
                544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552,
                1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026,
                4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
                11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
                27086, 29794, 32767
            };
            static constexpr int kIndexAdjust[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
            code &= 0x0F;
            const int step = kStep[m_index];
            int difference = step >> 3;
            if (code & 1) { difference += step >> 2; }
            if (code & 2) { difference += step >> 1; }
            if (code & 4) { difference += step; }
            if (code & 8) { difference = -difference; }
            m_previous += difference;
            if (m_previous > m_hi) { m_previous = m_hi; }
            else if (m_previous < m_lo) { m_previous = m_lo; }
            m_index += kIndexAdjust[code];
            if (m_index < 0) { m_index = 0; }
            else if (m_index > 88) { m_index = 88; }
            return m_previous;
        }

    private:
        int m_lo, m_hi;
        int m_previous = 0;
        int m_index = 0;
    };

    // Decodes `bytes` packed bytes into 2 * bytes values of 0..255, from a
    // fresh state (KiwiSDR resets it for every waterfall line).
    inline void decodeU8(const uint8_t* in, size_t bytes, uint8_t* out) {
        Decoder decoder(0, 255);
        for (size_t i = 0; i < bytes; i++) {
            out[2 * i] = (uint8_t)decoder.decode(in[i] & 0x0F);
            out[2 * i + 1] = (uint8_t)decoder.decode(in[i] >> 4);
        }
    }

}
