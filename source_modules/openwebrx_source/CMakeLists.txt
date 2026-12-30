cmake_minimum_required(VERSION 3.16...3.24)
project(openwebrx_source)

set(SRC src/main.cpp src/owrx_client.cpp src/owrx_session.cpp)

include(${SDRPP_MODULE_CMAKE})

target_include_directories(openwebrx_source PRIVATE "src/")

# Decoder and message tests (no network), plus a live smoke run with
# --live <url>. Like core's tests they sit beside sdrpp_core's shared
# library, which they load.
if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(owrx_client_tests tests/owrx_client_tests.cpp src/owrx_client.cpp)
    target_include_directories(owrx_client_tests PRIVATE "src/")
    target_link_libraries(owrx_client_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(owrx_client_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME owrx_client_tests COMMAND owrx_client_tests)
    sdrpp_stage_runtime_dlls(owrx_client_tests)

    add_executable(owrx_session_tests tests/owrx_session_tests.cpp src/owrx_client.cpp src/owrx_session.cpp)
    target_include_directories(owrx_session_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(owrx_session_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(owrx_session_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME owrx_session_tests COMMAND owrx_session_tests)
    set_tests_properties(owrx_session_tests PROPERTIES TIMEOUT 25)
    sdrpp_stage_runtime_dlls(owrx_session_tests)

    # Runs the module's own main.cpp without a window.
    add_executable(owrx_module_tests tests/owrx_module_tests.cpp ${SRC})
    target_include_directories(owrx_module_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests" "${SDRPP_CORE_ROOT}/imgui")
    target_link_libraries(owrx_module_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(owrx_module_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME owrx_module_tests COMMAND owrx_module_tests)
    set_tests_properties(owrx_module_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(owrx_module_tests)
endif ()
