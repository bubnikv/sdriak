#
# libmirisdr-6 — direct USB driver for Mirics-based receivers and SDRplay RSPs.
# The Windows utilities use the pthreads4w paths supplied by deps/CMakeLists.txt.
#
add_cmake_project(libmirisdr
    GIT_REPOSITORY https://github.com/BertoldVdb/libmirisdr-6
    # Also the tip of delterio/libmirisdr-6's main branch when ported.
    GIT_TAG        134a7e9ee91d074a34161b314b51b3f2cd9f6822
    GIT_SHALLOW    OFF
    PATCH_COMMAND  ${CMAKE_COMMAND} -DSRC=<SOURCE_DIR>
                   -P ${CMAKE_CURRENT_LIST_DIR}/patch_android.cmake
    CMAKE_ARGS
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON
        -DENABLE_SOAPY=OFF
)

set(DEP_libmirisdr_DEPENDS libusb)
if (WIN32)
    list(APPEND DEP_libmirisdr_DEPENDS pthreads)
endif ()

sdrpp_emit_imported_config(libmirisdr
    LIB_NAMES    mirisdr
    DLL_NAMES    mirisdr.dll
    HEADER       mirisdr.h
)
