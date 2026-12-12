#pragma once
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <string>
#include <fmt/format.h>
#include <utils/format_buffer.h>

namespace utils {
    // printf's spelling of inf and nan, which differs between C runtimes
    // ("-nan(ind)" on MSVC, "-nan" on glibc). Text derived from printf
    // output keeps it so labels stay as they were.
    inline std::string printfNonFinite(double value) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%f", value);
        return buf;
    }

    namespace detail {
        // Fixed-point text with trailing zeros and a bare decimal point removed.
        inline std::string trimmedFixed(double value, int decimals) {
            if (!std::isfinite(value)) { return utils::printfNonFinite(value); }
            std::string str = fmt::format("{:.{}f}", value, decimals);
            int len = (int)str.size() - 1;
            while ((str[len] == '0' || str[len] == '.') && len > 0) {
                len--;
                if (str[len] == '.') {
                    len--;
                    break;
                }
            }
            str.resize(len + 1);
            return str;
        }
    }

    // Six decimals scaled to MHz, kHz or Hz with trailing zeros removed:
    // 7100000 -> "7.1MHz", 1000 -> "1kHz".
    inline std::string formatFreq(double freq) {
        if (freq >= 1000000.0) { return detail::trimmedFixed(freq / 1000000.0, 6) + "MHz"; }
        if (freq >= 1000.0) { return detail::trimmedFixed(freq / 1000.0, 6) + "kHz"; }
        return detail::trimmedFixed(freq, 6) + "Hz";
    }

    // Unit suffixes for formatScaled(), including any separating space.
    struct ScaledUnits {
        const char* mega;
        const char* kilo;
        const char* one;
    };

    // Hertz as spelled in the source modules' sample-rate and bandwidth
    // lists, and samples per second as in the IQ exporter's list.
    inline constexpr ScaledUnits kHertzUnits{"MHz", "KHz", "Hz"};
    inline constexpr ScaledUnits kSampleRateUnits{" MS/s", " KS/s", " S/s"};

    // Scales a sample rate or bandwidth to mega, kilo or one and prints a
    // fixed number of decimals: 2400000 -> "2.4MHz", 250000 -> "250.0KHz".
    inline std::string formatScaled(double value, const ScaledUnits& units = kHertzUnits, int decimals = 1) {
        if (value >= 1000000.0) { return fmt::format("{:.{}f}{}", value / 1000000.0, decimals, units.mega); }
        if (value >= 1000.0) { return fmt::format("{:.{}f}{}", value / 1000.0, decimals, units.kilo); }
        return fmt::format("{:.{}f}{}", value, decimals, units.one);
    }

    // Spectrum scale and VFO tooltip label: six significant digits scaled to
    // K, M or G. Anything else (1e12 and above, inf, nan) prints unscaled.
    // The label is cut to fit and always terminated.
    template <std::size_t N>
    inline const char* formatScaledLabel(double freq, char (&buf)[N]) {
        const double freqAbs = std::fabs(freq);
        if (freqAbs < 1000.0) { return formatTo(buf, "{:.6g}", freq); }
        if (freqAbs < 1000000.0) { return formatTo(buf, "{:.6g}K", freq / 1000.0); }
        if (freqAbs < 1000000000.0) { return formatTo(buf, "{:.6g}M", freq / 1000000.0); }
        if (freqAbs < 1000000000000.0) { return formatTo(buf, "{:.6g}G", freq / 1000000000.0); }
        return formatTo(buf, "{:.6g}", freq);
    }
}
