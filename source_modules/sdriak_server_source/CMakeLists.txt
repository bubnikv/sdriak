cmake_minimum_required(VERSION 3.16...3.24)
project(sdriak_server_source)

set(SRC src/main.cpp src/sdriak_server_client.cpp src/sdriak_server_session.cpp)

include(${SDRPP_MODULE_CMAKE})

target_include_directories(sdriak_server_source PRIVATE "src/")

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(sdriak_server_session_tests tests/server_session_tests.cpp src/sdriak_server_client.cpp src/sdriak_server_session.cpp)
    target_include_directories(sdriak_server_session_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(sdriak_server_session_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(sdriak_server_session_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME sdriak_server_session_tests COMMAND sdriak_server_session_tests)
    set_tests_properties(sdriak_server_session_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(sdriak_server_session_tests)
endif ()
