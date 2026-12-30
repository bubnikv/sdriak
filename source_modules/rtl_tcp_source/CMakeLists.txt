cmake_minimum_required(VERSION 3.16...3.24)
project(rtl_tcp_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(rtl_tcp_source PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(rtl_tcp_client_tests tests/rtl_tcp_client_tests.cpp src/rtl_tcp_client.cpp)
    # The module test runs the module's own main.cpp without a window.
    add_executable(rtl_tcp_module_tests tests/rtl_tcp_module_tests.cpp ${SRC})
    target_include_directories(rtl_tcp_module_tests PRIVATE "${SDRPP_CORE_ROOT}/imgui")
    foreach (test IN ITEMS rtl_tcp_client_tests rtl_tcp_module_tests)
        target_include_directories(${test} PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
        target_link_libraries(${test} PRIVATE sdrpp_core)
        if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
            set_target_properties(${test} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
        endif ()
        add_test(NAME ${test} COMMAND ${test})
        set_tests_properties(${test} PROPERTIES TIMEOUT 35)
        sdrpp_stage_runtime_dlls(${test})
    endforeach ()
endif ()
