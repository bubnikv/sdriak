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

set(dab_radio_revision 0a09ba34a40286cf77e0c48aa47cac64b86341ef)
dab_fetch(dab_radio williamyang98/DAB-Radio
    ${dab_radio_revision} 375d2af8e34751f0707d3ec0f3d86be5cd6b9143f8ede7286163378cf7a32004)
dab_fetch(dab_viterbi williamyang98/ViterbiDecoderCpp
    5749af98be5654771154d58aa7c1283bba792fb4 0e64c2293352aaafe5ce75ffad5f35f1398ea9a50e9c908e4f92c459d1b5ea56)

# DAB-Radio builds from a patched copy of its src/ tree; the fetched tree stays
# pristine. Each patch's header explains it:
#  0001 FFTW planning under the process-wide FFTW mutex, profiler off,
#       silence guard in coarse frequency sync, atomic frequency offsets.
#  0002 Current FIG 0/7 configuration counter and FIG 0/0 change flags in
#       DAB_Misc_Info, with next-configuration MCI kept out of the database.
#  0003 Hooks for compiling the Viterbi decoder once per instruction set.
#  0004 SSE4.1 gate on the 128-bit PLL kernel, which uses _mm_round_ps.
#  0005 <fmt/format.h> in mp2_audio_decoder.cpp, which calls fmt::format.
#  0006 Stop flags of the decoder threads: set under the lock or atomic.
# The stamp tracks the pinned revision and patches, plus the source tree when
# FETCHCONTENT_SOURCE_DIR_DAB_RADIO points to a local checkout.
set(dab_patches
    "${CMAKE_CURRENT_SOURCE_DIR}/patches/0001-ofdm-fftw-lock-profiler-silence-atomics.patch"
    "${CMAKE_CURRENT_SOURCE_DIR}/patches/0002-fic-reconfiguration.patch"
    "${CMAKE_CURRENT_SOURCE_DIR}/patches/0003-viterbi-tier-hooks.patch"
    "${CMAKE_CURRENT_SOURCE_DIR}/patches/0004-apply-pll-sse41-gate.patch"
    "${CMAKE_CURRENT_SOURCE_DIR}/patches/0005-mp2-include-fmt-format.patch"
    "${CMAKE_CURRENT_SOURCE_DIR}/patches/0006-thread-stop-flags.patch")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${dab_patches})
set(dab_patched_root "${CMAKE_CURRENT_BINARY_DIR}/dab_radio-patched")
set(dab_patch_stamp "${dab_radio_revision}")
foreach (patch IN LISTS dab_patches)
    file(SHA256 "${patch}" patch_hash)
    string(APPEND dab_patch_stamp " ${patch_hash}")
endforeach ()

if (FETCHCONTENT_SOURCE_DIR_DAB_RADIO)
    # Watch the files for edits and the glob for additions and deletions, even
    # when the existing patched copy matches the stamp.
    file(GLOB_RECURSE dab_radio_files CONFIGURE_DEPENDS "${dab_radio_SOURCE_DIR}/src/*")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${dab_radio_files})
    get_filename_component(dab_override_path "${dab_radio_SOURCE_DIR}" REALPATH)
    set(dab_override_inputs "${dab_override_path}\n")
    foreach (file IN LISTS dab_radio_files)
        file(RELATIVE_PATH dab_relative_file "${dab_radio_SOURCE_DIR}" "${file}")
        file(SHA256 "${file}" dab_source_hash)
        string(APPEND dab_override_inputs "${dab_relative_file}:${dab_source_hash}\n")
    endforeach ()
    string(SHA256 dab_override_hash "${dab_override_inputs}")
    string(APPEND dab_patch_stamp " ${dab_override_hash}")
endif ()

set(dab_applied_stamp "")
if (EXISTS "${dab_patched_root}/patches.stamp")
    file(READ "${dab_patched_root}/patches.stamp" dab_applied_stamp)
endif ()
if (NOT dab_applied_stamp STREQUAL dab_patch_stamp)
    # Recreate the tree so files removed from the source cannot survive here.
    file(REMOVE_RECURSE "${dab_patched_root}")
    if (NOT FETCHCONTENT_SOURCE_DIR_DAB_RADIO)
        file(GLOB_RECURSE dab_radio_files "${dab_radio_SOURCE_DIR}/src/*")
    endif ()
    foreach (file IN LISTS dab_radio_files)
        file(RELATIVE_PATH dab_relative_file "${dab_radio_SOURCE_DIR}" "${file}")
        configure_file("${file}" "${dab_patched_root}/${dab_relative_file}" COPYONLY)
    endforeach ()
    foreach (patch IN LISTS dab_patches)
        patch_apply_git_or_fail("${dab_patched_root}" "${patch}")
    endforeach ()
    file(WRITE "${dab_patched_root}/patches.stamp" "${dab_patch_stamp}")
endif ()
set(engine_dir "${dab_patched_root}/src")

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
    ${engine_dir}/ofdm/ofdm_demodulator.cpp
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
    ${engine_dir}/dab/audio/mp2_audio_decoder.cpp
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
sdrpp_link_dep(dab_receiver fmt TARGETS fmt::fmt)
# The license texts of these components ship in every package through
# root/res/licenses/THIRD_PARTY_NOTICES.txt.
