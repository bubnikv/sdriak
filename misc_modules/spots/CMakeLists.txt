cmake_minimum_required(VERSION 3.16...3.24)
project(spots)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(spots PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(spot_session_tests tests/spot_session_tests.cpp src/spot_session.cpp)
    target_include_directories(spot_session_tests PRIVATE src)
    target_link_libraries(spot_session_tests PRIVATE sdrpp_core Threads::Threads)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(spot_session_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME spot_session_tests COMMAND spot_session_tests)
    set_tests_properties(spot_session_tests PROPERTIES TIMEOUT 20)
    sdrpp_stage_runtime_dlls(spot_session_tests)
endif ()
