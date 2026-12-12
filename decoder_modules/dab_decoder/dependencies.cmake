include(FetchContent)
include("${CMAKE_SOURCE_DIR}/deps/cmake/patch_helpers.cmake")

if (POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif ()

function(dab_fetch name repository revision hash)
    FetchContent_Declare(${name}
        URL "https://codeload.github.com/${repository}/tar.gz/${revision}"
        URL_HASH "SHA256=${hash}"
        SOURCE_SUBDIR sdriak-unused)
    if (CMAKE_VERSION VERSION_LESS 3.18)
        FetchContent_GetProperties(${name})
        if (NOT ${name}_POPULATED)
            FetchContent_Populate(${name})
        endif ()
    else ()
        # Fetch the sources without running their top-level CMake projects.
        FetchContent_MakeAvailable(${name})
    endif ()
    set(${name}_SOURCE_DIR "${${name}_SOURCE_DIR}" PARENT_SCOPE)
endfunction()

dab_fetch(dab_radio williamyang98/DAB-Radio
    0a09ba34a40286cf77e0c48aa47cac64b86341ef 375d2af8e34751f0707d3ec0f3d86be5cd6b9143f8ede7286163378cf7a32004)
dab_fetch(dab_viterbi williamyang98/ViterbiDecoderCpp
    5749af98be5654771154d58aa7c1283bba792fb4 0e64c2293352aaafe5ce75ffad5f35f1398ea9a50e9c908e4f92c459d1b5ea56)

function(dab_write_source path content)
    if (CMAKE_VERSION VERSION_LESS 3.18)
        file(WRITE "${path}" "${content}")
    else ()
        file(CONFIGURE OUTPUT "${path}" CONTENT "${content}" @ONLY)
    endif ()
endfunction()

# Compile the upstream differential demodulator with three local changes.
# Protect FFTW planning with the same mutex used by the rest of the process,
# disable the development profiler, and keep silence from poisoning sync.
set(engine_dir "${dab_radio_SOURCE_DIR}/src")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${engine_dir}/ofdm/ofdm_demodulator.cpp")
file(READ "${engine_dir}/ofdm/ofdm_demodulator.cpp" ofdm_source)
patch_replace_or_fail(ofdm_source "#include <fftw3.h>" "#include <dsp/buffer/fftw.h>")
patch_replace_or_fail(ofdm_source "#define PROFILE_ENABLE 1" "#define PROFILE_ENABLE 0")
patch_replace_or_fail(ofdm_source [=[
    m_fft_plan = fftwf_plan_dft_1d((int)m_params.nb_fft, nullptr, nullptr, FFTW_FORWARD, FFTW_ESTIMATE);
    m_ifft_plan = fftwf_plan_dft_1d((int)m_params.nb_fft, nullptr, nullptr, FFTW_BACKWARD, FFTW_ESTIMATE);
]=] [=[
    {
        std::lock_guard<std::mutex> lock(dsp::buffer::fftwMutex());
        m_fft_plan = fftwf_plan_dft_1d((int)m_params.nb_fft, nullptr, nullptr, FFTW_FORWARD, FFTW_ESTIMATE);
        m_ifft_plan = fftwf_plan_dft_1d((int)m_params.nb_fft, nullptr, nullptr, FFTW_BACKWARD, FFTW_ESTIMATE);
        if (!m_fft_plan || !m_ifft_plan) {
            if (m_fft_plan) fftwf_destroy_plan(m_fft_plan);
            if (m_ifft_plan) fftwf_destroy_plan(m_ifft_plan);
            throw std::runtime_error("DAB-Radio could not create FFTW plans");
        }
    }
]=])
patch_replace_or_fail(ofdm_source [=[
    fftwf_destroy_plan(m_fft_plan);
    fftwf_destroy_plan(m_ifft_plan);
]=] [=[
    std::lock_guard<std::mutex> lock(dsp::buffer::fftwMutex());
    fftwf_destroy_plan(m_fft_plan);
    fftwf_destroy_plan(m_ifft_plan);
]=])
patch_replace_or_fail(ofdm_source [=[
    for (const auto& peak: peaks) { lerp_peak += float(peak.index)*peak.magnitude/peak_sum; }
]=] [=[
    if (peak_sum > 0.0f && std::isfinite(peak_sum)) {
        for (const auto& peak: peaks) { lerp_peak += float(peak.index)*peak.magnitude/peak_sum; }
    }
]=])
set(ofdm_file "${CMAKE_CURRENT_BINARY_DIR}/ofdm_demodulator.cpp")
dab_write_source("${ofdm_file}" "${ofdm_source}")

# fmt installs format.h. Its old core.h forwarding header only ships in
# the source tree at the revision used by the bundled dependency.
set(mp2_source_file "${engine_dir}/dab/audio/mp2_audio_decoder.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${mp2_source_file}")
file(READ "${mp2_source_file}" mp2_source)
patch_replace_or_fail(mp2_source "#include <fmt/core.h>" "#include <fmt/format.h>")
set(mp2_file "${CMAKE_CURRENT_BINARY_DIR}/mp2_audio_decoder.cpp")
dab_write_source("${mp2_file}" "${mp2_source}")

# DAB-Radio selects its Viterbi kernel (scalar, SSE4.1, AVX2, NEON) from the
# compiler's target flags. AArch64 always has NEON. On x86 build the decoder
# once per tier and let src/viterbi_dispatch.cpp pick one from CPUID at run
# time; see src/viterbi_tier.cpp for how the copies stay apart.
if (MSVC)
    set(dab_target_arch "${MSVC_CXX_ARCHITECTURE_ID}")
else ()
    set(dab_target_arch "${CMAKE_SYSTEM_PROCESSOR}")
endif ()
string(TOLOWER "${dab_target_arch}" dab_target_arch)
if (dab_target_arch MATCHES "^(x64|x86|amd64|x86_64|i[3-6]86)$")
    set(viterbi_header_file "${engine_dir}/dab/algorithms/dab_viterbi_decoder.h")
    set(viterbi_source_file "${engine_dir}/dab/algorithms/dab_viterbi_decoder.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${viterbi_header_file}" "${viterbi_source_file}")
    set(viterbi_tier_dir "${CMAKE_CURRENT_BINARY_DIR}/viterbi_tier")

    file(READ "${viterbi_header_file}" viterbi_header)
    patch_replace_or_fail(viterbi_header
        "std::vector<int16_t> m_depunctured_symbols;"
        "std::vector<int16_t, DabTierAllocator<int16_t>> m_depunctured_symbols;")
    dab_write_source("${viterbi_tier_dir}/dab_viterbi_decoder_tier.h" "${viterbi_header}")

    # The branch table and decoder settings become function statics, so no
    # tier's code runs while the module loads, only after CPUID chose it.
    file(READ "${viterbi_source_file}" viterbi_source)
    patch_replace_or_fail(viterbi_source "#include \"./dab_viterbi_decoder.h\"" "#include \"dab_viterbi_decoder_tier.h\"")
    patch_replace_or_fail(viterbi_source "static const auto decoder_config = create_decoder_config();\n" "")
    patch_replace_or_fail(viterbi_source [=[
static const auto decoder_branch_table = ViterbiBranchTable<K,R,int16_t>(
    code_polynomial,
    soft_decision_high, soft_decision_low
);
]=] "")
    patch_replace_or_fail(viterbi_source [=[
    m_decoder = std::make_unique<DAB_Viterbi_Decoder_Internal>(
]=] [=[
    static const auto decoder_config = create_decoder_config();
    static const auto decoder_branch_table = ViterbiBranchTable<K,R,int16_t>(
        code_polynomial,
        soft_decision_high, soft_decision_low
    );
    m_decoder = std::make_unique<DAB_Viterbi_Decoder_Internal>(
]=])
    dab_write_source("${viterbi_tier_dir}/dab_viterbi_decoder_tier.inc" "${viterbi_source}")

    # No instruction set flags here: src/viterbi_tier.cpp widens the target
    # for the decoder sources only.
    set(viterbi_sources src/viterbi_dispatch.cpp)
    set(viterbi_tier_index 0)
    foreach (tier IN ITEMS scalar sse41 avx2)
        add_library(dab_viterbi_${tier} OBJECT src/viterbi_tier.cpp)
        set_target_properties(dab_viterbi_${tier} PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_compile_definitions(dab_viterbi_${tier} PRIVATE
            DAB_VITERBI_TIER=${viterbi_tier_index}
            DAB_VITERBI_NAMESPACE=dab_viterbi_${tier}
            DAB_VITERBI_FACTORY=dab_viterbi_create_${tier})
        math(EXPR viterbi_tier_index "${viterbi_tier_index} + 1")
        target_include_directories(dab_viterbi_${tier} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${viterbi_tier_dir}"
            "${engine_dir}"
            "${dab_viterbi_SOURCE_DIR}/include")
        list(APPEND viterbi_sources $<TARGET_OBJECTS:dab_viterbi_${tier}>)
    endforeach ()
else ()
    set(viterbi_sources ${engine_dir}/dab/algorithms/dab_viterbi_decoder.cpp)
endif ()

add_library(dab_receiver STATIC
    src/receiver.cpp
    ${viterbi_sources}
    "${ofdm_file}"
    ${engine_dir}/ofdm/ofdm_demodulator_threads.cpp
    ${engine_dir}/ofdm/dab_prs_ref.cpp
    ${engine_dir}/ofdm/dab_ofdm_params_ref.cpp
    ${engine_dir}/ofdm/dab_mapper_ref.cpp
    ${engine_dir}/ofdm/dsp/apply_pll.cpp
    ${engine_dir}/ofdm/dsp/complex_conj_mul_sum.cpp
    ${engine_dir}/dab/algorithms/reed_solomon_decoder.cpp
    ${engine_dir}/dab/fic/fic_decoder.cpp
    ${engine_dir}/dab/fic/fig_processor.cpp
    ${engine_dir}/dab/constants/charsets.cpp
    ${engine_dir}/dab/database/dab_database_updater.cpp
    ${engine_dir}/dab/msc/msc_decoder.cpp
    ${engine_dir}/dab/msc/cif_deinterleaver.cpp
    ${engine_dir}/dab/msc/msc_data_group_processor.cpp
    ${engine_dir}/dab/msc/msc_data_packet_processor.cpp
    ${engine_dir}/dab/msc/msc_reed_solomon_data_packet_processor.cpp
    ${engine_dir}/dab/audio/aac_frame_processor.cpp
    ${engine_dir}/dab/audio/aac_audio_decoder.cpp
    ${engine_dir}/dab/audio/aac_data_decoder.cpp
    "${mp2_file}"
    ${engine_dir}/dab/mot/MOT_assembler.cpp
    ${engine_dir}/dab/mot/MOT_processor.cpp
    ${engine_dir}/dab/mot/MOT_slideshow_processor.cpp
    ${engine_dir}/dab/pad/pad_data_group.cpp
    ${engine_dir}/dab/pad/pad_data_length_indicator.cpp
    ${engine_dir}/dab/pad/pad_dynamic_label_assembler.cpp
    ${engine_dir}/dab/pad/pad_dynamic_label.cpp
    ${engine_dir}/dab/pad/pad_MOT_processor.cpp
    ${engine_dir}/dab/pad/pad_processor.cpp
    ${engine_dir}/dab/radio_fig_handler.cpp
    ${engine_dir}/basic_radio/basic_radio.cpp
    ${engine_dir}/basic_radio/basic_fic_runner.cpp
    ${engine_dir}/basic_radio/basic_audio_controls.cpp
    ${engine_dir}/basic_radio/basic_audio_channel.cpp
    ${engine_dir}/basic_radio/basic_dab_plus_channel.cpp
    ${engine_dir}/basic_radio/basic_dab_channel.cpp
    ${engine_dir}/basic_radio/basic_data_packet_channel.cpp
    ${engine_dir}/basic_radio/basic_slideshow.cpp)
set_target_properties(dab_receiver PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(dab_receiver PRIVATE
    "${SDRPP_CORE_ROOT}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${engine_dir}"
    "${engine_dir}/ofdm"
    "${engine_dir}/dab/audio"
    "${dab_viterbi_SOURCE_DIR}/include")
target_link_libraries(dab_receiver PRIVATE sdrpp_core Threads::Threads)
sdrpp_link_dep(dab_receiver faad2)
sdrpp_link_dep(dab_receiver mpg123 PC_NAME libmpg123 TARGETS MPG123::libmpg123)
sdrpp_link_dep(dab_receiver fmt TARGETS fmt::fmt-header-only)
# The license texts of these components ship in every package through
# root/res/licenses/THIRD_PARTY_NOTICES.txt.
