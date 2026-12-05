cmake_minimum_required(VERSION 3.16...3.24)
project(spectran_source)

set(SRC src/main.cpp src/spectran_rtsa.cpp src/spectran_session.cpp)

include(${SDRPP_MODULE_CMAKE})

if (MSVC)
    # Lib path
    target_link_directories(spectran_source PRIVATE "C:/Program Files/Aaronia AG/Aaronia RTSA-Suite PRO/sdk")

    target_include_directories(spectran_source PUBLIC "C:/Program Files/Aaronia AG/Aaronia RTSA-Suite PRO/sdk")

    target_link_libraries(spectran_source PRIVATE AaroniaRTSAAPI)
else (MSVC)
    # Lib path
    target_link_directories(spectran_source PRIVATE "/opt/aaronia-rtsa-suite/Aaronia-RTSA-Suite-PRO")

    target_include_directories(spectran_source PUBLIC "/opt/aaronia-rtsa-suite/Aaronia-RTSA-Suite-PRO/sdk")

    target_link_libraries(spectran_source PRIVATE AaroniaRTSAAPI)
endif ()

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(spectran_session_tests tests/spectran_session_tests.cpp src/spectran_session.cpp)
    target_include_directories(spectran_session_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(spectran_session_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(spectran_session_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME spectran_session_tests COMMAND spectran_session_tests)
    set_tests_properties(spectran_session_tests PROPERTIES TIMEOUT 20)
    sdrpp_stage_runtime_dlls(spectran_session_tests)
endif ()
