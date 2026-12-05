cmake_minimum_required(VERSION 3.16...3.24)
project(rfspace_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(rfspace_source PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(rfspace_client_tests tests/rfspace_client_tests.cpp src/rfspace_client.cpp)
    target_include_directories(rfspace_client_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(rfspace_client_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(rfspace_client_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME rfspace_client_tests COMMAND rfspace_client_tests)
    set_tests_properties(rfspace_client_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(rfspace_client_tests)
endif ()
