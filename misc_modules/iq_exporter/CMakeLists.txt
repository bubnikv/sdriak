cmake_minimum_required(VERSION 3.16...3.24)
project(iq_exporter)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(iq_exporter_session_tests tests/export_session_tests.cpp src/export_session.cpp)
    target_include_directories(iq_exporter_session_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(iq_exporter_session_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(iq_exporter_session_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME iq_exporter_session_tests COMMAND iq_exporter_session_tests)
    set_tests_properties(iq_exporter_session_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(iq_exporter_session_tests)

    # Runs the module's own main.cpp without a window.
    add_executable(iq_exporter_module_tests tests/iq_exporter_module_tests.cpp ${SRC})
    target_include_directories(iq_exporter_module_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests" "${SDRPP_CORE_ROOT}/imgui")
    target_link_libraries(iq_exporter_module_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(iq_exporter_module_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME iq_exporter_module_tests COMMAND iq_exporter_module_tests)
    set_tests_properties(iq_exporter_module_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(iq_exporter_module_tests)
endif ()
