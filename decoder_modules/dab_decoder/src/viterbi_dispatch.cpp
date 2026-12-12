#include "viterbi_dispatch.h"

#include "dab/algorithms/dab_viterbi_decoder.h"
#include <utils/flog.h>

#if defined(_MSC_VER)
#include <intrin.h>
#include <immintrin.h>
#else
#include <cpuid.h>
#endif

DAB_Viterbi_Decoder_Internal::~DAB_Viterbi_Decoder_Internal() = default;

namespace {
    enum class Tier { Scalar, Sse41, Avx2 };

    void cpuid(unsigned leaf, unsigned subleaf, unsigned regs[4]) {
#if defined(_MSC_VER)
        int out[4];
        __cpuidex(out, int(leaf), int(subleaf));
        for (int i = 0; i < 4; ++i) { regs[i] = unsigned(out[i]); }
#else
        __cpuid_count(leaf, subleaf, regs[0], regs[1], regs[2], regs[3]);
#endif
    }

    uint64_t enabledXsaveFeatures() {
#if defined(_MSC_VER)
        return _xgetbv(0);
#else
        uint32_t eax, edx;
        __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
        return (uint64_t(edx) << 32) | eax;
#endif
    }

    Tier detectTier() {
        unsigned regs[4];
        cpuid(0, 0, regs);
        const unsigned maxLeaf = regs[0];
        if (maxLeaf < 1) { return Tier::Scalar; }
        cpuid(1, 0, regs);
        const bool sse41 = regs[2] & (1u << 19);
        const bool osxsave = regs[2] & (1u << 27);
        const bool avx = regs[2] & (1u << 28);
        // AVX2 also needs the OS to save the YMM registers (XCR0 bits 1 and 2).
        if (maxLeaf >= 7 && osxsave && avx && (enabledXsaveFeatures() & 6) == 6) {
            cpuid(7, 0, regs);
            if (regs[1] & (1u << 5)) { return Tier::Avx2; }
        }
        return sse41 ? Tier::Sse41 : Tier::Scalar;
    }

    Tier selectedTier() {
        static const Tier tier = [] {
            const Tier detected = detectTier();
            flog::info("DAB decoder: Viterbi decoder uses {}",
                       detected == Tier::Avx2 ? "AVX2" : detected == Tier::Sse41 ? "SSE4.1" : "scalar code");
            return detected;
        }();
        return tier;
    }
}

int dab_viterbi_supported_tier() {
    return static_cast<int>(detectTier());
}

DAB_Viterbi_Decoder::DAB_Viterbi_Decoder() : m_depunctured_symbols(), m_accumulated_error(0) {
    switch (selectedTier()) {
    case Tier::Avx2: m_decoder = dab_viterbi_create_avx2(); break;
    case Tier::Sse41: m_decoder = dab_viterbi_create_sse41(); break;
    default: m_decoder = dab_viterbi_create_scalar(); break;
    }
}

DAB_Viterbi_Decoder::~DAB_Viterbi_Decoder() = default;

void DAB_Viterbi_Decoder::set_traceback_length(const size_t traceback_length) {
    m_decoder->set_traceback_length(traceback_length);
}

size_t DAB_Viterbi_Decoder::get_traceback_length() const {
    return m_decoder->get_traceback_length();
}

size_t DAB_Viterbi_Decoder::get_current_decoded_bit() const {
    return m_decoder->get_current_decoded_bit();
}

void DAB_Viterbi_Decoder::reset(const size_t starting_state) {
    m_decoder->reset(starting_state);
}

size_t DAB_Viterbi_Decoder::update(tcb::span<const viterbi_bit_t> punctured_symbols,
                                   tcb::span<const uint8_t> puncture_code,
                                   const size_t requested_output_symbols) {
    return m_decoder->update(punctured_symbols, puncture_code, requested_output_symbols);
}

uint64_t DAB_Viterbi_Decoder::chainback(tcb::span<uint8_t> bytes_out, const size_t end_state) {
    return m_decoder->chainback(bytes_out, end_state);
}
