# When a deps install prefix is good enough for a build tree. Run by CTest:
# cmake -P deps_marker_tests.cmake
# cmake -P does not inherit the policies of the project.
cmake_minimum_required(VERSION 3.16...3.24)
include("${CMAKE_CURRENT_LIST_DIR}/../sdrpp_deps_marker.cmake")

string(RANDOM LENGTH 12 _nonce)
if (DEFINED ENV{TEMP})
    file(TO_CMAKE_PATH "$ENV{TEMP}" _temp)
else ()
    set(_temp "/tmp")
endif ()
set(_dir "${_temp}/deps_marker_tests_${_nonce}")
set(_marker "${_dir}/share/recipe-hash")
set(_failures 0)

# expect_missing(<what> <recipe hash> <roots> <the roots the prefix lacks>)
macro(expect_missing what hash roots expected)
    sdrpp_read_deps_marker("${_marker}" "${hash}" "with-roots:${hash}:${roots}" "${roots}" _missing _installed)
    if (NOT "${_missing}" STREQUAL "${expected}")
        message(SEND_ERROR "${what}: missing '${_missing}', expected '${expected}'")
        math(EXPR _failures "${_failures} + 1")
    endif ()
endmacro()

# As in deps/autobuild.cmake: read, build what is missing, record.
macro(build hash roots)
    sdrpp_read_deps_marker("${_marker}" "${hash}" "with-roots:${hash}:${roots}" "${roots}" _missing _installed)
    sdrpp_write_deps_marker("${_marker}" "${hash}" "${roots}" "${_installed}")
endmacro()

expect_missing("an empty prefix" A "fftw3,volk" "fftw3;volk")
expect_missing("an empty prefix, all packages" A "" "all")

# Two trees, one with a DAB decoder, configured in turns.
build(A "fftw3,volk")
expect_missing("the same tree" A "fftw3,volk" "")
expect_missing("a tree with more modules" A "faad2,fftw3,volk" "faad2")
build(A "faad2,fftw3,volk")
build(A "fftw3,volk")
expect_missing("the larger tree after the smaller one" A "faad2,fftw3,volk" "")
expect_missing("a tree with all packages" A "" "all")

# Other recipes or settings: nothing of the old build counts.
expect_missing("changed recipes" B "fftw3,volk" "fftw3;volk")
build(B "fftw3")
expect_missing("the old recipes again" A "fftw3" "fftw3")
expect_missing("a package of the old recipes" B "faad2,fftw3" "faad2")

build(B "")
expect_missing("any tree after all packages" B "faad2,fftw3" "")
build(B "fftw3")
expect_missing("all packages stay recorded" B "" "")

# A prefix cached by CI: a single line, for one exact set of roots.
file(WRITE "${_marker}" "with-roots:A:fftw3,volk\n")
expect_missing("a single-line marker with other roots" A "fftw3" "fftw3")
expect_missing("a single-line marker with the same roots" A "fftw3,volk" "")
build(A "fftw3,volk")
expect_missing("a single-line marker once read" A "fftw3" "")
expect_missing("a single-line marker does not cover more" A "faad2,fftw3,volk" "faad2")

file(REMOVE_RECURSE "${_dir}")
if (_failures EQUAL 0)
    message(STATUS "deps marker: ok")
endif ()
