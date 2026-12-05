cmake_minimum_required(VERSION 3.16...3.24)
project(m17_decoder)

file(GLOB_RECURSE SRC "src/*.cpp" "src/*.c")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(m17_decoder PRIVATE "src/")

sdrpp_link_dep(m17_decoder codec2)

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(m17_reception_tests tests/reception_tests.cpp)
    target_include_directories(m17_reception_tests PRIVATE src)
    target_link_libraries(m17_reception_tests PRIVATE sdrpp_core)
    sdrpp_link_dep(m17_reception_tests codec2)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(m17_reception_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME m17_reception_tests COMMAND m17_reception_tests)
    set_tests_properties(m17_reception_tests PROPERTIES TIMEOUT 15)
    sdrpp_stage_runtime_dlls(m17_reception_tests)
endif ()
