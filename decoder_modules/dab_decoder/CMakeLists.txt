cmake_minimum_required(VERSION 3.16...3.24)
project(dab_decoder)

set(SRC src/main.cpp)

include(${SDRPP_MODULE_CMAKE})
include(dependencies.cmake)

target_link_libraries(dab_decoder PRIVATE dab_receiver)
