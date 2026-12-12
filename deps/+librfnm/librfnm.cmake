#
# librfnm — RFNM SDR driver (Alex Rouma's fork).
#
sdrpp_dep_is_system(spdlog _librfnm_spdlog_is_system)
set(_librfnm_cmake_args -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
if (NOT _librfnm_spdlog_is_system)
    # Replace any system spdlog path cached by an earlier configure.
    list(APPEND _librfnm_cmake_args
        "-Dspdlog_DIR:PATH=${SDRPP_DEPS_INSTALL_PREFIX}/lib/cmake/spdlog")
endif ()

add_cmake_project(librfnm
    GIT_REPOSITORY https://github.com/AlexandreRouma/librfnm
    # main @ 2026-05-31; bump when intentional.
    GIT_TAG        4e804ec4e77b7f5f1082bafb203f5ad97d65f85a
    GIT_SHALLOW    OFF
    PATCH_COMMAND  ${CMAKE_COMMAND}
                       -DSRC=<SOURCE_DIR>
                       -P ${CMAKE_CURRENT_LIST_DIR}/patch_librfnm.cmake
    CMAKE_ARGS ${_librfnm_cmake_args}
)

set(DEP_librfnm_DEPENDS libusb spdlog)

sdrpp_emit_imported_config(librfnm
    LIB_NAMES   rfnm librfnm
    DLL_NAMES   rfnm.dll librfnm.dll
    HEADER      librfnm.h
    INCLUDE_SUBDIR librfnm
)
