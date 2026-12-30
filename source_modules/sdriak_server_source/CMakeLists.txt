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
    add_test(NAME sdriak_server_session_tests COMMAND sdriak_server_session_tests --session --startup-draft --startup-ordering)
    # These wait for time limits of 6 to 10 s, so they run beside the others.
    add_test(NAME sdriak_server_playback_tests COMMAND sdriak_server_session_tests --playback)
    add_test(NAME sdriak_server_late_ack_tests COMMAND sdriak_server_session_tests --late-ack)
    set_tests_properties(sdriak_server_session_tests sdriak_server_playback_tests sdriak_server_late_ack_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(sdriak_server_session_tests)

    # Runs the module's own main.cpp without a window.
    add_executable(sdriak_server_module_tests tests/sdriak_server_module_tests.cpp ${SRC})
    target_include_directories(sdriak_server_module_tests PRIVATE "src/" "${CMAKE_SOURCE_DIR}/core/tests" "${SDRPP_CORE_ROOT}/imgui")
    target_link_libraries(sdriak_server_module_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(sdriak_server_module_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME sdriak_server_module_tests COMMAND sdriak_server_module_tests)
    set_tests_properties(sdriak_server_module_tests PROPERTIES TIMEOUT 30)
    sdrpp_stage_runtime_dlls(sdriak_server_module_tests)
endif ()
