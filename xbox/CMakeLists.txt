cmake_minimum_required(VERSION 3.21)

# CMP0091 must be set before project() so that CMAKE_MSVC_RUNTIME_LIBRARY
# is honoured by all targets (including FetchContent sub-projects).
# Without NEW the old /MD flags from the GDK platform props take precedence
# and produce MSVCP140_APP.dll / VCRUNTIME140_APP.dll runtime dependencies.
cmake_policy(SET CMP0091 NEW)

project(newtonia CXX)

# ---------------------------------------------------------------
# GDK build for Newtonia — Xbox console and GDK Desktop (Windows PC)
# ---------------------------------------------------------------
#
# GDK Desktop — run on a Windows PC for rapid iteration (see xbox-dev.yml):
#
#   cmake -B xbox/build-desktop -S xbox -A Gaming.Desktop.x64
#   cmake --build xbox/build-desktop --config Release
#
# Xbox Series X|S:
#
#   cmake -B xbox/build -S xbox -A Gaming.Xbox.Scarlett.x64
#   cmake --build xbox/build --config Release
#
# No -DCMAKE_TOOLCHAIN_FILE is needed in GDK 2510+: the installer registers
# Gaming.Desktop.x64 / Gaming.Xbox.Scarlett.x64 as VS2022 MSBuild platforms.
#
# The GDK MSBuild platform automatically defines:
#   _GAMING_XBOX       (+ _GAMING_XBOX_SCARLETT) for Xbox targets
#   _GAMING_DESKTOP    for the Desktop target
# Both are handled by xbox_main.cpp; do not set them manually here.
#
# ANGLE (libEGL / libGLESv2) is NOT bundled with the GDK.  CI fetches the
# ANGLE.WindowsStore NuGet package and passes -DANGLE_INCLUDE_DIR /
# -DANGLE_LIB_DIR (see xbox-dev.yml); local builds can set the same cache
# variables, or set GDK_ROOT to enable the search fallbacks below.
# ---------------------------------------------------------------

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---------------------------------------------------------------
# Build path: GDK MSBuild platform vs plain MSVC (Ninja)
# ---------------------------------------------------------------
# Two ways to build:
#   * GDK platform : cmake -A Gaming.Desktop.x64  (VS generator)
#   * Plain MSVC   : cmake -G Ninja               (CI canary; see xbox-dev.yml)
#
# CI uses the Ninja path. The VS-generator path needs CMake to discover
# VCTargetsPath via an internally generated probe project that loads the GDK
# platform's WindowsSDK check; under BWOI (no installer, no SDK registry entry)
# that probe is unsolvable on hosted runners. Ninja invokes cl.exe directly —
# no MSBuild platform, no VCTargets, no probe.
#
# The GDK is still fully set up in the Ninja build: GDK_INCLUDE_DIR is passed
# from the BWOI-extracted GDK (…/Microsoft GDK/<ed>/windows/include) so the
# game compiles against the real GDK headers, and _GAMING_DESKTOP is defined
# (the MSBuild platform would otherwise inject it). This is the basis for the
# console target — the Scarlett build is the same structure pointed at the
# xbox/ tree with _GAMING_XBOX and the console libs.
if(CMAKE_GENERATOR_PLATFORM MATCHES "Gaming")
  set(GDK_PLATFORM_BUILD TRUE)
else()
  set(GDK_PLATFORM_BUILD FALSE)
endif()

# ---------------------------------------------------------------
# Static MSVC runtime — avoids VCRUNTIME140_APP.dll / MSVCP140_APP.dll
# ---------------------------------------------------------------
# The Gaming.Desktop.x64 MSBuild platform normally links the app-sandbox
# CRT variant (_APP.dll), which is not part of the standard Visual C++
# Redistributable and is therefore absent on machines without VS installed.
# Using the static runtime (/MT) embeds the CRT directly in the binary.
# This must be set before FetchContent so SDL2/SDL2_mixer use the same CRT.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    CACHE STRING "" FORCE)

