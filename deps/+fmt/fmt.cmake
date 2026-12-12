add_cmake_project(fmt
    # 12.1.0
    URL https://codeload.github.com/fmtlib/fmt/tar.gz/407c905e45ad75fc29bf0f9bb7c5c2fd3475976f
    URL_HASH SHA256=2bc1fe4a5b6d5d6a614239b4ca1d520e66e152a02d3d262684d26dfd6ab3438a
    CMAKE_ARGS
        -DFMT_DOC=OFF
        -DFMT_TEST=OFF
        -DFMT_INSTALL=ON
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON)

sdrpp_validate_dep(fmt
    TARGET fmt::fmt
    LIB_NAMES fmt fmtd
    HEADER format.h
    INCLUDE_SUBDIR fmt
    REQUIRES_CONFIG)
