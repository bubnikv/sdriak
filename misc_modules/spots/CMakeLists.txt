cmake_minimum_required(VERSION 3.16...3.24)
project(spots)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(spots PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    foreach (test spot_session spot_labels)
        add_executable(${test}_tests tests/${test}_tests.cpp src/${test}.cpp)
        target_include_directories(${test}_tests PRIVATE src)
        target_link_libraries(${test}_tests PRIVATE sdrpp_core Threads::Threads)
        if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
            set_target_properties(${test}_tests PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
        endif ()
        add_test(NAME ${test}_tests COMMAND ${test}_tests)
        set_tests_properties(${test}_tests PROPERTIES TIMEOUT 20)
        sdrpp_stage_runtime_dlls(${test}_tests)
    endforeach ()
endif ()
