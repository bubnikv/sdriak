#pragma once

// Sample rate limits and hints for libmirisdr-6 baseband streams, from its
// doc/c-api.md ("Which rates", "USB transfers and the highest rates",
// "Decimation bypass"). Kept free of mirisdr.h so it can be tested offline.
// Indices follow the module's menus: transfer Default/ISOC/ISOC1/ISOC2/BULK,
// format AUTO/252_S16/336_S16/384_S16/504_S16/504_S8, bypass AUTO/OFF/ON.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace mirisdr_source {
    struct RateRange {
        uint32_t lo = 0;
        uint32_t hi = 0;

        // No rate fits, as with the decimation bypass forced on (2.6 MS/s at
        // least) over a transfer and format carrying less.
        bool empty() const { return lo > hi; }
    };

    constexpr uint32_t kZeroIfMinRate = 1300000;
    constexpr uint32_t kBypassMinRate = 2600000;
    constexpr uint32_t kNoBypassMaxRate = 15000000;
    constexpr uint32_t kMaxRate = 30000000;
    // Total decimation stays under 512, which sets each low IF's lowest rate.
    constexpr uint32_t kMaxDecimation = 512;

    // The converter rate the library prefers for a low IF: 4 x IF where that is at
    // most 7 Msps, else the least the IF takes. 0 for zero IF or an unknown IF.
    inline uint32_t lowIfConverterRate(uint32_t ifHz) {
        switch (ifHz) {
        case 450000: return 1800000;
        case 1620000: return 6480000;
        case 2048000: return 6758400;
        default: return 0;
        }
    }

    // Bytes per second a transfer carries. Default is bulk on Windows and
    // isochronous elsewhere; bulk is bounded by the receiver's own ~56 MB/s.
    inline uint64_t usbCapacity(int transfer) {
        if (transfer == 0) {
#ifdef _WIN32
            transfer = 4;
#else
            transfer = 1;
#endif
        }
        switch (transfer) {
        case 1: return 24576000;
        case 2: return 8192000;
        case 3: return 16384000;
        default: return 56000000;
        }
    }

    // Samples per 1 kB USB packet. AUTO can fall back to the 8-bit formats' 504.
    inline uint32_t samplesPerPacket(int format) {
        constexpr std::array<uint32_t, 6> samples{{504, 252, 336, 384, 504, 504}};
        return samples[std::clamp(format, 0, static_cast<int>(samples.size()) - 1)];
    }

    inline RateRange zeroIfRange(int transfer, int format, int bypass) {
        RateRange range;
        range.lo = bypass == 2 ? kBypassMinRate : kZeroIfMinRate;
        range.hi = bypass == 1 ? kNoBypassMaxRate : kMaxRate;
        const uint64_t usb = usbCapacity(transfer) * samplesPerPacket(format) / 1024;
        range.hi = static_cast<uint32_t>(std::min<uint64_t>(range.hi, usb));
        return range;
    }

    // The output rates a baseband stream takes. ifHz: -1 automatic (zero IF from
    // 1.3 Msps, a low IF below), 0 zero IF, else a low IF. With one converter the
    // low IF's span halves.
    inline RateRange rateRange(int ifHz, bool oneConverter, int transfer, int format, int bypass) {
        const RateRange zero = zeroIfRange(transfer, format, bypass);
        if (ifHz == 0) { return zero; }
        if (ifHz < 0) { return {lowIfConverterRate(450000) / kMaxDecimation + 1, zero.hi}; }
        const auto low = static_cast<uint32_t>(ifHz);
        RateRange range;
        range.lo = lowIfConverterRate(low) / kMaxDecimation + 1;
        range.hi = std::min<uint32_t>(4 * low, zero.hi) / (oneConverter ? 2 : 1);
        return range;
    }

    // The rates that need neither the NCO nor the resampler: the converters at
    // exactly 4 x IF, halved, down to the IF's lowest. Only 450 and 1620 kHz have
    // them: 4 x 2048 kHz is past the converters' best.
    inline std::vector<uint32_t> cheapRates(uint32_t ifHz, bool oneConverter) {
        std::vector<uint32_t> rates;
        if (ifHz != 450000 && ifHz != 1620000) { return rates; }
        const uint32_t lowest = lowIfConverterRate(ifHz) / kMaxDecimation + 1;
        uint32_t rate = 4 * ifHz;
        if (oneConverter) { rate /= 2; }
        for (;;) {
            if (rate < lowest) { break; }
            rates.push_back(rate);
            if (rate % 2) { break; }
            rate /= 2;
        }
        return rates;
    }

    inline std::string formatRate(uint32_t rate) {
        char text[32];
        if (rate >= 1000000) { std::snprintf(text, sizeof(text), "%.6g MS/s", rate / 1e6); }
        else if (rate >= 1000) { std::snprintf(text, sizeof(text), "%.6g kS/s", rate / 1e3); }
        else { std::snprintf(text, sizeof(text), "%u S/s", static_cast<unsigned>(rate)); }
        return text;
    }
}
