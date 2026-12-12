#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "utility/span.h"
#include "viterbi_config.h"

// DAB-Radio picks its Viterbi decoder kernel at compile time. On x86 the
// module builds that translation unit once per instruction set, each copy in
// its own namespace, and DAB_Viterbi_Decoder forwards to the copy the CPU
// supports. DAB_Viterbi_Decoder's header forward-declares this class name for
// its private decoder pointer, so the interface takes it over.
class DAB_Viterbi_Decoder_Internal {
public:
    virtual ~DAB_Viterbi_Decoder_Internal();
    virtual void set_traceback_length(std::size_t traceback_length) = 0;
    virtual std::size_t get_traceback_length() const = 0;
    virtual std::size_t get_current_decoded_bit() const = 0;
    virtual void reset(std::size_t starting_state) = 0;
    virtual std::size_t update(tcb::span<const viterbi_bit_t> punctured_symbols,
                               tcb::span<const uint8_t> puncture_code,
                               std::size_t requested_output_symbols) = 0;
    virtual uint64_t chainback(tcb::span<uint8_t> bytes_out, std::size_t end_state) = 0;
};

// 0 for scalar code, 1 for SSE4.1, 2 for AVX2: the widest tier this CPU runs.
int dab_viterbi_supported_tier();

std::unique_ptr<DAB_Viterbi_Decoder_Internal> dab_viterbi_create_scalar();
std::unique_ptr<DAB_Viterbi_Decoder_Internal> dab_viterbi_create_sse41();
std::unique_ptr<DAB_Viterbi_Decoder_Internal> dab_viterbi_create_avx2();
