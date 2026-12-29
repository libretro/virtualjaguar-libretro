# Virtual Jaguar standalone app -- SDL3 + Dear ImGui + OpenGL 3.3 core.
#
# Build (from the repo root):
#   cmake -S app -B app/build -DCMAKE_BUILD_TYPE=Release
#   cmake --build app/build -j
#   ctest --test-dir app/build -C Release --output-on-failure
#
# The core (C89) is compiled from the sources listed in ../Makefile.common and
# linked statically; the app (C++17) drives it through the retro_* API only.
# The core's own Makefile build is unaffected by anything in this directory.

cmake_minimum_required(VERSION 3.20)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# The app ships inside the core's releases, so it carries the core's version:
# CORE_BASE_VERSION in the top-level Makefile (e.g. "v3.9.1").  One source of
# truth means the packaging tag check, the About box, package metadata and the
# HTTP / RetroAchievements User-Agent can never drift from the core.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../Makefile" _vj_core_ver_line
     REGEX "^CORE_BASE_VERSION[ \t]*:=")
string(REGEX REPLACE "^CORE_BASE_VERSION[ \t]*:=[ \t]*v?([0-9]+\\.[0-9]+\\.[0-9]+).*$" "\\1"
       VJ_CORE_VERSION "${_vj_core_ver_line}")
if(NOT VJ_CORE_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "could not read CORE_BASE_VERSION from ../Makefile (got '${_vj_core_ver_line}')")
endif()

project(VirtualJaguar LANGUAGES C CXX
        VERSION ${VJ_CORE_VERSION}
        DESCRIPTION "Virtual Jaguar - Atari Jaguar emulator")

# macOS also compiles Objective-C++ (src/platform/platform_macos.mm: the native menu bar, Dock menu).
# Use the C++ compiler for it: CMake otherwise searches PATH on its own and can pick a different
# clang (e.g. an old Swift toolchain's) that cannot parse the current SDK headers.
if(APPLE)
    if(NOT DEFINED CACHE{CMAKE_OBJCXX_COMPILER})
        set(CMAKE_OBJCXX_COMPILER "${CMAKE_CXX_COMPILER}")
    endif()
    enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD_REQUIRED OFF)   # the core is built with the toolchain default
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# compile_commands.json beside the build: file_access_define_sync (VJPlatformTests.cmake, #1147) reads it to
# check that every translation unit agrees on the edition; editors and clangd use it too.  project() has
# already created the cache entry, EMPTY unless -DCMAKE_EXPORT_COMPILE_COMMANDS=... or the environment variable
# of that name said otherwise, so "empty" means "nobody chose" and turns it on; an explicit OFF is kept.
if("${CMAKE_EXPORT_COMPILE_COMMANDS}" STREQUAL "")
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
endif()

# Packaging (#839): install layout, Windows resources/subsystem, Linux desktop files.
# Deferred to the end of this file, so it sees every target and every feature's install().
include("${CMAKE_CURRENT_LIST_DIR}/cmake/VJPackage.cmake")

option(VJ_APP_SYSTEM_SDL3 "Use an installed SDL3 (find_package) instead of fetching one" OFF)
option(VJ_APP_BUILD_TESTS "Build the headless smoke tests (CTest)" ON)
option(VJ_APP_LTO "Link-time optimisation (IPO) for the core, libchdr and the app in Release / RelWithDebInfo builds" OFF)
# Discord Rich Presence (#833).  The default is the project's "Virtual Jaguar" application in the Discord developer
# portal (an application ID is public, not a secret).  CI can override it with the DISCORD_APP_ID repository variable,
# users with config key discord.app_id.  A fork builds with its own ID, or -DVJ_DISCORD_APP_ID= (empty) to switch the
# feature off (Settings > Discord then says why).
set(VJ_DISCORD_APP_ID "1559739062682787870" CACHE STRING "Discord application ID (digits) for Rich Presence; empty = none built in")
if(NOT VJ_DISCORD_APP_ID STREQUAL "" AND NOT VJ_DISCORD_APP_ID MATCHES "^[0-9]+$")
    message(FATAL_ERROR "VJ_DISCORD_APP_ID must be the numeric application ID from the Discord developer portal (got '${VJ_DISCORD_APP_ID}')")
endif()
# TV mode (#991): the setting a fresh config starts from (a stored ui.tv_mode wins; the key is written only when the user
# changes it, so this default can move between builds).  app-package.yml always passes it: manual for release tags and
# prerelease, auto for nightlies, PR builds and dev; a plain configure gets the default below.
set(VJ_TV_DEFAULT "auto" CACHE STRING "TV mode setting for a fresh config: auto (nightlies, PR builds) | manual (releases) | off")
if(NOT VJ_TV_DEFAULT MATCHES "^(auto|manual|off)$")
    message(FATAL_ERROR "VJ_TV_DEFAULT must be auto, manual or off (got '${VJ_TV_DEFAULT}')")
