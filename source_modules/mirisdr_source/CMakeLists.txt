cmake_minimum_required(VERSION 3.16...3.24)
project(mirisdr_source)

set(SRC src/main.cpp)
include(${SDRPP_MODULE_CMAKE})
sdrpp_link_dep(mirisdr_source libmirisdr)

# Older drivers also publish libmirisdr.pc. Check the headers and linked
# library together because upstream's package version still starts with 5.
include(CheckCSourceCompiles)
include(CMakePushCheckState)
cmake_push_check_state(RESET)
get_target_property(CMAKE_REQUIRED_LIBRARIES mirisdr_source LINK_LIBRARIES)
list(REMOVE_ITEM CMAKE_REQUIRED_LIBRARIES sdrpp_core)
unset(SDRPP_MIRISDR_HAS_V6_API CACHE)
check_c_source_compiles([=[
    #include <mirisdr.h>
    int main(void) {
        mirisdr_dev_t* receiver = 0;
        mirisdr_open_config_t open;
        mirisdr_stream_config_t stream;
        mirisdr_buffer_info_t info;
        mirisdr_open_config_default(&open);
        mirisdr_stream_config_default(&stream);
        return mirisdr_open_ex(&receiver, &open)
            + mirisdr_set_stream(receiver, &stream, 0)
            + mirisdr_get_buffer_info(receiver, &info);
    }
]=] SDRPP_MIRISDR_HAS_V6_API)
cmake_pop_check_state()
if (NOT SDRPP_MIRISDR_HAS_V6_API)
    message(FATAL_ERROR
        "mirisdr_source requires libmirisdr-6 headers and library with mirisdr_open_ex, "
        "mirisdr_set_stream, and mirisdr_get_buffer_info. Build the bundled dependency "
        "or point CMAKE_PREFIX_PATH at a compatible installation.")
endif ()

# An incremental build can link the new module without relinking sdriak.exe
# and running its runtime DLL staging step.
if (MSVC AND SDRPP_RUNTIME_OUTPUT_DIRECTORY AND TARGET libmirisdr::libmirisdr)
    get_target_property(_mirisdr_type libmirisdr::libmirisdr TYPE)
    if (_mirisdr_type STREQUAL "SHARED_LIBRARY")
        add_custom_command(TARGET mirisdr_source POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:libmirisdr::libmirisdr>" "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}"
            VERBATIM)
    endif ()
endif ()

if (OPT_BUILD_TESTS AND NOT ANDROID)
    add_executable(mirisdr_settings_tests tests/mirisdr_settings_tests.cpp)
    target_include_directories(mirisdr_settings_tests PRIVATE src "${CMAKE_SOURCE_DIR}/core/tests")
    target_link_libraries(mirisdr_settings_tests PRIVATE sdrpp_core)
    if (SDRPP_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(mirisdr_settings_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${SDRPP_RUNTIME_OUTPUT_DIRECTORY}")
    endif ()
    add_test(NAME mirisdr_settings_tests COMMAND mirisdr_settings_tests)
    sdrpp_stage_runtime_dlls(mirisdr_settings_tests)
endif ()
