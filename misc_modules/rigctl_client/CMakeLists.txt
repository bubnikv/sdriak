cmake_minimum_required(VERSION 3.16...3.24)
project(rigctl_client)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(rigctl_client PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(rigctl_client_session_tests tests/rigctl_client_session_tests.cpp src/rigctl_client.cpp)
    target_include_directories(rigctl_client_session_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(rigctl_client_session_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(rigctl_client_session_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME rigctl_client_session_tests COMMAND rigctl_client_session_tests)
    set_tests_properties(rigctl_client_session_tests PROPERTIES TIMEOUT 25)
    sdrpp_stage_runtime_dlls(rigctl_client_session_tests)

    # Runs the module's own main.cpp without a window.
    add_executable(rigctl_client_module_tests tests/rigctl_client_module_tests.cpp ${SRC})
    target_include_directories(rigctl_client_module_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests" "${SDRPP_CORE_ROOT}/imgui")
    target_link_libraries(rigctl_client_module_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(rigctl_client_module_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME rigctl_client_module_tests COMMAND rigctl_client_module_tests)
    set_tests_properties(rigctl_client_module_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(rigctl_client_module_tests)
endif ()