endif()
# Shaders (#1154): the preset a config that never chose one starts on.  A file in app/shaders/ (the first-party presets,
# shipped by every package whether or not the slang-shaders subset was bundled) or off.  Like VJ_TV_DEFAULT it is written
# to config.ini only once the user changes it, so it can move between builds; the app target alone sees it.
set(VJ_SHADER_DEFAULT "off" CACHE STRING "Shader preset for a fresh config: a file in app/shaders/ | off")
if(NOT VJ_SHADER_DEFAULT STREQUAL "off" AND NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${VJ_SHADER_DEFAULT}")
    message(FATAL_ERROR "VJ_SHADER_DEFAULT must be off or a preset file in app/shaders/ (got '${VJ_SHADER_DEFAULT}')")
endif()
# The build channel (#967 phase 3d, design section 8): release | candidate | nightly | dev.  Since the 4.0 flip (#1039 phase 5c) every
# channel defaults Settings > Interface > Emulation thread to On for users who never chose; a stored choice always wins.
# The channel still names the build in About and the log.  app-package.yml passes it per lane like VJ_TV_DEFAULT above;
# a plain configure is dev.  VJ_EMU_THREAD_DEFAULT_VALUE stays a variable so a channel can be defaulted Off again in one
# place (build_channel.h's static_assert checks it against emuThreadDefaultFor).
set(VJ_BUILD_CHANNEL "dev" CACHE STRING "release | candidate | nightly | dev: the build channel shown in About and the log (#967)")
set_property(CACHE VJ_BUILD_CHANNEL PROPERTY STRINGS release candidate nightly dev)
if(NOT VJ_BUILD_CHANNEL MATCHES "^(release|candidate|nightly|dev)$")
    message(FATAL_ERROR "VJ_BUILD_CHANNEL must be release, candidate, nightly or dev (got '${VJ_BUILD_CHANNEL}')")
endif()
set(VJ_EMU_THREAD_DEFAULT_VALUE 1)
add_library(vj_build_channel INTERFACE)
target_compile_definitions(vj_build_channel INTERFACE VJ_BUILD_CHANNEL="${VJ_BUILD_CHANNEL}" VJ_EMU_THREAD_DEFAULT=${VJ_EMU_THREAD_DEFAULT_VALUE})
option(VJ_MAC_APP_STORE "Build the sandboxed Mac App Store edition" OFF)
set(VJ_MAC_DIRECT_SPARKLE_SDK "" CACHE PATH "Sparkle SDK for the direct macOS distribution")
if(VJ_MAC_DIRECT_SPARKLE_SDK AND (NOT APPLE OR VJ_MAC_APP_STORE))
    message(FATAL_ERROR "Sparkle is only available for direct macOS builds")
endif()
if(VJ_MAC_APP_STORE AND NOT APPLE)
    message(FATAL_ERROR "VJ_MAC_APP_STORE requires macOS")
endif()
if(VJ_MAC_APP_STORE)
    # Use Apple's HID/GameController frameworks; no Homebrew runtime dlopen.
    set(SDL_HIDAPI_LIBUSB OFF CACHE BOOL "No external libusb in the Store edition" FORCE)
endif()
option(VJ_APP_WERROR "Treat warnings in app/ sources as errors" OFF)
option(VJ_APP_HTTP "Box art and database downloads (libcurl; WinHTTP on Windows). Off or missing: the library works from files and cached art" ON)
option(VJ_APP_FREETYPE "Rasterise UI fonts with FreeType (hinting + anti-aliasing choices; fetched, pinned, built static). Off: Dear ImGui's built-in stb_truetype" ON)
option(VJ_APP_NEURO "Neuro API client (src/neuro/, docs/neuro.md): Neuro-sama or another AI can play as Player 1" ON)
option(VJ_APP_BUNDLE_DB "Fetch the pinned libretro-database dat files at configure time and copy them next to the binary" ON)
set(VJ_APP_LIBRETRO_DB_DIR "" CACHE PATH
    "Offline builds: a folder holding 'Atari - Jaguar.dat' and 'Atari - Jaguar CD.dat' to use instead of downloading them")

# ThreadSanitizer over the app, the core and the tests (#967; the `tsan` job in .github/workflows/app.yml).  It must
# come before any target (SDL, the core) is defined so everything is instrumented.  Clang or GCC only.
option(VJ_APP_TSAN "Build with ThreadSanitizer (-fsanitize=thread)" OFF)
if(VJ_APP_TSAN)
    if(MSVC)
        message(FATAL_ERROR "VJ_APP_TSAN needs Clang or GCC")
    endif()
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/cmake")

# ---------------------------------------------------------------------------
# Dependencies (pinned; bump deliberately).
#   SDL3   release-3.4.16 (zlib)   Dear ImGui v1.92.8-docking (MIT)   rcheevos v12.5.0 (MIT)
# For offline/dev iteration: -DFETCHCONTENT_SOURCE_DIR_SDL3=<dir>
#                            -DFETCHCONTENT_SOURCE_DIR_IMGUI=<dir>
#                            -DFETCHCONTENT_SOURCE_DIR_FREETYPE=<dir>   (VJ_APP_FREETYPE, FreeType 2.14.1)
# ---------------------------------------------------------------------------
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

if(VJ_APP_SYSTEM_SDL3)
    find_package(SDL3 REQUIRED CONFIG)
else()
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON  CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF  CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(SDL3
        URL      https://www.libsdl.org/release/SDL3-3.4.16.tar.gz
                 https://github.com/libsdl-org/SDL/releases/download/release-3.4.16/SDL3-3.4.16.tar.gz
        URL_HASH SHA256=7322236cd12090c3eb40b9728be4d49c76f66ad17d04369584d4ecad5cf77c68
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(SDL3)
endif()

FetchContent_Declare(imgui
    URL      https://codeload.github.com/ocornut/imgui/tar.gz/refs/tags/v1.92.8-docking
             https://github.com/ocornut/imgui/archive/refs/tags/v1.92.8-docking.tar.gz
    URL_HASH SHA256=ca0653454ed371b7a87e9b0bc29a5d15c9be7f7c0fbe778042fc48c71df1d3d8
    DOWNLOAD_EXTRACT_TIMESTAMP ON)
FetchContent_GetProperties(imgui)
if(NOT imgui_POPULATED)
    FetchContent_MakeAvailable(imgui)
endif()

# FreeType (VJ_APP_FREETYPE, default ON; -DVJ_APP_FREETYPE=OFF falls back to stb_truetype): better small-size
# clarity through hinting.  FreeType License (BSD-like
# with a credit clause; FreeType documents it as compatible with GPLv3) -- see packaging/THIRD-PARTY-NOTICES.txt.
# Built static with every optional library switched off, so it needs nothing from the system.
if(VJ_APP_FREETYPE)
    set(FT_DISABLE_ZLIB   ON  CACHE BOOL "" FORCE)
    set(FT_DISABLE_BZIP2  ON  CACHE BOOL "" FORCE)
    set(FT_DISABLE_PNG    ON  CACHE BOOL "" FORCE)
    set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_BROTLI ON  CACHE BOOL "" FORCE)
    set(FT_ENABLE_ERROR_STRINGS OFF CACHE BOOL "" FORCE)
    set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
    set(_vj_saved_shared ${BUILD_SHARED_LIBS})
    set(BUILD_SHARED_LIBS OFF)
    FetchContent_Declare(freetype
        URL      https://codeload.github.com/freetype/freetype/tar.gz/refs/tags/VER-2-14-1
                 https://github.com/freetype/freetype/archive/refs/tags/VER-2-14-1.tar.gz
        URL_HASH SHA256=44bd69d1f0750603410cfd4f26f1c5523c5a3a087a2dfa8639b757dc7c6677be
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(freetype)
    set(BUILD_SHARED_LIBS ${_vj_saved_shared})
endif()

if(TARGET SDL3::SDL3)
    set(VJ_SDL3_TARGET SDL3::SDL3)
elseif(TARGET SDL3::SDL3-static)
    set(VJ_SDL3_TARGET SDL3::SDL3-static)
else()
    message(FATAL_ERROR "No SDL3 target found")
endif()

add_library(vj_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
target_include_directories(vj_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_link_libraries(vj_imgui PUBLIC ${VJ_SDL3_TARGET})
if(VJ_APP_FREETYPE)
    # Compiled as a separate source, NOT via IMGUI_ENABLE_FREETYPE: stb_truetype stays the atlas default,
    # so the Retro font renders exactly as before and FreeType is chosen per font (fonts_imgui.cpp).
    target_sources(vj_imgui PRIVATE ${imgui_SOURCE_DIR}/misc/freetype/imgui_freetype.cpp)
    target_include_directories(vj_imgui PUBLIC ${imgui_SOURCE_DIR}/misc/freetype)
    target_link_libraries(vj_imgui PUBLIC freetype)
    target_compile_definitions(vj_imgui PUBLIC VJ_HAVE_FREETYPE=1)
endif()
if(APPLE)
    target_compile_definitions(vj_imgui PUBLIC GL_SILENCE_DEPRECATION)
endif()

# ---------------------------------------------------------------------------
# The core.
# ---------------------------------------------------------------------------
# Optimised builds only: Release and RelWithDebInfo get LTO when it is asked for
# and the toolchain supports it; Debug never does.
set(VJ_LTO_ENABLED OFF)
if(VJ_APP_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _vj_ipo OUTPUT _vj_ipo_msg LANGUAGES C CXX)
    if(_vj_ipo)
        set(VJ_LTO_ENABLED ON)
    else()
        message(WARNING "VJ_APP_LTO requested but the toolchain has no IPO support: ${_vj_ipo_msg}")
    endif()
endif()
message(STATUS "App LTO: ${VJ_LTO_ENABLED}  (build type: ${CMAKE_BUILD_TYPE}${CMAKE_CONFIGURATION_TYPES})")
function(vj_optimise target)
    if(VJ_LTO_ENABLED)
        set_target_properties(${target} PROPERTIES
            INTERPROCEDURAL_OPTIMIZATION_RELEASE ON
            INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
    endif()
endfunction()
include(VJCore)

# ---------------------------------------------------------------------------
# Game library (#838): scanning, identification, box art.  vj_library has no GL
# and no ImGui, so the headless tests (app/tests) link it too.
# HTTP: SDL3 has no client.  libcurl where the platform ships it (macOS SDK,
# libcurl4-openssl-dev on Linux), WinHTTP on Windows (part of the OS, no
# dependency).  Neither found: the feature degrades to "no downloads".
# ---------------------------------------------------------------------------
find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Edition-dependent file access (#1147).  platform/file_access.h is a header
# switch: with VJ_MAC_APP_STORE it declares the security-scoped-bookmark
# implementation in file_access_macos.mm, without it inline SDL pass-throughs
# (remember() and forget() are no-ops).  Every translation unit that includes
# it must see the same answer: the 3.10.0 Store build defined it on the
# executable only, so vj_library's LibraryService called the no-ops and library
# folders lost their sandbox grant after a relaunch.  The define therefore lives
# on ONE target, vj_file_access, which also compiles the .mm exactly once;
# vj_library carries it PUBLIC, and every other target that includes the header
# or tests VJ_MAC_APP_STORE links it.  file_access_define_sync
# (cmake/VJFileAccessDefineCheck.cmake) fails when a translation unit drifts.
# ---------------------------------------------------------------------------
if(VJ_MAC_APP_STORE)
    add_library(vj_file_access STATIC src/platform/file_access_macos.mm)
    set_source_files_properties(src/platform/file_access_macos.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-Wno-deprecated-declarations")
    target_compile_definitions(vj_file_access PUBLIC VJ_MAC_APP_STORE=1)
    target_include_directories(vj_file_access PRIVATE src)   # config.h (restore() rewrites moved paths)
    target_link_libraries(vj_file_access PUBLIC ${VJ_SDL3_TARGET} "-framework Cocoa")
else()
    add_library(vj_file_access INTERFACE)
endif()

add_library(vj_library STATIC src/library.cpp src/library_lists.cpp src/library_service.cpp src/bios.cpp src/disc_hash.cpp src/http.cpp)
target_compile_definitions(vj_library PRIVATE VJ_APP_VERSION="${PROJECT_VERSION}")   # http.cpp User-Agent
target_include_directories(vj_library PUBLIC src)
target_link_libraries(vj_library PUBLIC vj_file_access ${VJ_SDL3_TARGET} Threads::Threads)   # library_service.cpp: files::openFolder/forget
# .chd track-1 checksums for disc identification (the same libchdr the core reads CHDs with)
target_include_directories(vj_library PRIVATE "${VJ_ROOT}/deps/libchdr/include")
target_link_libraries(vj_library PRIVATE vj_libchdr)
set(VJ_HTTP_BACKEND "none")
if(VJ_APP_HTTP)
    if(WIN32)
        target_compile_definitions(vj_library PRIVATE VJ_HTTP_WINHTTP)
        target_link_libraries(vj_library PRIVATE winhttp)
        set(VJ_HTTP_BACKEND "WinHTTP")
    else()
        find_package(CURL QUIET)
        if(CURL_FOUND)
            target_compile_definitions(vj_library PRIVATE VJ_HTTP_CURL)
            target_link_libraries(vj_library PRIVATE CURL::libcurl)
            set(VJ_HTTP_BACKEND "libcurl")
        endif()
    endif()
endif()
message(STATUS "App HTTP backend: ${VJ_HTTP_BACKEND}")
message(STATUS "App fonts via FreeType: ${VJ_APP_FREETYPE}  (OFF = stb_truetype)")
if(MSVC)
    target_compile_options(vj_library PRIVATE /W3 /utf-8)
    target_compile_definitions(vj_library PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(vj_library PRIVATE -Wall -Wextra -Wno-unused-parameter)
    if(VJ_APP_WERROR)
        target_compile_options(vj_library PRIVATE -Werror)
    endif()
endif()

# libretro-database dat files (CC-BY-SA-4.0; never committed here).  Pinned to a
# commit and SHA256 like SDL3 and Dear ImGui; copied next to the binary.
set(VJ_DB_COMMIT 12c21cf79f1e20eff6ac68b80875816c717d0a7a)
set(VJ_DB_DIR "${CMAKE_BINARY_DIR}/libretro-db")
set(VJ_DB_HAVE OFF)
if(VJ_APP_BUNDLE_DB)
    file(MAKE_DIRECTORY "${VJ_DB_DIR}")
    set(_vj_db_names "Atari - Jaguar.dat" "Atari - Jaguar CD.dat")
    set(_vj_db_paths "no-intro/Atari%20-%20Jaguar.dat" "redump/Atari%20-%20Jaguar%20CD.dat")
    set(_vj_db_sha256
        "704fdf2f14e14bdae07836f2ff5600c223b38df870d81dbcd3acc0f04c846299"
        "6cb715e076d7a3a3e106d33c73207aa8068256533bc2b4e08eb6e1ce19d3cc8f")
    set(_vj_db_ok 0)
    foreach(_i RANGE 0 1)
        list(GET _vj_db_names ${_i} _n)
        list(GET _vj_db_paths ${_i} _p)
        list(GET _vj_db_sha256 ${_i} _h)
        if(VJ_APP_LIBRETRO_DB_DIR AND EXISTS "${VJ_APP_LIBRETRO_DB_DIR}/${_n}")
            configure_file("${VJ_APP_LIBRETRO_DB_DIR}/${_n}" "${VJ_DB_DIR}/${_n}" COPYONLY)
            math(EXPR _vj_db_ok "${_vj_db_ok} + 1")
        else()
            # No EXPECTED_HASH: with it, a failed download is a configure error ("cannot compute hash on failed
            # download") instead of the warning below.  The hash is checked by hand once the file is here.
            file(DOWNLOAD
                "https://raw.githubusercontent.com/libretro/libretro-database/${VJ_DB_COMMIT}/metadat/${_p}"
                "${VJ_DB_DIR}/${_n}"
                TLS_VERIFY ON
                STATUS _st)
            list(GET _st 0 _rc)
            if(_rc EQUAL 0)
                file(SHA256 "${VJ_DB_DIR}/${_n}" _got)
                if(NOT _got STREQUAL _h)
                    set(_rc 1)
                    set(_st "1;\"SHA256 mismatch: ${_got}\"")
                endif()
            endif()
            if(_rc EQUAL 0)
                math(EXPR _vj_db_ok "${_vj_db_ok} + 1")
            else()
                file(REMOVE "${VJ_DB_DIR}/${_n}")
                message(WARNING "Could not fetch '${_n}' (${_st}). The game library will title games from file names "
                                "until 'Update database' is used; for offline builds set -DVJ_APP_LIBRETRO_DB_DIR=<dir>.")
            endif()
        endif()
    endforeach()
    if(_vj_db_ok GREATER 0)
        set(VJ_DB_HAVE ON)
    endif()
endif()

# ---------------------------------------------------------------------------
# The app.
# ---------------------------------------------------------------------------
set(VJ_APP_SOURCES
    src/main.cpp
    src/app.cpp
    src/dev_workflow.cpp
    src/gl_context.cpp
    src/paths.cpp
    src/instance.cpp
    src/config.cpp
    src/core_host.cpp
    src/emu_thread.cpp
    src/busy_overlay.cpp
    src/audio.cpp
    src/video.cpp
    src/aspect_choices.cpp
    src/present_util.cpp
    src/shaders.cpp
    src/shaders_ui.cpp
    src/input.cpp
    src/pad_profile.cpp
    src/desktop_nav.cpp
    src/desktop_nav_app.cpp
    src/desktop_nav_ui.cpp
    src/tv_more_settings.cpp
    src/hold_arbiter.cpp
    src/remap.cpp
    src/remap_ui.cpp
    src/devices.cpp
    src/router.cpp
    src/cheatsheet.cpp
    src/cheatsheet_ui.cpp
    src/devices_ui.cpp
    src/ui.cpp
    src/theme.cpp
    src/theme_style.cpp
    src/theme_custom.cpp
    src/theme_ui.cpp
    src/fonts.cpp
    src/fonts_system.cpp
    src/fonts_imgui.cpp
    src/fonts_ui.cpp
    src/settings_reset.cpp
    src/settings_reset_ui.cpp
    src/library_ui.cpp
    src/content_server.cpp
    src/content_server_browser.cpp
    src/content_server_ui.cpp
    src/bios_ui.cpp
    src/cheats.cpp
    src/cheat_store.cpp
    src/cheats_core.cpp
    src/cheats_ui.cpp
    src/ips.cpp
    src/ips_ui.cpp
    src/sha256.cpp
    src/achievements.cpp
    src/ach_event.cpp
    src/achievements_ui.cpp
    src/achievements_games.cpp
    src/ra_dash.cpp
    src/ra_images.cpp
    src/ach_http.cpp
    src/secret_store.cpp
    src/netplay.cpp
    src/netplay_addr.cpp
    src/netplay_ui.cpp
    # Debug tools (#652 / #833): the session, the Tools menu and one window (+ its pure logic) per tool.
    src/debug/debug_session.cpp
    src/debug/debug_core.cpp
    src/debug/debug_views.cpp
    src/debug/debug_ui.cpp
    src/debug/memory_view.cpp
    src/debug/bitmap_view.cpp
    src/debug/bitmap_ui.cpp
    src/debug/memory_ui.cpp
    src/debug/clut_ui.cpp
    src/debug/cheat_scan.cpp
    src/debug/scanner_actions.cpp
    src/debug/scanner_ui.cpp
    src/debug/op_decode.cpp
    src/debug/op_render.cpp
    src/debug/op_view.cpp
    src/debug/op_ui.cpp
    src/debug/texture_pack.cpp
    src/debug/texture_ui.cpp
    src/debug/blitter_log.cpp
    src/debug/blitter_feed.cpp
    src/debug/blitter_ui.cpp
    src/debug/bus_timeline_feed.cpp
    src/debug/bus_timeline_ui.cpp
    src/debug/audio_ring.cpp
    src/debug/scope_ui.cpp
    src/debug/symbol_table.cpp
    src/debug/symbol_store.cpp
    src/debug/source_listing.cpp
    src/debug/symbols_ui.cpp
    src/debug/file_watch.cpp
    src/debug/dev_boot.cpp
    src/desktop.cpp
    src/desktop_updates.cpp
    src/tv_script.cpp
    src/platform/commands.cpp
    src/platform/events.cpp
    src/platform/platform.cpp
    src/platform/file_url.cpp
    src/platform/tray.cpp
    src/platform/viewports.cpp
    src/tv/tv_focus.cpp
    src/tv/tv_nav.cpp
    src/tv/tv_mode.cpp
    src/tv/tv_style.cpp
    src/tv/tv_shell.cpp
    src/tv/tv_app_host.cpp
    src/tv/tv_ingame.cpp
    src/tv/tv_chrome.cpp
    src/tv/tv_home.cpp
    src/tv/tv_library.cpp
    src/tv/tv_details.cpp
    src/tv/tv_achievements.cpp
    src/tv/tv_overlays.cpp
    src/tv/tv_settings.cpp
    src/tv/tv_settings_model.cpp
    src/tv/tv_widgets.cpp
    src/discord_ipc.cpp
    src/discord_presence.cpp
    src/discord_app.cpp
    src/stall_probe.cpp)

# Neuro API client (docs/neuro.md): an AI plays as Player 1.  Off: no Settings > Neuro tab, no --neuro.
set(VJ_NEURO_SOURCES src/neuro/neuro_json.cpp src/neuro/neuro_ws.cpp src/neuro/neuro_actions.cpp
    src/neuro/neuro_profiles.cpp src/neuro/neuro_link.cpp src/neuro/neuro_agent.cpp src/neuro/neuro_watch.cpp)
if(VJ_APP_NEURO)
    list(APPEND VJ_APP_SOURCES ${VJ_NEURO_SOURCES} src/neuro/neuro_app.cpp)
else()
    list(APPEND VJ_APP_SOURCES src/neuro/neuro_json.cpp)   # the cheat store reads its manifest with it
endif()

# Native-OS integration (#833): one source per OS behind src/platform/platform_os.h.
if(APPLE)
    list(APPEND VJ_APP_SOURCES src/platform/platform_macos.mm)
    set_source_files_properties(src/platform/platform_macos.mm PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc;-Wno-deprecated-declarations")
elseif(WIN32)
    list(APPEND VJ_APP_SOURCES src/platform/platform_windows.cpp src/platform/software_gl_windows.cpp)
else()
    list(APPEND VJ_APP_SOURCES src/platform/platform_other.cpp)
endif()

# RetroAchievements (#836): rcheevos + HTTP transport.
include(VJRcheevos)

# macOS SDK libcurl: FindCURL sets CURL_INCLUDE_DIR to <SDK>/usr/include and CURL::libcurl passes
# it as -isystem.  CMake drops that only when it matches the compiler's implicit include list; when
# the list names another SDK (two Xcodes + a ccache-cached compiler probe), the C headers land ahead
# of libc++'s and every C++ file that links curl fails in <cstring>.  The SDK's usr/include is on
# the default search path anyway, so take it off the target.  Covers both find_package(CURL) calls
# (vj_library above, VJRcheevos) -- they share this one imported target.
if(APPLE AND TARGET CURL::libcurl)
    get_target_property(_vj_curl_target CURL::libcurl ALIASED_TARGET)
    if(NOT _vj_curl_target)
        set(_vj_curl_target CURL::libcurl)
    endif()
    get_target_property(_vj_curl_inc ${_vj_curl_target} INTERFACE_INCLUDE_DIRECTORIES)
    if(_vj_curl_inc)
        set(_vj_curl_inc_kept ${_vj_curl_inc})
        list(FILTER _vj_curl_inc_kept EXCLUDE REGEX "/SDKs/MacOSX[^/]*\\.sdk/usr/include/?$")
        if(NOT _vj_curl_inc_kept STREQUAL _vj_curl_inc)
            set_property(TARGET ${_vj_curl_target} PROPERTY INTERFACE_INCLUDE_DIRECTORIES ${_vj_curl_inc_kept})
            message(STATUS "libcurl: macOS SDK include dir left to the default search path")
        endif()
    endif()
endif()

# The login token's home (secret_store.cpp): macOS Keychain (Security.framework), Windows Credential
# Manager (advapi32), Linux libsecret loaded with dlopen at run time (no build dependency).
if(APPLE)
    find_library(VJ_SECURITY_FRAMEWORK Security REQUIRED)
    find_library(VJ_COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    set(VJ_SECRET_LIBS ${VJ_SECURITY_FRAMEWORK} ${VJ_COREFOUNDATION_FRAMEWORK})
elseif(WIN32)
    set(VJ_SECRET_LIBS advapi32)
else()
    set(VJ_SECRET_LIBS ${CMAKE_DL_LIBS})
endif()

include(VJShaders)   # librashader headers (pinned), vj_app_shaders(), shader tests

# Recording overlays (#1272): the drawing code is a static library the recorder's unit tests link too (it has no ImGui, no GL and no
# SDL of its own; overlay_store.cpp uses vj::Config, which every user of the store compiles).  Third party, compiled only here:
# stb_image + NanoSVG (app/third_party, overlay_image.cpp) and Dear ImGui's imstb_truetype.h (overlay_font.cpp, STBTT_STATIC like
# imgui_draw.cpp).  The font is Cousine, embedded from Dear ImGui's own misc/fonts at configure time.  Every edition links it (the Recorder
# draws through it).
set(_vj_ovl_font "${imgui_SOURCE_DIR}/misc/fonts/Cousine-Regular.ttf")
file(READ "${_vj_ovl_font}" _vj_ovl_hex HEX)
string(LENGTH "${_vj_ovl_hex}" _vj_ovl_hexlen)
math(EXPR _vj_ovl_size "${_vj_ovl_hexlen} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _vj_ovl_bytes "${_vj_ovl_hex}")
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/generated/overlay_font_data.cpp" CONTENT
"// Generated at configure time from Cousine-Regular.ttf (SIL OFL 1.1; the licence text is third_party/fonts/Cousine-OFL.txt and the end of packaging/THIRD-PARTY-NOTICES.txt).
#include <cstddef>
namespace vj::rec {
extern const unsigned char kBundledFontData[];
extern const size_t kBundledFontSize;
const unsigned char kBundledFontData[] = {${_vj_ovl_bytes}};
const size_t kBundledFontSize = ${_vj_ovl_size};
}  // namespace vj::rec
")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_vj_ovl_font}")
add_library(vj_record_overlay STATIC
    src/record/overlay_types.cpp src/record/overlay_vars.cpp src/record/overlay_blend.cpp src/record/overlay_layout.cpp
    src/record/overlay_file.cpp src/record/overlay_font.cpp src/record/overlay_text.cpp src/record/overlay_image.cpp src/record/overlay_engine.cpp
    src/record/overlay_store.cpp src/record/overlay_editor.cpp "${CMAKE_BINARY_DIR}/generated/overlay_font_data.cpp")
target_include_directories(vj_record_overlay PUBLIC src)
target_include_directories(vj_record_overlay PRIVATE third_party)
target_include_directories(vj_record_overlay SYSTEM PRIVATE "${imgui_SOURCE_DIR}")   # imstb_truetype.h
target_link_libraries(vj_record_overlay PUBLIC Threads::Threads)
if(MSVC)
    target_compile_options(vj_record_overlay PRIVATE /W3 /utf-8)
    target_compile_definitions(vj_record_overlay PRIVATE _CRT_SECURE_NO_WARNINGS)
    if(VJ_APP_WERROR)
        target_compile_options(vj_record_overlay PRIVATE /WX)
    endif()
else()
    target_compile_options(vj_record_overlay PRIVATE -Wall -Wextra -Wno-unused-parameter)
    if(VJ_APP_WERROR)
        target_compile_options(vj_record_overlay PRIVATE -Werror)
    endif()
endif()

# Video recording (#1261).  The neutral preset layer and the backend choice (#1271) are plain C++ with no OS API: one small library
# that the executable and every test that compiles record_flow.cpp link.
add_library(vj_record_neutral STATIC src/record/preset_neutral.cpp src/record/backend_select.cpp src/record/nv12.cpp)
target_include_directories(vj_record_neutral PUBLIC src)
if(MSVC)
    target_compile_options(vj_record_neutral PRIVATE /W3 /utf-8)
else()
    target_compile_options(vj_record_neutral PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# The macOS recording backend (#1271): AVFoundation / VideoToolbox in this process.  A library so the backend tests link it too.
if(APPLE)
    add_library(vj_record_avf STATIC src/record/backend_avf.mm)
    set_source_files_properties(src/record/backend_avf.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-Wno-deprecated-declarations")
    target_include_directories(vj_record_avf PUBLIC src)
    target_compile_options(vj_record_avf PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_link_libraries(vj_record_avf PUBLIC vj_record_neutral "-framework Foundation" "-framework AVFoundation" "-framework CoreMedia"
        "-framework CoreVideo" "-framework VideoToolbox" "-framework AudioToolbox")
endif()

# The Windows recording backend (#1271): Media Foundation's sink writer in this process.  Media Foundation's functions are looked up at
# run time (a Windows without it must still start) and its GUIDs are defined in the source (initguid.h); mfuuid is linked for any GUID
# a toolchain's headers only declare.  A library so the backend test links it too.
if(WIN32)
    add_library(vj_record_mf STATIC src/record/backend_mf.cpp)
    target_include_directories(vj_record_mf PUBLIC src)
    if(MSVC)
        target_compile_options(vj_record_mf PRIVATE /W3 /utf-8)
    else()
        target_compile_options(vj_record_mf PRIVATE -Wall -Wextra -Wno-unused-parameter)
    endif()
    target_link_libraries(vj_record_mf PUBLIC vj_record_neutral mfuuid ole32 Threads::Threads)
endif()

# Video recording (#1261, #1271).  Every edition has the Recorder, the presets, the windowed UI and a RecordBackend; the Mac App Store edition
# (a sandbox: no child process) has the macOS encoder only, so it gets none of ffmpeg's code: no backend, probe, process helper,
# install help, streaming, batch export or shader export (record/record_edition.h: VJ_RECORD_FFMPEG).
list(APPEND VJ_APP_SOURCES
    src/record/record_app.cpp src/record/record_flow.cpp src/record/record_ui.cpp src/record/recorder.cpp
    src/record/shader_capture.cpp src/record/backend_null.cpp src/record/record_presets.cpp src/record/record_hotkeys.cpp
    src/record/overlay_app.cpp src/record/overlay_ui.cpp)
if(NOT VJ_MAC_APP_STORE)
    list(APPEND VJ_APP_SOURCES
        src/record/record_ui_selftest.cpp src/record/backend_ffmpeg.cpp src/record/ffmpeg_args.cpp src/record/ffmpeg_probe.cpp
        src/record/install_hint.cpp src/record/mkv_stream.cpp src/record/proc.cpp src/record/vaapi_device.cpp
        # Streaming (#1275)
        src/record/stream_app.cpp src/record/stream_ui.cpp src/record/stream_args.cpp src/record/stream_config.cpp src/record/stream_pacer.cpp
        src/record/stream_queue.cpp src/record/stream_redact.cpp src/record/stream_session.cpp src/record/backend_stream.cpp
        src/record/ffmpeg_inspect.cpp src/record/export_queue.cpp src/record/export_plan.cpp src/record/export_job_ffmpeg.cpp
        src/record/export_session.cpp src/record/export_cli.cpp src/record/export_app.cpp src/record/export_ui.cpp
        src/record/export_shader_plan.cpp src/record/shader_lane.cpp src/record/export_shader_gl.cpp src/record/export_job_shader.cpp)
endif()
if(NOT APPLE AND NOT WIN32)
    list(APPEND VJ_APP_SOURCES src/record/backend_os_none.cpp)
endif()
if(VJ_MAC_APP_STORE)
    list(APPEND VJ_APP_SOURCES src/record/stream_none.cpp)   # no streaming without ffmpeg
endif()
if(APPLE)
    set(VJ_RECORD_AVF_LIB vj_record_avf)   # links vj_record_neutral itself (PUBLIC): naming it twice makes ld warn about a duplicate library
elseif(WIN32)
    set(VJ_RECORD_AVF_LIB vj_record_mf)   # (the variable names the OS backend's library, whichever it is)
else()
    set(VJ_RECORD_AVF_LIB vj_record_neutral)
endif()

add_executable(virtualjaguar ${VJ_APP_SOURCES})
target_link_libraries(virtualjaguar PRIVATE vj_record_overlay)
if(VJ_MAC_DIRECT_SPARKLE_SDK)
    if(NOT CMAKE_OSX_DEPLOYMENT_TARGET OR CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS "12.0")
        message(FATAL_ERROR "Sparkle 2.10.1 requires -DCMAKE_OSX_DEPLOYMENT_TARGET=12.0 or newer")
    endif()
    set(_vj_sparkle_framework "${VJ_MAC_DIRECT_SPARKLE_SDK}/Sparkle.framework")
    if(NOT EXISTS "${_vj_sparkle_framework}/Headers/Sparkle.h")
        message(FATAL_ERROR "Expected the pinned Sparkle SDK (see packaging/macos/fetch-sparkle.sh)")
    endif()
    target_sources(virtualjaguar PRIVATE src/platform/sparkle_macos.mm)
    set_source_files_properties(src/platform/sparkle_macos.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_definitions(virtualjaguar PRIVATE VJ_MAC_DIRECT_SPARKLE=1)
    target_link_libraries(virtualjaguar PRIVATE "${_vj_sparkle_framework}")
    set_property(TARGET virtualjaguar APPEND PROPERTY INSTALL_RPATH "@executable_path/../Frameworks")
endif()
vj_app_shaders(virtualjaguar)
vj_app_shader_assets(virtualjaguar)
set_target_properties(virtualjaguar PROPERTIES OUTPUT_NAME virtualjaguar)
vj_optimise(virtualjaguar)
target_include_directories(virtualjaguar PRIVATE src src/debug "${VJ_ROOT}/src/debug"
    "${VJ_ROOT}/deps/libchdr/deps/miniz-3.1.1")   # content_server.cpp: zip extraction on vj_libchdr's inflate
target_link_libraries(virtualjaguar PRIVATE vj_core vj_library vj_file_access vj_imgui vj_rcheevos ${VJ_RECORD_AVF_LIB} ${VJ_SDL3_TARGET} ${VJ_ACH_LIBS} ${VJ_SECRET_LIBS})
target_link_libraries(virtualjaguar PRIVATE vj_build_channel)
target_compile_definitions(virtualjaguar PRIVATE ${VJ_ACH_DEFS})
if(VJ_APP_NEURO)
    target_compile_definitions(virtualjaguar PRIVATE VJ_HAVE_NEURO=1)
endif()
message(STATUS "Discord Rich Presence application ID: ${VJ_DISCORD_APP_ID}")
message(STATUS "TV mode default for a fresh config: ${VJ_TV_DEFAULT}")
message(STATUS "Shader preset default for a fresh config: ${VJ_SHADER_DEFAULT}")
message(STATUS "Build channel: ${VJ_BUILD_CHANNEL} (emulation thread default ${VJ_EMU_THREAD_DEFAULT_VALUE})")
if(WIN32)
    include(packaging/windows/winsparkle.cmake)
    target_link_libraries(virtualjaguar PRIVATE iphlpapi ws2_32)   # netplay_addr.cpp: this machine's addresses; platform_windows.cpp: WSAStartup for the core
    target_link_libraries(virtualjaguar PRIVATE shell32)           # platform_windows.cpp: SHAddToRecentDocs, ShellExecuteW
endif()
if(APPLE)
    target_link_libraries(virtualjaguar PRIVATE "-framework Cocoa")
endif()
target_compile_definitions(virtualjaguar PRIVATE
    VJ_APP_VERSION="${PROJECT_VERSION}"
    VJ_DISCORD_APP_ID="${VJ_DISCORD_APP_ID}"
    VJ_TV_DEFAULT_SETTING="${VJ_TV_DEFAULT}"
    VJ_SHADER_DEFAULT_PRESET="${VJ_SHADER_DEFAULT}")
if(MSVC)
    target_compile_options(virtualjaguar PRIVATE /W3 /utf-8)
    target_compile_definitions(virtualjaguar PRIVATE _CRT_SECURE_NO_WARNINGS)
    if(VJ_APP_WERROR)
        target_compile_options(virtualjaguar PRIVATE /WX)
    endif()
else()
    target_compile_options(virtualjaguar PRIVATE -Wall -Wextra -Wno-unused-parameter)
    if(VJ_APP_WERROR)
        target_compile_options(virtualjaguar PRIVATE -Werror)
    endif()
endif()
if(VJ_DB_HAVE)
    add_custom_command(TARGET virtualjaguar POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${VJ_DB_DIR}" "$<TARGET_FILE_DIR:virtualjaguar>/libretro-db")
endif()
# Optional: sign the dev executable after every build (macOS).  A stable signature stops macOS
# re-asking for network/keychain access after each rebuild.  Uses VJ_SIGN_IDENTITY / .env / the
# login keychain like app/packaging/local-package.sh, else ad hoc.  Never fails the build.
# On by default on macOS: a plain local build is signed with your Developer ID / Apple Development
# identity when the keychain has one (ad hoc otherwise).  CI and packaging sign separately.
if(APPLE AND NOT DEFINED ENV{CI})
    set(_vj_sign_dev_default ON)
else()
    set(_vj_sign_dev_default OFF)
endif()
option(VJ_APP_SIGN_DEV_BUILD "Sign the dev executable after each build (macOS, local use)" ${_vj_sign_dev_default})
if(VJ_APP_SIGN_DEV_BUILD AND APPLE AND NOT VJ_MAC_APP_STORE AND NOT VJ_MAC_DIRECT_SPARKLE_SDK)
    add_custom_command(TARGET virtualjaguar POST_BUILD
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/packaging/local-package.sh"
                --sign-exe "$<TARGET_FILE:virtualjaguar>"
        VERBATIM)
endif()
# Windows: the executable keeps the console subsystem for now.  A GUI-subsystem
# build would swallow the headless smoke test's stdout; packaging (#839) decides.

# Install layout: the executable in <prefix>/bin; data that belongs beside it (the
# bundled cheat database, VJCheatData.cmake) goes to <prefix>/bin/cheats.
install(TARGETS virtualjaguar RUNTIME DESTINATION bin)

# The session's own sources (DebugSession marshals to DebugCore and fills DebugViews): every debug test that links
# debug_session.cpp links all three.
set(VJ_DEBUG_SESSION_SRCS src/debug/debug_session.cpp src/debug/debug_core.cpp src/debug/debug_views.cpp
    src/debug/symbol_store.cpp src/debug/symbol_table.cpp src/debug/source_listing.cpp)

# CPU debugger (debug tools WP4): vendored Musashi disassembler + cpu_view / cpu_ui + their tests.
include(VJDebugCpu)

# The libretro Jaguar cheat database (#835): pinned download, bundled by default.
include(VJCheatData)

# ---------------------------------------------------------------------------
# Headless smoke tests (SDL dummy drivers, no window, no GL).
# ---------------------------------------------------------------------------
if(VJ_APP_BUILD_TESTS)
    enable_testing()
    add_executable(vj_update_feed_test tests/update_feed_test.cpp src/neuro/neuro_json.cpp)
    target_include_directories(vj_update_feed_test PRIVATE src)
    add_test(NAME update_feed_unit COMMAND vj_update_feed_test)
    find_package(Python3 COMPONENTS Interpreter)   # gdb_threaded_halt (VJEmuThreadTests.cmake) drives a gdb client from Python
    include(VJSmokeTests)
    include(VJIpsTests)
    include(VJContentServerTests)
    include(VJAchTests)
    include(VJCheatTests)
    include(VJNetplayTests)
    include(VJDebugTests)
    include(VJPlatformTests)
    include(VJDiscordTests)
    if(VJ_APP_NEURO)
        include(VJNeuroTests)
    endif()
    include(VJThemeTests)
    include(VJEmuThreadTests)
    include(VJRecordTests)
    include(VJTvTests)
endif()
