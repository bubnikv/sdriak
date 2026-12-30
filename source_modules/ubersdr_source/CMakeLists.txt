cmake_minimum_required(VERSION 3.16...3.24)
project(ubersdr_source)

set(SRC src/main.cpp src/ubersdr_client.cpp src/ubersdr_session.cpp)

include(${SDRPP_MODULE_CMAKE})

target_include_directories(ubersdr_source PRIVATE "src/")

# Parser tests for the spectrum socket (no network). Like core's tests they
# sit beside sdrpp_core's shared library, which they load.
if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(ubersdr_spectrum_tests tests/ubersdr_spectrum_tests.cpp src/ubersdr_client.cpp)
    target_include_directories(ubersdr_spectrum_tests PRIVATE "src/")
    target_link_libraries(ubersdr_spectrum_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(ubersdr_spectrum_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME ubersdr_spectrum_tests COMMAND ubersdr_spectrum_tests)

    add_executable(ubersdr_session_tests tests/ubersdr_session_tests.cpp src/ubersdr_client.cpp src/ubersdr_session.cpp)
    target_include_directories(ubersdr_session_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(ubersdr_session_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(ubersdr_session_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME ubersdr_session_tests COMMAND ubersdr_session_tests)
    set_tests_properties(ubersdr_session_tests PROPERTIES TIMEOUT 25)
    sdrpp_stage_runtime_dlls(ubersdr_session_tests)

    # Runs the module's own main.cpp without a window.
    add_executable(ubersdr_module_tests tests/ubersdr_module_tests.cpp ${SRC})
    target_include_directories(ubersdr_module_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests" "${SDRPP_CORE_ROOT}/imgui")
    target_link_libraries(ubersdr_module_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(ubersdr_module_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME ubersdr_module_tests COMMAND ubersdr_module_tests)
    set_tests_properties(ubersdr_module_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(ubersdr_module_tests)
endif ()
