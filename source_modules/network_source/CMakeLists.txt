cmake_minimum_required(VERSION 3.16...3.24)
project(network_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(network_source PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(network_client_tests tests/network_client_tests.cpp src/network_client.cpp)
    # The module test runs the module's own main.cpp in headless mode.
    add_executable(network_module_tests tests/network_module_tests.cpp ${SRC})
    target_include_directories(network_module_tests PRIVATE "${SDRPP_CORE_ROOT}/imgui")
    foreach (test IN ITEMS network_client_tests network_module_tests)
        target_include_directories(${test} PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
        target_link_libraries(${test} PRIVATE sdrpp_core)
        if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
            set_target_properties(${test} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
        endif ()
        add_test(NAME ${test} COMMAND ${test})
        set_tests_properties(${test} PROPERTIES TIMEOUT 30)
        sdrpp_stage_runtime_dlls(${test})
    endforeach ()
endif ()
