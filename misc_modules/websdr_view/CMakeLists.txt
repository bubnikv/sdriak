cmake_minimum_required(VERSION 3.16...3.24)
project(websdr_view)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(websdr_view PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(websdr_audio_tests tests/receiver_audio_tests.cpp)
    target_include_directories(websdr_audio_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/src")
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(websdr_audio_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME websdr_audio_tests COMMAND websdr_audio_tests)
    set_tests_properties(websdr_audio_tests PROPERTIES TIMEOUT 10)
    sdrpp_stage_runtime_dlls(websdr_audio_tests)
endif ()
