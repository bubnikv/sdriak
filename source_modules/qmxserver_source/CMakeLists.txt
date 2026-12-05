cmake_minimum_required(VERSION 3.16...3.24)
project(qmxserver_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(qmxserver_source PRIVATE "src/")

if (WIN32)
    target_link_libraries(qmxserver_source PRIVATE winmm)
endif()

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(qmxserver_client_tests tests/qmxserver_client_tests.cpp src/qmxserver_client.cpp src/qmxserver_playback.cpp)
    target_include_directories(qmxserver_client_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(qmxserver_client_tests PRIVATE sdrpp_core)
    if (WIN32)
        target_link_libraries(qmxserver_client_tests PRIVATE winmm)
    endif ()
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(qmxserver_client_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME qmxserver_client_tests COMMAND qmxserver_client_tests)
    set_tests_properties(qmxserver_client_tests PROPERTIES TIMEOUT 25)
    sdrpp_stage_runtime_dlls(qmxserver_client_tests)
endif ()
