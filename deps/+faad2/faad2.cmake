add_cmake_project(faad2
    URL https://codeload.github.com/knik0/faad2/tar.gz/693690e37f417d394a5e65296c75c2d971ffec58
    URL_HASH SHA256=f5eec8be25f8308c4d9f7cab1ddc37d3488a40db00ce9812da9757534984bb5a
    PATCH_COMMAND ${CMAKE_COMMAND} -DSRC=<SOURCE_DIR> -P ${CMAKE_CURRENT_LIST_DIR}/patch_faad2.cmake
    CMAKE_ARGS
        -DFAAD_BUILD_CLI=OFF
        -DFAAD_BUNDLED_MODE=OFF
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON)

set(_faad2_link_libraries "")
if (UNIX)
    set(_faad2_link_libraries m)
endif ()
sdrpp_emit_imported_config(faad2
    LIB_NAMES faad
    HEADER neaacdec.h
    LINK_LIBRARIES ${_faad2_link_libraries})
sdrpp_install_dep_licenses(faad2 COPYING AUTHORS)
