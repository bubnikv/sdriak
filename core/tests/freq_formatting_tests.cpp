#include <utils/freq_formatting.h>
#include <utils/proto/http.h>
#include <utils/hrfreq.h>
#include <utils/format_buffer.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <cstdint>
#include <vector>

namespace {
    int failures = 0;

    void expectEqual(const std::string& actual, const std::string& expected, const char* what) {
        if (actual == expected) { return; }
        std::cerr << what << ": expected \"" << expected << "\", got \"" << actual << "\"\n";
        ++failures;
    }

    // The printf form the label formatter replaced, for the in-range scales.
    std::string printfLabel(double freq) {
        char buf[128];
        const double freqAbs = std::fabs(freq);
        if (freqAbs < 1000) { std::snprintf(buf, sizeof buf, "%.6g", freq); }
        else if (freqAbs < 1000000) { std::snprintf(buf, sizeof buf, "%.6gK", freq / 1000.0); }
        else if (freqAbs < 1000000000) { std::snprintf(buf, sizeof buf, "%.6gM", freq / 1000000.0); }
        else { std::snprintf(buf, sizeof buf, "%.6gG", freq / 1000000000.0); }
        return buf;
    }

    void testScaledLabel() {
        const double samples[] = { 0.0, 1.5, -999.0, 1000.0, 12345.678, -250000.0, 999999.5, 1e6, 7100000.25,
                                   145500000.0, -2.4e9, 5.8e9, 999999999999.0, 0.000123 };
        for (double freq : samples) {
            char buf[100];
            expectEqual(utils::formatScaledLabel(freq, buf), printfLabel(freq), "label matches printf");
        }

        char buf[32];
        expectEqual(utils::formatScaledLabel(1e12, buf), "1e+12", "1 THz falls back to unscaled");
        expectEqual(utils::formatScaledLabel(-3.5e15, buf), "-3.5e+15", "negative above 1 THz");
        expectEqual(utils::formatScaledLabel(std::numeric_limits<double>::infinity(), buf), "inf", "infinity");
        expectEqual(utils::formatScaledLabel(-std::numeric_limits<double>::infinity(), buf), "-inf", "negative infinity");
        expectEqual(utils::formatScaledLabel(std::numeric_limits<double>::quiet_NaN(), buf), "nan", "nan");

        // A short buffer is cut and still terminated.
        char tiny[4];
        std::memset(tiny, 'x', sizeof tiny);
        expectEqual(utils::formatScaledLabel(123456.0, tiny), "123", "truncated label");
    }

    void testBandwidth() {
        expectEqual(utils::formatBandwidth(2400000.0), "2.4MHz", "MHz");
        expectEqual(utils::formatBandwidth(250000.0), "250.0KHz", "KHz");
        expectEqual(utils::formatBandwidth(500.0), "500.0Hz", "Hz");
        expectEqual(utils::formatBandwidth(2560000.0), "2.6MHz", "one decimal rounds");
        expectEqual(utils::formatBandwidth(2560000.0, utils::kBandwidthUnits, 2), "2.56MHz", "two decimals");
        expectEqual(utils::formatBandwidth(3000.0, utils::kSampleRateUnits), "3.0 KS/s", "sample-rate units");
        expectEqual(utils::formatBandwidth(10000000.0, utils::kSampleRateUnits), "10.0 MS/s", "MS/s");
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.1lfMHz", 61440000.0 / 1000000.0);
        expectEqual(utils::formatBandwidth(61440000.0), buf, "matches printf");
    }

    // The printf implementations these helpers replaced, verbatim apart from
    // buffer sizes large enough for every sample below.
    std::string printfFormatFreq(double freq) {
        char str[512];
        const char* unit = "Hz";
        double value = freq;
        if (freq >= 1000000.0) { value = freq / 1000000.0; unit = "MHz"; }
        else if (freq >= 1000.0) { value = freq / 1000.0; unit = "kHz"; }
        std::snprintf(str, sizeof str, "%.06lf", value);
        int len = std::strlen(str) - 1;
        while ((str[len] == '0' || str[len] == '.') && len > 0) {
            len--;
            if (str[len] == '.') {
                len--;
                break;
            }
        }
        return std::string(str).substr(0, len + 1) + unit;
    }

    std::string printfHrfreq(double freq) {
        int maxDecimals = 0;
        const char* suffix = "Hz";
        if (freq >= 1e9) { freq /= 1e9; maxDecimals = 9; suffix = "GHz"; }
        else if (freq >= 1e6) { freq /= 1e6; maxDecimals = 6; suffix = "MHz"; }
        else if (freq >= 1e3) { freq /= 1e3; maxDecimals = 3; suffix = "kHz"; }
        char numBuf[512];
        int numLen = std::snprintf(numBuf, sizeof numBuf, "%0.*lf", maxDecimals, freq);
        if (maxDecimals) {
            for (int i = numLen - 1; i >= 0; i--) {
                bool dot = (numBuf[i] == '.');
                if (numBuf[i] != '0' && !dot) { break; }
                numBuf[i] = 0;
                if (dot) { break; }
            }
        }
        return std::string(numBuf) + suffix;
    }

