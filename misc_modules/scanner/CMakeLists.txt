cmake_minimum_required(VERSION 3.16...3.24)
project(scanner)

set(SRC src/main.cpp src/scan_search.cpp)

include(${SDRPP_MODULE_CMAKE})

target_include_directories(scanner PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(scanner_search_tests tests/scan_search_tests.cpp src/scan_search.cpp)
    target_include_directories(scanner_search_tests PRIVATE "src/")
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(scanner_search_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME scanner_search_tests COMMAND scanner_search_tests)
    set_tests_properties(scanner_search_tests PROPERTIES TIMEOUT 10)
    sdrpp_stage_runtime_dlls(scanner_search_tests)

    # Runs the module's own main.cpp without a window.
    add_executable(scanner_module_tests tests/scanner_module_tests.cpp ${SRC})
    target_include_directories(scanner_module_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests" "${SDRPP_CORE_ROOT}/imgui")
    target_link_libraries(scanner_module_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(scanner_module_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME scanner_module_tests COMMAND scanner_module_tests)
    set_tests_properties(scanner_module_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(scanner_module_tests)
endif ()
