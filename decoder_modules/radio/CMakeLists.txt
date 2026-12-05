cmake_minimum_required(VERSION 3.16...3.24)
project(radio)

file(GLOB_RECURSE SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(radio PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(rds_metadata_tests tests/rds_metadata_tests.cpp src/rds.cpp)
    target_include_directories(rds_metadata_tests PRIVATE src)
    target_link_libraries(rds_metadata_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(rds_metadata_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME rds_metadata_tests COMMAND rds_metadata_tests)
    set_tests_properties(rds_metadata_tests PROPERTIES TIMEOUT 15)
    sdrpp_stage_runtime_dlls(rds_metadata_tests)
endif ()
