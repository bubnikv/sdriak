cmake_minimum_required(VERSION 3.16...3.24)
project(spectran_http_source)

file(GLOB_RECURSE SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(spectran_http_source PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(spectran_http_client_tests tests/spectran_http_client_tests.cpp src/spectran_http_client.cpp)
    target_include_directories(spectran_http_client_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(spectran_http_client_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(spectran_http_client_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME spectran_http_client_tests COMMAND spectran_http_client_tests)
    set_tests_properties(spectran_http_client_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(spectran_http_client_tests)
endif ()
