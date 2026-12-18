cmake_minimum_required(VERSION 3.16)
project(advhd_emu LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
if(NINTENDO_SWITCH)
    # newlib hides LLONG_MAX under strict ANSI C++; use gnu++17 for devkitA64.
    set(CMAKE_CXX_EXTENSIONS ON)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
pkg_check_modules(SDL2_IMAGE REQUIRED IMPORTED_TARGET SDL2_image)
pkg_check_modules(SDL2_MIXER REQUIRED IMPORTED_TARGET SDL2_mixer)
pkg_check_modules(SDL2_TTF REQUIRED IMPORTED_TARGET SDL2_ttf)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)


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
if(NINTENDO_SWITCH)
    # devkitA64/newlib has no _setjmp/_longjmp or dynamic-loading support.
    # GCC 16's <limits.h> only defines LLONG_MAX for pre-C23 C, not C++;
    # Lua's luaconf.h uses LLONG_MAX to detect long long support.
    target_compile_definitions(lua53 PRIVATE "LLONG_MAX=__LONG_LONG_MAX__" "LLONG_MIN=(-LLONG_MAX-1LL)")
    target_link_libraries(lua53 PUBLIC m)
else()
    target_compile_definitions(lua53 PRIVATE LUA_USE_POSIX LUA_USE_DLOPEN)
    target_link_libraries(lua53 PUBLIC m dl)
endif()

set(ADVHD_SOURCES
    src/core/util.cpp
    src/core/arc.cpp
    src/core/ws2.cpp
    src/core/pna.cpp
    src/core/vm.cpp
    src/platform/config.cpp
    src/platform/nativesave.cpp
    src/platform/movie.cpp
    src/platform/luaui.cpp
    src/platform/switch_config.cpp
    src/platform/switch_launcher.cpp
    src/platform/main.cpp
)
if(NINTENDO_SWITCH)
    list(APPEND ADVHD_SOURCES src/platform/switch_iconv.cpp)
endif()
add_executable(advhd-emu ${ADVHD_SOURCES})

target_include_directories(advhd-emu PRIVATE src)
target_compile_options(advhd-emu PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(advhd-emu PRIVATE
    PkgConfig::SDL2
    PkgConfig::SDL2_IMAGE
    PkgConfig::SDL2_MIXER
    PkgConfig::SDL2_TTF
    PkgConfig::FFMPEG
    lua53
)
if(NINTENDO_SWITCH)
    target_compile_definitions(advhd-emu PRIVATE __SWITCH__ "LLONG_MAX=__LONG_LONG_MAX__" "LLONG_MIN=(-LLONG_MAX-1LL)")
    # FFmpeg's static portlib references zstd directly from its compress.c helper.
    # Append to the imported target so it lands after libav* on the link line.
    set_property(TARGET PkgConfig::FFMPEG APPEND PROPERTY INTERFACE_LINK_LIBRARIES zstd)

    # Bundle a CJK font in romfs (fonts/NotoSansCJK-Regular.ttc).  Override with
    # -DADVHD_SWITCH_FONT=/path/to/font.ttc; if none is found the NRO still builds
    # and looks for fonts on the SD card instead.
    set(ADVHD_SWITCH_FONT "" CACHE FILEPATH "CJK font embedded into the Switch NRO romfs")
    if(NOT ADVHD_SWITCH_FONT)
        foreach(cand
            "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
            "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc"
            "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc"
            "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf")
            if(EXISTS "${cand}")
                set(ADVHD_SWITCH_FONT "${cand}")
                break()
            endif()
        endforeach()
    endif()
    if(EXISTS "${ADVHD_SWITCH_FONT}")
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/romfs/fonts")
        configure_file("${ADVHD_SWITCH_FONT}"
                       "${CMAKE_CURRENT_BINARY_DIR}/romfs/fonts/NotoSansCJK-Regular.ttc" COPYONLY)
        message(STATUS "Switch romfs font: ${ADVHD_SWITCH_FONT}")
        nx_create_nro(advhd-emu ROMFS "${CMAKE_CURRENT_BINARY_DIR}/romfs")
    else()
        message(WARNING "No CJK font found for romfs; copy one to sdmc:/switch/advhd-emu/fonts/")
        nx_create_nro(advhd-emu)
    endif()
endif()
