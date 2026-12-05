cmake_minimum_required(VERSION 3.16...3.24)
project(file_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(file_source PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(file_source_loader_tests tests/recording_loader_tests.cpp src/recording_loader.cpp)
    target_include_directories(file_source_loader_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(file_source_loader_tests PRIVATE sdrpp_core)
    target_compile_features(file_source_loader_tests PRIVATE cxx_std_17)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(file_source_loader_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME file_source_loader_tests COMMAND file_source_loader_tests)
    sdrpp_stage_runtime_dlls(file_source_loader_tests)
endif ()