# ---------------------------------------------------------------
# Sources — collect from root, weapon/, and view/, then exclude
# entry points that belong to other platforms.
# ---------------------------------------------------------------
# CONFIGURE_DEPENDS so an existing build tree re-checks the glob on every
# build: a shared-code .cpp added at root otherwise vanished from local
# xbox/build-* trees until a manual reconfigure (undefined symbol at link)
# — the same frozen-glob trap the root CMakeLists fixed.
file(GLOB ROOT_SRCS   CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/../*.cpp")
file(GLOB WEAPON_SRCS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/../weapon/*.cpp")
file(GLOB VIEW_SRCS   CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/../view/*.cpp")

set(ALL_SRCS ${ROOT_SRCS} ${WEAPON_SRCS} ${VIEW_SRCS})

# Exclude platform mains guarded by other preprocessor macros.
list(FILTER ALL_SRCS EXCLUDE REGEX "(android|web)_main\\.cpp$")
# glut.cpp uses FreeGLUT which is not available on Xbox.
list(FILTER ALL_SRCS EXCLUDE REGEX "glut\\.cpp$")
# iOS Objective-C++ file is not part of this build.
list(FILTER ALL_SRCS EXCLUDE REGEX "macos_window\\.mm$")

# ---------------------------------------------------------------
# SDL2 — fetched and compiled with the GDK toolchain so it picks
# up the correct platform abstraction layer automatically.
# ---------------------------------------------------------------
include(FetchContent)

# Force static builds for both SDL2 and SDL2_mixer so their
# INTERFACE_SDL2_SHARED properties agree and CMake doesn't error out.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

FetchContent_Declare(SDL2
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG        release-2.32.10   # pinned: branch tip (SDL2) drifts between CI runs — see issue #287
    GIT_SHALLOW    TRUE
)
set(SDL_SHARED           OFF CACHE BOOL "" FORCE)
set(SDL_STATIC           ON  CACHE BOOL "" FORCE)
set(SDL_TESTS            OFF CACHE BOOL "" FORCE)
# Belt-and-suspenders: SDL2 has its own CRT flag independent of
# CMAKE_MSVC_RUNTIME_LIBRARY; set both to guarantee /MT throughout.
set(SDL_FORCE_STATIC_VCRT ON  CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(SDL2)

# The Gaming.Desktop.x64 MSBuild platform defines __GDK__ for every
# compilation unit, including SDL2's.  SDL2's source then activates GDK
# code paths in SDL_dynapi.c (jump-table entries) and SDL_windowsevents.c
# (GDK_DispatchTaskQueue call), but SDL2's own CMake never adds SDL_gdk.cpp
# because it doesn't detect GDK through our VS2022-platform approach.
# Result: LNK2019 on SDL_GDKxxx_REAL symbols.
#
# Fix: undefine __GDK__ for SDL2's own object files via MSVC /U so SDL2
# uses its standard Win32 backend.  GDK Desktop is Win32-compatible, and
# our xbox_main.cpp handles all GDK PLM lifecycle events directly.
target_compile_options(SDL2-static PRIVATE /U__GDK__)

# SDL2_mixer: WAV + MP3 only (mirrors every other platform build).
FetchContent_Declare(SDL2_mixer
    GIT_REPOSITORY https://github.com/libsdl-org/SDL_mixer.git
    GIT_TAG        release-2.8.2   # pinned alongside SDL2
    GIT_SHALLOW    TRUE
)
set(SDL2MIXER_WAVPACK OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_FLAC    OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_OGG     OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_OPUS    OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_MOD     OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_MIDI    OFF CACHE BOOL "" FORCE)
set(SDL2MIXER_MP3     ON  CACHE BOOL "" FORCE)
set(SDL2MIXER_WAVE    ON  CACHE BOOL "" FORCE)
set(SDL2MIXER_SAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(SDL2_mixer)

# ---------------------------------------------------------------
# Online netplay backend — libdatachannel over WebRTC DataChannels.
# See NETPLAY.md. The whole recipe below (pins + three interop fixes)
# was proven by the Phase 0 spike (spike/netplay, netplay-spike.yml).
# ---------------------------------------------------------------
option(NEWTONIA_NET "Enable the online netplay backend (libdatachannel)" ON)

# Milestone 1 is Windows-only: console builds keep the seam disabled.
if(CMAKE_GENERATOR_PLATFORM MATCHES "Gaming\\.Xbox")
    set(NEWTONIA_NET OFF)
endif()

if(NEWTONIA_NET)
    # Nothing in this project is installed; skipping install rules also
    # sidesteps libdatachannel's install(EXPORT) failing because the
    # in-tree FetchContent mbedtls target is in no export set.
    set(CMAKE_SKIP_INSTALL_RULES ON)

    # libdatachannel's MbedTLS DTLS transport uses the DTLS-SRTP API even
    # with NO_MEDIA, and MbedTLS's default config compiles that API out.
    # The user config defines MBEDTLS_SSL_DTLS_SRTP for every TU in this
    # directory tree so the library and its consumers agree.
    add_compile_definitions(
        "MBEDTLS_USER_CONFIG_FILE=\"${CMAKE_SOURCE_DIR}/mbedtls_user_config.h\"")

    # Pins verified via ls-remote and the spike (see NETPLAY.md). No
    # GIT_SHALLOW: tags + submodules resolve unreliably when shallow, and
    # libdatachannel vendors libjuice/usrsctp/plog as submodules.
    FetchContent_Declare(MbedTLS
        GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
        GIT_TAG        v3.6.6
    )
    set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ENABLE_TESTING  OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(MbedTLS)

    # libdatachannel skips its find_package(MbedTLS) — which would search
    # the (empty) system — when an MbedTLS::MbedTLS target already exists,
    # so alias the in-tree targets to the imported-style names it links.
    if(NOT TARGET MbedTLS::MbedTLS)
        add_library(MbedTLS::MbedTLS    ALIAS mbedtls)
        add_library(MbedTLS::MbedX509   ALIAS mbedx509)
        add_library(MbedTLS::MbedCrypto ALIAS mbedcrypto)
    endif()

    # WS CA patch — see the root CMakeLists' copy (LEADERBOARD.md S1).
    # The source dir carries the tag. The patches edit files inside the
    # libjuice SUBMODULE, and on a pin bump git refuses to move a submodule
    # with local edits (the update step's stash covers the parent repo
    # only), so an existing build tree failed in the update step, before
    # the patch commands ever ran. A new tag gets a fresh clone instead.
    set(NEWTONIA_LDC_TAG v0.24.9)   # keep in lockstep with the root CMakeLists and build_netplay_deps.sh
    FetchContent_Declare(libdatachannel
        GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
        GIT_TAG        ${NEWTONIA_LDC_TAG}
        SOURCE_DIR     "${FETCHCONTENT_BASE_DIR}/libdatachannel-${NEWTONIA_LDC_TAG}-src"
        PATCH_COMMAND ${CMAKE_COMMAND}
            -DPATCH=${CMAKE_SOURCE_DIR}/../patches/libdatachannel-ws-ca-cert.patch
            -DREPO=<SOURCE_DIR>
            -P ${CMAKE_SOURCE_DIR}/../cmake/apply_patch.cmake
        COMMAND ${CMAKE_COMMAND}
            -DPATCH=${CMAKE_SOURCE_DIR}/../patches/libjuice-turn-release.patch
            -DREPO=<SOURCE_DIR>
            -P ${CMAKE_SOURCE_DIR}/../cmake/apply_patch.cmake
    )
    set(USE_MBEDTLS  ON  CACHE BOOL "" FORCE)
    set(NO_MEDIA     ON  CACHE BOOL "" FORCE)
    # WebSocket client stays ON since M2: it carries the room-code
    # signaling to the Cloudflare worker (see NETPLAY.md Milestone 2).
    set(NO_WEBSOCKET OFF CACHE BOOL "" FORCE)
    set(NO_EXAMPLES  ON  CACHE BOOL "" FORCE)
    set(NO_TESTS     ON  CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(libdatachannel)
endif()

# ---------------------------------------------------------------
# Executable
# ---------------------------------------------------------------
add_executable(newtonia ${ALL_SRCS})

# SDL2 GDK _REAL stubs — see sdl_gdk_stubs.cpp for full rationale.
target_sources(newtonia PRIVATE "${CMAKE_SOURCE_DIR}/sdl_gdk_stubs.cpp")

target_compile_definitions(newtonia PRIVATE
    _USE_MATH_DEFINES  # M_PI etc. for files that include <math.h> before SDL headers
)

# Version stamped into replay headers (REPLAY.md R4 seasons) — same
# resolution order and the same short describe format as the Makefile and the
# root CMakeLists: -DNEWTONIA_VERSION, then the environment, then git describe.
# Unresolvable (e.g. no git on the runner) leaves replay.h's "dev" default, so
# this can never fail a build. Resolved at BUILD time into a generated header
# (write-on-change) — cmake/version_stamp.cmake explains why the
# configure-time describe could not be kept fresh.
add_custom_target(newtonia_version_stamp
    COMMAND ${CMAKE_COMMAND}
            "-DOUT=${CMAKE_BINARY_DIR}/newtonia_version.h"
            "-DSRC_DIR=${CMAKE_SOURCE_DIR}/.."
            "-DPINNED=${NEWTONIA_VERSION}"
            -P "${CMAKE_SOURCE_DIR}/../cmake/version_stamp.cmake"
    BYPRODUCTS "${CMAKE_BINARY_DIR}/newtonia_version.h"
    COMMENT "Refreshing Newtonia version stamp")
add_dependencies(newtonia newtonia_version_stamp)
target_compile_definitions(newtonia PRIVATE NEWTONIA_VERSION_HEADER)
target_include_directories(newtonia PRIVATE "${CMAKE_BINARY_DIR}")

if(NEWTONIA_NET)
    # Activates net_transport_rtc.cpp (an empty TU everywhere else) and
    # net_available(); see net_transport.h.
    target_compile_definitions(newtonia PRIVATE NEWTONIA_NET_RTC)
    target_link_libraries(newtonia PRIVATE LibDataChannel::LibDataChannelStatic)
endif()
# On the GDK MSBuild platform _GAMING_DESKTOP is injected automatically; the
# plain Ninja build must define it so the Desktop entry point compiles.
if(NOT GDK_PLATFORM_BUILD)
    target_compile_definitions(newtonia PRIVATE _GAMING_DESKTOP)
endif()

# SDL_stdinc.h unconditionally defines M_PI, so when _USE_MATH_DEFINES is also
# set the Windows CRT re-defines it.  Suppress the resulting C4005 warning.
target_compile_options(newtonia PRIVATE /wd4005)

# Desktop: use the WINDOWS subsystem so no console window appears.
# /ENTRY:mainCRTStartup keeps the standard CRT startup calling main()
# instead of WinMain(), so SDL_SetMainReady() + main() work unchanged.
# Applies to both the GDK Desktop platform and the plain Ninja build.
if(CMAKE_GENERATOR_PLATFORM MATCHES "Desktop" OR NOT GDK_PLATFORM_BUILD)
    target_link_options(newtonia PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
endif()

# Plain Ninja build: wire in the GDK headers (the MSBuild platform would do
# this) so the game compiles against the real GDK, and link the Win32 libs the
# Desktop present path (GDI StretchDIBits) and SDL rely on. GDK_INCLUDE_DIR is
# passed by CI from the BWOI-extracted GDK.
if(NOT GDK_PLATFORM_BUILD)
    if(DEFINED GDK_INCLUDE_DIR)
        target_include_directories(newtonia PRIVATE "${GDK_INCLUDE_DIR}")
    endif()
    target_link_libraries(newtonia PRIVATE gdi32 user32)
endif()

target_include_directories(newtonia PRIVATE
    ${CMAKE_SOURCE_DIR}/..          # repo root (all .h files)
    ${CMAKE_SOURCE_DIR}/../weapon
    ${CMAKE_SOURCE_DIR}/../view
)

# ANGLE EGL/GLES2 headers — needed for the manual EGL context in xbox_main.cpp.
# ANGLE_INCLUDE_DIR is the directory containing EGL/ and GLES2/ subdirectories;
# set by the CI workflow from the GDK or ANGLE.WindowsStore NuGet package.
if(DEFINED ANGLE_INCLUDE_DIR)
    target_include_directories(newtonia PRIVATE "${ANGLE_INCLUDE_DIR}")
elseif(DEFINED ENV{GDK_ROOT})
    file(GLOB_RECURSE _egl_candidates "$ENV{GDK_ROOT}/gameKit/Include/egl.h")
    if(_egl_candidates)
        list(GET _egl_candidates 0 _egl_h)
        get_filename_component(_egl_dir "${_egl_h}" DIRECTORY)
        get_filename_component(_angle_inc "${_egl_dir}" DIRECTORY)
        target_include_directories(newtonia PRIVATE "${_angle_inc}")
    endif()
endif()

# ANGLE import libraries (libEGL.lib / libGLESv2.lib).
# When using -A Gaming.Desktop.x64 / -A Gaming.Xbox.Scarlett.x64 without a
# CMake toolchain file, the GDK MSBuild platform props add the ANGLE lib path
# as an MSBuild AdditionalLibraryDirectories entry that CMake does not
# automatically forward to the raw linker inputs it emits.
# ANGLE_LIB_DIR is located at configure time by the CI workflow and passed
# via -DANGLE_LIB_DIR=<path>; for local VS builds the platform props handle
# it automatically.
if(DEFINED ANGLE_LIB_DIR)
    target_link_directories(newtonia PRIVATE "${ANGLE_LIB_DIR}")
elseif(DEFINED ENV{GDK_ROOT})
    # Local fallback: search the GDK gameKit lib tree for libEGL.lib.
    file(TO_CMAKE_PATH "$ENV{GDK_ROOT}/gameKit/Lib" _gkit_lib)
    file(GLOB_RECURSE _egl_candidates "${_gkit_lib}/libEGL.lib")
    if(_egl_candidates)
        list(GET _egl_candidates 0 _egl_lib)
        get_filename_component(_angle_lib_dir "${_egl_lib}" DIRECTORY)
        message(STATUS "ANGLE lib dir (auto): ${_angle_lib_dir}")
        target_link_directories(newtonia PRIVATE "${_angle_lib_dir}")
    else()
        message(WARNING "libEGL.lib not found under ${_gkit_lib} — pass -DANGLE_LIB_DIR=<path>")
    endif()
endif()

target_link_libraries(newtonia PRIVATE
    SDL2-static
    SDL2_mixer
    libEGL
    libGLESv2
)

# ---------------------------------------------------------------
# Post-build: copy audio assets next to the executable so the
# game can locate them with relative paths at runtime.
# ---------------------------------------------------------------
add_custom_command(TARGET newtonia POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/../audio"
        "$<TARGET_FILE_DIR:newtonia>/audio"
    COMMENT "Copying audio assets"
)
