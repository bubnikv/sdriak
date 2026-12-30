cmake_minimum_required(VERSION 3.16...3.24)
project(noise_reduction_logmmse)

file(GLOB SRC "src/*.cpp" "src/omlsa_mcra/*.cpp")

include(${SDRPP_MODULE_CMAKE})

# M_PI & friends on MSVC, regardless of header inclusion order
target_compile_definitions(noise_reduction_logmmse PRIVATE _USE_MATH_DEFINES)

target_include_directories(noise_reduction_logmmse PRIVATE "src/")
target_include_directories(noise_reduction_logmmse PRIVATE "src/omlsa_mcra")

# Recycle DSP buffers through a size-class pool instead of plain heap
# allocation (see dsp_allocator in src/arrays.h). Must be set here so every
# TU agrees. Enabled on Android, where the hardened scudo allocator makes
# per-frame heap churn expensive; elsewhere plain allocation measures on par
# with pooling and keeps ASan/leak tooling useful.
if (ANDROID)
    target_compile_definitions(noise_reduction_logmmse PRIVATE SDRPP_NR_RECYCLE_ARRAYS=1)
endif ()

if (OPT_BUILD_TESTS AND NOT ANDROID)
    file(GLOB OMLSA_SRC "src/omlsa_mcra/*.cpp")
    add_executable(noise_reduction_tests tests/noise_reduction_tests.cpp src/arrays.cpp src/omlsa_mcra.cpp ${OMLSA_SRC})
    target_compile_definitions(noise_reduction_tests PRIVATE _USE_MATH_DEFINES)
    target_include_directories(noise_reduction_tests PRIVATE "src/" "src/omlsa_mcra" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(noise_reduction_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(noise_reduction_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME noise_reduction_tests COMMAND noise_reduction_tests)
    set_tests_properties(noise_reduction_tests PROPERTIES TIMEOUT 60)
    sdrpp_stage_runtime_dlls(noise_reduction_tests)
endif ()
