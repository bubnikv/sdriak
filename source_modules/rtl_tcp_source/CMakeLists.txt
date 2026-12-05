cmake_minimum_required(VERSION 3.16...3.24)
project(rtl_tcp_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(rtl_tcp_source PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(rtl_tcp_client_tests tests/rtl_tcp_client_tests.cpp src/rtl_tcp_client.cpp)
    target_include_directories(rtl_tcp_client_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(rtl_tcp_client_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(rtl_tcp_client_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME rtl_tcp_client_tests COMMAND rtl_tcp_client_tests)
    set_tests_properties(rtl_tcp_client_tests PROPERTIES TIMEOUT 35)
    sdrpp_stage_runtime_dlls(rtl_tcp_client_tests)
endif ()
