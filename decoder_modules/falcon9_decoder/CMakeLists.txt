cmake_minimum_required(VERSION 3.16...3.24)
project(falcon9_decoder)

file(GLOB_RECURSE SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(falcon9_decoder PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(falcon_gps_log_tests tests/gps_log_tests.cpp)
    target_include_directories(falcon_gps_log_tests PRIVATE src)
    target_link_libraries(falcon_gps_log_tests PRIVATE Threads::Threads)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(falcon_gps_log_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME falcon_gps_log_tests COMMAND falcon_gps_log_tests)
    set_tests_properties(falcon_gps_log_tests PROPERTIES TIMEOUT 15)
    sdrpp_stage_runtime_dlls(falcon_gps_log_tests)
endif ()
