cmake_minimum_required(VERSION 3.16...3.24)
project(hermes_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(hermes_source PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    # The module's own main.cpp with a fake device. The test replaces
    # discovery.cpp, which broadcasts on the local network.
    add_executable(hermes_module_tests tests/hermes_module_tests.cpp src/main.cpp src/hermes.cpp)
    target_include_directories(hermes_module_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests" "${SDRPP_CORE_ROOT}/imgui")
    target_link_libraries(hermes_module_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(hermes_module_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    foreach (group IN ITEMS play lost garbage endpoint mute)
        add_test(NAME hermes_module_tests_${group} COMMAND hermes_module_tests ${group})
        set_tests_properties(hermes_module_tests_${group} PROPERTIES TIMEOUT 60)
    endforeach ()
    sdrpp_stage_runtime_dlls(hermes_module_tests)
endif ()
