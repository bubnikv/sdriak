add_cmake_project(fmt
    URL https://codeload.github.com/fmtlib/fmt/tar.gz/0147e08225db261f5689fc17a986ede7f1db56f0
    URL_HASH SHA256=5ffb356da688c23124930dcb4995f55f84b539d493927813aa861049a40b8997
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
sdrpp_install_dep_licenses(fmt LICENSE)
