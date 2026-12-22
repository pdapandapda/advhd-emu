cmake_minimum_required(VERSION 3.16)
project(advhd_emu LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
pkg_check_modules(SDL3_IMAGE REQUIRED IMPORTED_TARGET sdl3-image)
pkg_check_modules(SDL3_TTF REQUIRED IMPORTED_TARGET sdl3-ttf)
pkg_check_modules(VORBISFILE REQUIRED IMPORTED_TARGET vorbisfile)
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

set(ADVHD_SOURCES
    src/core/util.cpp
    src/core/arc.cpp
    src/core/ws2.cpp
    src/core/pna.cpp
    src/core/vm.cpp
    src/platform/config.cpp
    src/platform/audio.cpp
    src/platform/nativesave.cpp
    src/platform/movie.cpp
    src/platform/luaui.cpp
    src/platform/main.cpp
)

add_executable(advhd-emu ${ADVHD_SOURCES})

target_include_directories(advhd-emu PRIVATE src)
target_compile_options(advhd-emu PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(advhd-emu PRIVATE SDL_DISABLE_OLD_NAMES=1)
# Prefer the distribution SDL3 over any older /usr/local/lib build with the same soname
# (FFmpeg lives in /usr/local/lib, so CMake adds that to RPATH).
target_link_options(advhd-emu PRIVATE "-Wl,-rpath,/usr/lib/aarch64-linux-gnu")
target_link_libraries(advhd-emu PRIVATE
    PkgConfig::SDL3
    PkgConfig::SDL3_IMAGE
    PkgConfig::SDL3_TTF
    PkgConfig::VORBISFILE
    PkgConfig::FFMPEG
    PkgConfig::PNG
    lua53
)

# ---------------------------------------------------------------------------
# 合并仓库：统一前端 vnrun 通过 dlopen 加载 libadvhd_kernel.so
# main.cpp 以 -Dmain=advhd_main 编译，kernel_entry.cpp 导出 vn_kernel_api
# ---------------------------------------------------------------------------
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set_target_properties(lua53 PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(advhd_kernel SHARED ${ADVHD_SOURCES} src/kernel_entry.cpp)
target_include_directories(advhd_kernel PRIVATE src ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_compile_options(advhd_kernel PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(advhd_kernel PRIVATE SDL_DISABLE_OLD_NAMES=1 main=advhd_main)
target_link_options(advhd_kernel PRIVATE "-Wl,-rpath,/usr/lib/aarch64-linux-gnu")
target_link_libraries(advhd_kernel PRIVATE
    PkgConfig::SDL3
    PkgConfig::SDL3_IMAGE
    PkgConfig::SDL3_TTF
    PkgConfig::VORBISFILE
    PkgConfig::FFMPEG
    PkgConfig::PNG
    lua53
)
set_target_properties(advhd_kernel PROPERTIES OUTPUT_NAME "advhd_kernel")
