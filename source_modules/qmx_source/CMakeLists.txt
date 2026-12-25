cmake_minimum_required(VERSION 3.16...3.24)
project(qmx_source)

set(SRC
    src/main.cpp
    src/FreqModeSync.cpp
)

include(${SDRPP_MODULE_CMAKE})

if (MSVC)
    target_compile_definitions(qmx_source PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif ()

add_subdirectory("libqmx")
target_link_libraries(qmx_source PRIVATE qmx)

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(qmx_cat_status_tests tests/cat_status_tests.cpp)
    target_include_directories(qmx_cat_status_tests PRIVATE src)
    target_link_libraries(qmx_cat_status_tests PRIVATE qmx sdrpp_core Threads::Threads)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(qmx_cat_status_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME qmx_cat_status_tests COMMAND qmx_cat_status_tests)
    set_tests_properties(qmx_cat_status_tests PROPERTIES TIMEOUT 15)
    sdrpp_stage_runtime_dlls(qmx_cat_status_tests)

    add_executable(qmx_birdie_suppressor_tests tests/birdie_suppressor_tests.cpp)
    target_include_directories(qmx_birdie_suppressor_tests PRIVATE libqmx/src)
    target_link_libraries(qmx_birdie_suppressor_tests PRIVATE qmx Threads::Threads)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(qmx_birdie_suppressor_tests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME qmx_birdie_suppressor_tests COMMAND qmx_birdie_suppressor_tests)
    set_tests_properties(qmx_birdie_suppressor_tests PROPERTIES TIMEOUT 30)
endif ()
