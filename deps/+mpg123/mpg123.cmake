add_cmake_project(mpg123
    URL https://codeload.github.com/madebr/mpg123/tar.gz/31d1d478177ce923260cb6c69f037b9932c4dae5
    URL_HASH SHA256=91a52abd133e2c5b3b8265861f632711c5f7bbc31d738375f5925eb9a8adf453
    SOURCE_SUBDIR ports/cmake
    PATCH_COMMAND ${CMAKE_COMMAND} -DSRC=<SOURCE_DIR> -P ${CMAKE_CURRENT_LIST_DIR}/patch_mpg123.cmake
    CMAKE_ARGS
        -DBUILD_LIBOUT123=OFF
        -DBUILD_PROGRAMS=OFF
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON)

sdrpp_validate_dep(mpg123
    TARGET MPG123::libmpg123
    LIB_NAMES mpg123
    HEADER mpg123.h
    REQUIRES_CONFIG)
sdrpp_install_dep_licenses(mpg123 COPYING AUTHORS)
