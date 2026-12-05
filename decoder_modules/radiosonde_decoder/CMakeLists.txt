cmake_minimum_required(VERSION 3.16...3.24)
project(radiosonde_decoder)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

sdrpp_link_dep(radiosonde_decoder sondedump)

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(sonde_log_tests tests/sonde_log_tests.cpp src/sonde_log.cpp src/gpx.cpp src/ptu.cpp)
    target_include_directories(sonde_log_tests PRIVATE src)
    target_link_libraries(sonde_log_tests PRIVATE sdrpp_core Threads::Threads)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(sonde_log_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME sonde_log_tests COMMAND sonde_log_tests)
    set_tests_properties(sonde_log_tests PROPERTIES TIMEOUT 15)
    sdrpp_stage_runtime_dlls(sonde_log_tests)
endif ()
