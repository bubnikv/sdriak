cmake_minimum_required(VERSION 3.16...3.24)
project(recorder)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(recorder PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    # Runs the module's own main.cpp without a window.
    add_executable(recorder_module_tests tests/recorder_module_tests.cpp ${SRC})
    target_include_directories(recorder_module_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests" "${SDRPP_CORE_ROOT}/imgui")
    target_link_libraries(recorder_module_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(recorder_module_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME recorder_module_tests COMMAND recorder_module_tests)
    set_tests_properties(recorder_module_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(recorder_module_tests)
endif ()
