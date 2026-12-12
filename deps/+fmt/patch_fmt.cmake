include("${CMAKE_CURRENT_LIST_DIR}/../cmake/patch_helpers.cmake")

set(cmake_file "${SRC}/CMakeLists.txt")
file(READ "${cmake_file}" content)
patch_replace_or_fail(content "set(FMT_LIB_NAME fmt)" [=[
if (BUILD_SHARED_LIBS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # Give the bundled library its own SONAME alongside distro fmt packages.
  set(FMT_LIB_NAME sdriak_fmt)
  set_target_properties(fmt PROPERTIES OUTPUT_NAME "${FMT_LIB_NAME}")
else ()
  set(FMT_LIB_NAME "fmt")
endif ()
]=])
file(WRITE "${cmake_file}" "${content}")
