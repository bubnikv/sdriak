cmake_minimum_required(VERSION 3.16...3.24)
project(atv_decoder)

file(GLOB_RECURSE SRC "src/*.cpp" "src/*.c")

include(${SDRPP_MODULE_CMAKE})

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(atv_line_sync_tests tests/line_sync_tests.cpp)
    target_include_directories(atv_line_sync_tests PRIVATE src)
    target_link_libraries(atv_line_sync_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(atv_line_sync_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME atv_line_sync_tests COMMAND atv_line_sync_tests)
    set_tests_properties(atv_line_sync_tests PROPERTIES TIMEOUT 15)
    sdrpp_stage_runtime_dlls(atv_line_sync_tests)
endif ()

target_include_directories(atv_decoder PRIVATE "src/")
