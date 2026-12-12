include("${CMAKE_CURRENT_LIST_DIR}/../cmake/patch_helpers.cmake")

# The regular standalone install rules also work with MSVC.
set(cmake_file "${SRC}/CMakeLists.txt")
file(READ "${cmake_file}" content)
patch_replace_or_fail(content "if(NOT FAAD_BUNDLED_MODE AND NOT MSVC)" "if(NOT FAAD_BUNDLED_MODE)")
file(WRITE "${cmake_file}" "${content}")
