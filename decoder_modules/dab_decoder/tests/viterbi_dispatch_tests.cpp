// Every Viterbi tier the CPU runs decodes the same noisy DAB mother-code
// stream to the same bits and path metric, and recovers the encoded data.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>

#include "viterbi/convolutional_encoder_shift_register.h"
#include "viterbi_dispatch.h"

namespace {
    constexpr std::size_t kConstraintLength = 7;
    constexpr std::size_t kCodeRate = 4;
    constexpr std::size_t kDataBytes = 96;
    constexpr std::size_t kTailBits = kConstraintLength - 1;
    const uint8_t kPolynomials[kCodeRate] = {109, 79, 83, 109};

    struct Result {
        std::vector<uint8_t> bytes;
        uint64_t error;
    };

    Result decode(DAB_Viterbi_Decoder_Internal& decoder, const std::vector<viterbi_bit_t>& symbols) {
        const uint8_t keepAll[] = {uint8_t(kCodeRate)};
        decoder.set_traceback_length(kDataBytes * 8);
        decoder.reset(0);
        decoder.update(symbols, keepAll, symbols.size());
        Result result{std::vector<uint8_t>(kDataBytes), 0};
        result.error = decoder.chainback(result.bytes, 0);
        return result;
    }
}

int main() {
    std::mt19937 random(12345);
    std::vector<uint8_t> data(kDataBytes);
    for (auto& byte : data) { byte = uint8_t(random()); }

    // Encode the data and one zero byte, of which the first six bits flush
    // the encoder back to state 0.
    ConvolutionalEncoder_ShiftRegister<uint16_t> encoder(kConstraintLength, kCodeRate, kPolynomials);
    std::vector<uint8_t> coded((kDataBytes + 1) * kCodeRate);
    for (std::size_t i = 0; i <= kDataBytes; ++i) {
        encoder.consume_byte(i < kDataBytes ? data[i] : 0, &coded[i * kCodeRate]);
    }

    // Bit 1 maps to +A and bit 0 to -A, as DAB-Radio's demodulator does.
    std::normal_distribution<float> noise(0.0f, 60.0f);
    std::vector<viterbi_bit_t> symbols((kDataBytes * 8 + kTailBits) * kCodeRate);
    for (std::size_t k = 0; k < symbols.size(); ++k) {
        const bool bit = (coded[k / 8] >> (k % 8)) & 1;
        const float value = (bit ? 64.0f : -64.0f) + noise(random);
        symbols[k] = viterbi_bit_t(value > 127.0f ? 127.0f : value < -127.0f ? -127.0f : value);
    }

    const int supported = dab_viterbi_supported_tier();
    const char* names[] = {"scalar", "SSE4.1", "AVX2"};
    std::vector<Result> results;
    results.push_back(decode(*dab_viterbi_create_scalar(), symbols));
    if (supported >= 1) { results.push_back(decode(*dab_viterbi_create_sse41(), symbols)); }
    if (supported >= 2) { results.push_back(decode(*dab_viterbi_create_avx2(), symbols)); }

    int failures = 0;
    if (results[0].bytes != data) {
        std::printf("FAIL: scalar decoder did not recover the data\n");
        ++failures;
    }
    for (std::size_t i = 1; i < results.size(); ++i) {
        if (results[i].bytes != results[0].bytes || results[i].error != results[0].error) {
            std::printf("FAIL: %s differs from scalar (error %llu vs %llu)\n", names[i],
                        (unsigned long long)results[i].error, (unsigned long long)results[0].error);
            ++failures;
        }
    }
    std::printf("%s: %zu tier(s) checked, path error %llu\n", failures ? "FAILED" : "OK", results.size(),
                (unsigned long long)results[0].error);

    // Informational: decoding time per tier.
    using Factory = std::unique_ptr<DAB_Viterbi_Decoder_Internal> (*)();
    const Factory factories[] = {dab_viterbi_create_scalar, dab_viterbi_create_sse41, dab_viterbi_create_avx2};
    for (int tier = 0; tier <= supported; ++tier) {
        auto decoder = factories[tier]();
        constexpr int kRounds = 200;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < kRounds; ++i) { decode(*decoder, symbols); }
        const std::chrono::duration<double, std::micro> elapsed = std::chrono::steady_clock::now() - start;
        std::printf("%-7s %8.1f us per %zu-bit block\n", names[tier], elapsed.count() / kRounds, kDataBytes * 8);
    }
    return failures ? 1 : 0;
}
