#include "test_support.h"

#include <dsp/compression/sample_stream_compressor.h>
#include <dsp/compression/sample_stream_decompressor.h>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace {

using test_support::expect;
using Compressor = dsp::compression::SampleStreamCompressor;
using Decompressor = dsp::compression::SampleStreamDecompressor;

struct Packet {
    float scaler;
    std::vector<dsp::complex_t> decoded;
};

Packet roundTrip(const std::vector<dsp::complex_t>& in, dsp::compression::PCMType type) {
    const int count = (int)in.size();
    std::vector<uint8_t> packet(Decompressor::HEADER_SIZE + in.size() * sizeof(dsp::complex_t));
    const int bytes = Compressor::process(count, type, in.data(), packet.data());
    expect(bytes == Decompressor::HEADER_SIZE + count * Decompressor::bytesPerSample((uint16_t)type), "wrong packet size");

    Packet p;
    p.scaler = *(const float*)&packet[4];
    p.decoded.resize(in.size());
    Decompressor::decode(*(const uint16_t*)&packet[2], p.scaler, &packet[Decompressor::HEADER_SIZE], p.decoded.data(), count);
    return p;
}

// Every sample must survive to within one step of the block's scale. One step
// and not half, because a positive peak at full scale saturates one step low.
void expectAccurate(const std::vector<dsp::complex_t>& in, float peak, const std::string& what) {
    for (auto type : { dsp::compression::PCM_TYPE_I8, dsp::compression::PCM_TYPE_I16 }) {
        const float step = peak / (type == dsp::compression::PCM_TYPE_I8 ? 128.0f : 32768.0f);
        const Packet p = roundTrip(in, type);
        const std::string name = what + (type == dsp::compression::PCM_TYPE_I8 ? ", I8" : ", I16");
        expect(p.scaler == peak, (name + ": block is not scaled by its largest magnitude").c_str());
        for (size_t i = 0; i < in.size(); i++) {
            // Written so that NaN fails as well.
            const bool ok = std::fabs(p.decoded[i].re - in[i].re) <= step * 1.01f && std::fabs(p.decoded[i].im - in[i].im) <= step * 1.01f;
            expect(ok, (name + ": sample " + std::to_string(i) + " was distorted").c_str());
        }
    }
}

// A quiet tone with one strong component at `at`, sign and channel chosen by
// the caller. Odd lengths and all positions cover every lane of the peak search.
void testPeakOfEitherSign() {
    for (int count : { 1, 2, 3, 7, 8, 33 }) {
        for (int at = 0; at < count * 2; at++) {
            for (float peak : { 0.75f, -0.75f }) {
                std::vector<dsp::complex_t> in(count);
                for (int i = 0; i < count; i++) { in[i] = { 0.1f * std::cos(0.7f * i), 0.1f * std::sin(0.7f * i) }; }
                ((float*)in.data())[at] = peak;
                expectAccurate(in, 0.75f, std::string(peak < 0 ? "negative" : "positive") + " peak at " + std::to_string(at) + " of " + std::to_string(count * 2));
            }
        }
    }
}

// A block with no positive value at all, as a DC offset produces.
void testAllNegativeBlock() {
    std::vector<dsp::complex_t> in(100);
    for (int i = 0; i < 100; i++) { in[i] = { -0.2f - 0.003f * i, -0.25f }; }
    expectAccurate(in, 0.2f + 0.003f * 99, "all-negative block");
}

void testSilentBlock() {
    const std::vector<dsp::complex_t> in(100, { 0.0f, 0.0f });
    for (auto type : { dsp::compression::PCM_TYPE_I8, dsp::compression::PCM_TYPE_I16 }) {
        const Packet p = roundTrip(in, type);
        expect(std::isfinite(p.scaler) && p.scaler > 0.0f, "silent block has an unusable scaler");
        for (const auto& s : p.decoded) { expect(s.re == 0.0f && s.im == 0.0f, "silent block did not decode to silence"); }
    }
}

void testFloatIsUnchanged() {
    const std::vector<dsp::complex_t> in = { { 0.5f, -0.75f }, { -1.5f, 0.0f } };
    const Packet p = roundTrip(in, dsp::compression::PCM_TYPE_F32);
    for (size_t i = 0; i < in.size(); i++) { expect(p.decoded[i].re == in[i].re && p.decoded[i].im == in[i].im, "F32 samples changed"); }
}

} // namespace

int main() {
    return test_support::run("sample_stream_compressor_tests", [] {
        testPeakOfEitherSign();
        testAllNegativeBlock();
        testSilentBlock();
        testFloatIsUnchanged();
    });
}
