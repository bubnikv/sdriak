cmake_minimum_required(VERSION 3.16...3.24)
project(dab_decoder)

set(SRC src/main.cpp)

include(${SDRPP_MODULE_CMAKE})
include(dependencies.cmake)

target_link_libraries(dab_decoder PRIVATE dab_receiver)

if (OPT_BUILD_TESTS AND NOT ANDROID AND TARGET dab_viterbi_scalar)
    add_executable(dab_viterbi_dispatch_tests tests/viterbi_dispatch_tests.cpp)
    target_include_directories(dab_viterbi_dispatch_tests PRIVATE
        src "${engine_dir}" "${dab_viterbi_SOURCE_DIR}/include")
    target_link_libraries(dab_viterbi_dispatch_tests PRIVATE dab_receiver sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(dab_viterbi_dispatch_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME dab_viterbi_dispatch_tests COMMAND dab_viterbi_dispatch_tests)
    set_tests_properties(dab_viterbi_dispatch_tests PROPERTIES TIMEOUT 15)
    sdrpp_stage_runtime_dlls(dab_viterbi_dispatch_tests)
endif ()

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(dab_reconfiguration_tests
        tests/reconfiguration_tests.cpp
        "${engine_dir}/ofdm/ofdm_modulator.cpp")
    target_include_directories(dab_reconfiguration_tests PRIVATE
        src "${engine_dir}" "${dab_viterbi_SOURCE_DIR}/include")
    target_link_libraries(dab_reconfiguration_tests PRIVATE dab_receiver sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(dab_reconfiguration_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME dab_reconfiguration_tests COMMAND dab_reconfiguration_tests)
    set_tests_properties(dab_reconfiguration_tests PROPERTIES TIMEOUT 15)
    sdrpp_stage_runtime_dlls(dab_reconfiguration_tests)

    add_executable(dab_fine_frequency_offset_tests tests/fine_frequency_offset_tests.cpp)
    target_include_directories(dab_fine_frequency_offset_tests PRIVATE src)
    target_link_libraries(dab_fine_frequency_offset_tests PRIVATE Threads::Threads)
    add_test(NAME dab_fine_frequency_offset_tests COMMAND dab_fine_frequency_offset_tests)
    set_tests_properties(dab_fine_frequency_offset_tests PROPERTIES TIMEOUT 15)
endif ()
