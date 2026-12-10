include(${CMAKE_CURRENT_LIST_DIR}/../cmake/patch_helpers.cmake)

# The bundled FindThreads tries to run an Android executable on the host.
# Use CMake's libc pthread check on Android and keep the upstream Windows probe.
set(_threads "${SRC}/cmake/Modules/FindThreads.cmake")
file(READ "${_threads}" _content)
# A checkout with core.autocrlf=true has CRLF line endings; the needles are LF.
string(REPLACE "\r\n" "\n" _content "${_content}")
patch_replace_or_fail(_content "INCLUDE (CheckIncludeFiles)" [=[
IF(ANDROID)
  INCLUDE("${CMAKE_ROOT}/Modules/FindThreads.cmake")
  RETURN()
ENDIF()

include(CheckIncludeFiles)]=])
file(WRITE "${_threads}" "${_content}")

# The Android app only uses the library. miri_eeprom requires getentropy(),
# which is unavailable at the app's Android API level 24.
set(_cmake "${SRC}/src/CMakeLists.txt")
file(READ "${_cmake}" _content)
string(REPLACE "\r\n" "\n" _content "${_content}")
patch_replace_or_fail(_content "add_executable(miri_sdr miri_sdr.c)" [=[
set(INSTALL_TARGETS mirisdr_shared mirisdr_static)
if(NOT ANDROID)
add_executable(miri_sdr "miri_sdr.c")]=])
patch_replace_or_fail(_content
    "set(INSTALL_TARGETS mirisdr_shared mirisdr_static miri_sdr miri_fm miri_eeprom)"
    "list(APPEND INSTALL_TARGETS miri_sdr miri_fm miri_eeprom)")
patch_replace_or_fail(_content [=[
########################################################################
# Install built library files & utilities
########################################################################]=] [=[
endif() # NOT ANDROID

########################################################################
# Install built libraries and optional utilities
########################################################################]=])
file(WRITE "${_cmake}" "${_content}")

# macOS declares getentropy() in sys/random.h.
set(_eeprom "${SRC}/src/miri_eeprom.c")
file(READ "${_eeprom}" _content)
string(REPLACE "\r\n" "\n" _content "${_content}")
patch_replace_or_fail(_content [=[
#ifndef _WIN32
#include <unistd.h>
#endif]=] [=[
#ifndef _WIN32
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/random.h>
#endif
#endif]=])
file(WRITE "${_eeprom}" "${_content}")
