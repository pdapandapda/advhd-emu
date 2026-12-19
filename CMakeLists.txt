cmake_minimum_required(VERSION 3.16)
project(advhd_emu LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
pkg_check_modules(SDL2_IMAGE REQUIRED IMPORTED_TARGET SDL2_image)
pkg_check_modules(SDL2_MIXER REQUIRED IMPORTED_TARGET SDL2_mixer)
pkg_check_modules(SDL2_TTF REQUIRED IMPORTED_TARGET SDL2_ttf)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
pkg_check_modules(PNG REQUIRED IMPORTED_TARGET libpng)


# ---------------------------------------------------------------------------
# Embedded Lua 5.3.6 (MIT) - used to execute the game's own UI scripts
# ---------------------------------------------------------------------------
file(GLOB LUA_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua-5.3.6/src/*.c)
list(REMOVE_ITEM LUA_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua-5.3.6/src/lua.c
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua-5.3.6/src/luac.c
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua-5.3.6/src/onelua.c
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua-5.3.6/src/ltests.c
)
add_library(lua53 STATIC ${LUA_SOURCES})
target_include_directories(lua53 PUBLIC third_party/lua-5.3.6/src)
target_compile_definitions(lua53 PRIVATE LUA_USE_POSIX LUA_USE_DLOPEN)
target_link_libraries(lua53 PUBLIC m dl)

add_executable(advhd-emu
    src/core/util.cpp
    src/core/arc.cpp
    src/core/ws2.cpp
    src/core/pna.cpp
    src/core/vm.cpp
    src/platform/config.cpp
    src/platform/nativesave.cpp
    src/platform/movie.cpp
    src/platform/luaui.cpp
    src/platform/main.cpp
)

target_include_directories(advhd-emu PRIVATE src)
target_compile_options(advhd-emu PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(advhd-emu PRIVATE
    PkgConfig::SDL2
    PkgConfig::SDL2_IMAGE
    PkgConfig::SDL2_MIXER
    PkgConfig::SDL2_TTF
    PkgConfig::FFMPEG
    PkgConfig::PNG
    lua53
)
