cmake_minimum_required(VERSION 3.16...3.24)
project(discord_integration)

if (NOT MSVC)
    add_compile_options(-fPIC)
endif ()

add_subdirectory("discord-rpc")
# The presence worker pumps IPC and owns the SDK's process-wide state.
target_compile_definitions(discord-rpc PUBLIC DISCORD_DISABLE_IO_THREAD)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_link_libraries(discord_integration PRIVATE discord-rpc)
target_include_directories(discord_integration PRIVATE "src/" "discord-rpc/include")
