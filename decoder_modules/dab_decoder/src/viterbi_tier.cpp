// DAB-Radio's Viterbi decoder built for one x86 instruction set.
//
// dependencies.cmake compiles this file once per tier, with DAB_VITERBI_TIER
// set to 0 (scalar), 1 (SSE4.1) or 2 (AVX2) and DAB_VITERBI_NAMESPACE and
// DAB_VITERBI_FACTORY naming the tier's copy. The translation unit keeps the
// baseline target: only the decoder sources, inside the tier's namespace, may
// use the wider instruction set. MSVC compiles any intrinsic without /arch;
// GCC and Clang get a target pragma around the namespace. Standard library
// and other inline functions instantiated here thus stay baseline code, which
// matters because the linker keeps one copy of each for the whole module.
// The standard and shared DAB-Radio headers are included first, outside the
// namespace, and their include guards keep the decoder sources from pulling
// them in again.

#include <assert.h>
#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#include <vector>
#include <immintrin.h>

#include "detect_architecture.h"
#include "simd_flags.h"
#include "utility/span.h"
#include "viterbi_config.h"
#include "viterbi_dispatch.h"

#if !defined(DAB_VITERBI_TIER) || !defined(DAB_VITERBI_NAMESPACE) || !defined(DAB_VITERBI_FACTORY)
#error "Build this file through decoder_modules/dab_decoder/dependencies.cmake"
#endif

// The decoder sources select their kernel from these macros.
#if DAB_VITERBI_TIER >= 1
#ifndef __SSE3__
#define __SSE3__ 1
#endif
#ifndef __SSSE3__
#define __SSSE3__ 1
#endif
#ifndef __SSE4_1__
#define __SSE4_1__ 1
#endif
#endif
#if DAB_VITERBI_TIER >= 2
#ifndef __AVX__
#define __AVX__ 1
#endif
#ifndef __AVX2__
#define __AVX2__ 1
#endif
#endif

#if DAB_VITERBI_TIER == 2
#define DAB_VITERBI_TARGET "avx2"
#elif DAB_VITERBI_TIER == 1
#define DAB_VITERBI_TARGET "sse4.1"
#endif

// clang-cl defines _MSC_VER too, but like clang it needs the target attribute
// before the AVX2/SSE4.1 intrinsics compile; only MSVC proper accepts them as is.
#if defined(DAB_VITERBI_TARGET) && (defined(__clang__) || !defined(_MSC_VER))
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target(DAB_VITERBI_TARGET))), apply_to = function)
#else
// GCC does not macro-expand #pragma GCC target, so build the pragma with _Pragma.
#define DAB_VITERBI_PRAGMA(text) _Pragma(#text)
#define DAB_VITERBI_GCC_TARGET(isa) DAB_VITERBI_PRAGMA(GCC target(isa))
#pragma GCC push_options
DAB_VITERBI_GCC_TARGET(DAB_VITERBI_TARGET)
#endif
#endif

namespace DAB_VITERBI_NAMESPACE {
    // Gives the decoder's depuncturing buffer a vector type of its own.
    template <typename T>
    struct DabTierAllocator {
        using value_type = T;
        DabTierAllocator() noexcept = default;
        template <typename U>
        DabTierAllocator(const DabTierAllocator<U>&) noexcept {}
        T* allocate(std::size_t count) { return static_cast<T*>(::operator new(count * sizeof(T))); }
        void deallocate(T* pointer, std::size_t) noexcept { ::operator delete(pointer); }
        template <typename U>
        bool operator==(const DabTierAllocator<U>&) const noexcept { return true; }
        template <typename U>
        bool operator!=(const DabTierAllocator<U>&) const noexcept { return false; }
    };

    // The decoder source and its header, patched by
    // patches/0003-viterbi-tier-hooks.patch, compile inside this namespace.
#define DAB_VITERBI_DEPUNCTURE_ALLOCATOR DabTierAllocator<int16_t>
#include "dab/algorithms/dab_viterbi_decoder.cpp"
#undef DAB_VITERBI_DEPUNCTURE_ALLOCATOR

    class Forwarder final : public ::DAB_Viterbi_Decoder_Internal {
    public:
        void set_traceback_length(std::size_t traceback_length) override { m_decoder.set_traceback_length(traceback_length); }
        std::size_t get_traceback_length() const override { return m_decoder.get_traceback_length(); }
        std::size_t get_current_decoded_bit() const override { return m_decoder.get_current_decoded_bit(); }
        void reset(std::size_t starting_state) override { m_decoder.reset(starting_state); }
        std::size_t update(tcb::span<const viterbi_bit_t> punctured_symbols,
                           tcb::span<const uint8_t> puncture_code,
                           std::size_t requested_output_symbols) override {
            return m_decoder.update(punctured_symbols, puncture_code, requested_output_symbols);
        }
        uint64_t chainback(tcb::span<uint8_t> bytes_out, std::size_t end_state) override {
            return m_decoder.chainback(bytes_out, end_state);
        }

    private:
        DAB_Viterbi_Decoder m_decoder;
    };
}

#if defined(DAB_VITERBI_TARGET) && (defined(__clang__) || !defined(_MSC_VER))
#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif
#endif

std::unique_ptr<DAB_Viterbi_Decoder_Internal> DAB_VITERBI_FACTORY() {
    return std::make_unique<DAB_VITERBI_NAMESPACE::Forwarder>();
}
