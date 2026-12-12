include("${CMAKE_CURRENT_LIST_DIR}/../cmake/patch_helpers.cmake")

# The host FPU query misses Linux ARM64 and cannot describe an Android target.
set(cmake_file "${SRC}/ports/cmake/src/CMakeLists.txt")
file(READ "${cmake_file}" content)
patch_replace_or_fail(content
    "if(WIN32 OR (ARCH_IS_ARM64 AND APPLE))"
    "if(WIN32 OR ANDROID OR ARCH_IS_ARM64)")
file(WRITE "${cmake_file}" "${content}")