    // Deterministic samples: decades from 1e-9 to 1e15 with awkward
    // mantissas, rounding ties at each precision, signs, zeros, inf and nan.
    std::vector<double> equivalenceSamples() {
        std::vector<double> samples = { 0.0, -0.0, 1.0, 999.0, 1000.0, 999999.0, 1000000.0, 7100000.25, 145500000.0,
                                        1e9, 2.4e9, 999999999.9999995, 0.0000005, 0.0000015, 0.0000025, 1.0000005,
                                        2.5, 0.05, 0.15, 0.25, 0.35, 1234.5675, 1234.5685, 999.9999995, 999999.9999995,
                                        std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
                                        std::numeric_limits<double>::quiet_NaN(), -std::numeric_limits<double>::quiet_NaN(),
                                        std::numeric_limits<double>::denorm_min(), std::numeric_limits<double>::min() };
        uint64_t state = 0x9E3779B97F4A7C15ull;
        for (int i = 0; i < 20000; i++) {
            state ^= state << 13; state ^= state >> 7; state ^= state << 17;
            const double mantissa = 1.0 + double(state >> 11) / double(1ull << 53) * 9.0;
            const int decade = int(state % 25) - 9;
            const double value = mantissa * std::pow(10.0, decade);
            samples.push_back((state & (1ull << 20)) ? -value : value);
            // Values one ulp around a tie at six decimals.
            const double tie = std::floor(value * 1e6) / 1e6 + 5e-7;
            samples.push_back(tie);
            samples.push_back(std::nextafter(tie, 0.0));
            samples.push_back(std::nextafter(tie, 1e300));
        }
        return samples;
    }

    void testPrintfEquivalence() {
        int mismatches = 0;
        for (double value : equivalenceSamples()) {
            if (utils::formatFreq(value) != printfFormatFreq(value) && mismatches++ < 5) {
                std::cerr << "formatFreq(" << value << "): \"" << utils::formatFreq(value) << "\" vs printf \""
                          << printfFormatFreq(value) << "\"\n";
            }
            if (hrfreq::toString(value) != printfHrfreq(value) && mismatches++ < 5) {
                std::cerr << "hrfreq::toString(" << value << "): \"" << hrfreq::toString(value) << "\" vs printf \""
                          << printfHrfreq(value) << "\"\n";
            }
            // SNR meter readouts are floats promoted to double.
            const float level = (float)value;
            char expected[512], actual[32];
            std::snprintf(expected, sizeof expected, "%+.1f dB", level);
            if (std::isfinite(level) && std::strlen(expected) < sizeof actual &&
                std::string(utils::formatTo(actual, "{:+.1f} dB", (double)level)) != expected && mismatches++ < 5) {
                std::cerr << "dB readout(" << level << "): \"" << actual << "\" vs printf \"" << expected << "\"\n";
            }
            std::snprintf(expected, sizeof expected, "%.1f dB", level);
            if (std::isfinite(level) && std::strlen(expected) < sizeof actual &&
                std::string(utils::formatTo(actual, "{:.1f} dB", (double)level)) != expected && mismatches++ < 5) {
                std::cerr << "SNR readout(" << level << "): \"" << actual << "\" vs printf \"" << expected << "\"\n";
            }
            // Integer axis labels.
            const int line = std::isfinite(value) ? (int)std::fmod(value, 1e9) : 0;
            std::snprintf(expected, sizeof expected, "%d", line);
            if (std::string(utils::formatTo(actual, "{}", line)) != expected && mismatches++ < 5) {
                std::cerr << "axis label(" << line << "): \"" << actual << "\" vs printf \"" << expected << "\"\n";
            }
        }
        if (mismatches) {
            std::cerr << mismatches << " printf mismatch(es)\n";
            ++failures;
        }
    }

    void testFormatTo() {
        char buf[6];
        expectEqual(utils::formatTo(buf, "{} dB", 12), "12 dB", "fits");
        expectEqual(utils::formatTo(buf, "{} dB", 123456), "12345", "cut and terminated");
    }

    void testChunkHeader() {
        expectEqual(net::http::ChunkHeader(0).serialize(), "0\r\n", "empty chunk");
        expectEqual(net::http::ChunkHeader(0xABCDEF).serialize(), "ABCDEF\r\n", "uppercase hex chunk size");
    }
}

int main() {
    testScaledLabel();
    testBandwidth();
    testChunkHeader();
    testPrintfEquivalence();
    testFormatTo();
    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "freq_formatting_tests passed\n";
    return 0;
}
