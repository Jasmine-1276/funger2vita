cmake_minimum_required(VERSION 3.20)
project(funger2vita VERSION 0.1.0 LANGUAGES CXX)
add_custom_target(release_source_smoke
  COMMAND ${CMAKE_COMMAND} "-DROOT=${CMAKE_SOURCE_DIR}" "-DVITASDK=${VITASDK}" -P "${CMAKE_SOURCE_DIR}/cmake/release-source-smoke.cmake"
  USES_TERMINAL VERBATIM)

option(TERMINA_BUILD_TOOLS "Build the JSON/data validation tools" ON)
option(TERMINA_VITA "Build for PlayStation Vita using the VitaSDK toolchain" OFF)
option(TERMINA_ENABLE_DEBUG_TOOLS "Enable debug menu and disposable test scenes" ON)
# The published sources build only the PlayStation Vita packages. Desktop
# builds are a local development aid, enabled only by an untracked
# cmake/desktop-dev.cmake that is never part of a release.
if(NOT TERMINA_VITA)
  if(NOT EXISTS "${CMAKE_SOURCE_DIR}/cmake/desktop-dev.cmake")
    message(FATAL_ERROR
      "funger2vita builds only for PlayStation Vita.\n"
      "Configure with: cmake --preset vita-release (see README.md).")
  endif()
  include("${CMAKE_SOURCE_DIR}/cmake/desktop-dev.cmake")
endif()
# Development sources are optional: source-only distribution checkouts omit tests.
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/tests/random_test.cpp")
  set(BUILD_TESTING OFF CACHE BOOL "Build tests" FORCE)
endif()
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/tests/battle_rules_test.cpp" OR
   NOT EXISTS "${CMAKE_SOURCE_DIR}/tests/scene_fidelity_test.cpp" OR
   NOT EXISTS "${CMAKE_SOURCE_DIR}/src/skill_checks_battle.cpp" OR
   NOT EXISTS "${CMAKE_SOURCE_DIR}/src/skill_checks_scene.cpp")
  set(TERMINA_ENABLE_DEBUG_TOOLS OFF CACHE BOOL "Enable debug menu and disposable test scenes" FORCE)
endif()
if(TERMINA_VITA)
  set(BUILD_TESTING OFF CACHE BOOL "Build tests" FORCE)
  set(TERMINA_VITA_TITLEID "TRMN00001" CACHE STRING "Nine-character Vita application title ID")
  set(TERMINA_VITA_APP_NAME "funger2vita" CACHE STRING "Vita LiveArea application name")
  set(TERMINA_VITA_PACKAGE_NAME "termina" CACHE STRING "Vita VPK file basename")
  set(TERMINA_VITA_VERSION "01.00" CACHE STRING "Vita application version")
  set(TERMINA_VITA_ICON "" CACHE FILEPATH "Optional 128x128 Vita icon0.png")
  set(TERMINA_VITA_LIVEAREA_DIR "${CMAKE_SOURCE_DIR}/vita-livearea" CACHE PATH
    "Optional untracked folder with sce_sys/icon0.png and sce_sys/livearea/contents/")
  # System parental-control level (1-11, lower is more restrictive). Level 9
  # is the age-18 tier (PEGI 18 / ESRB M); 10-11 are Adults Only tiers.
  set(TERMINA_VITA_PARENTAL_LEVEL "9" CACHE STRING "Vita param.sfo PARENTAL_LEVEL (9 = ages 18+)")
  if(NOT TERMINA_VITA_PARENTAL_LEVEL MATCHES "^([1-9]|1[01])$")
    message(FATAL_ERROR "TERMINA_VITA_PARENTAL_LEVEL must be 1-11.")
  endif()
  string(LENGTH "${TERMINA_VITA_TITLEID}" TERMINA_VITA_TITLEID_LENGTH)
  if(NOT TERMINA_VITA_TITLEID_LENGTH EQUAL 9 OR
     NOT TERMINA_VITA_TITLEID MATCHES "^[A-Z0-9]+$")
    message(FATAL_ERROR "TERMINA_VITA_TITLEID must be exactly nine uppercase letters/digits.")
  endif()
  set(TERMINA_LOGICAL_WIDTH 960)
  set(TERMINA_LOGICAL_HEIGHT 544)
  set(TERMINA_WINDOW_WIDTH 960)
  set(TERMINA_WINDOW_HEIGHT 544)
  if(NOT VITASDK)
    message(FATAL_ERROR "TERMINA_VITA requires the official VitaSDK toolchain; configure with -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/vita.cmake.")
  endif()
  if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "The Vita target must be 32-bit ARM (sizeof(void*) must be 4); do not use a 64-bit host compiler.")
  endif()
else()
  set(TERMINA_LOGICAL_WIDTH 960)
  set(TERMINA_LOGICAL_HEIGHT 544)
  set(TERMINA_WINDOW_WIDTH 960)
  set(TERMINA_WINDOW_HEIGHT 544)
endif()
include(CTest)

if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(WIN32)
  # Source text and authored strings are UTF-8 regardless of Windows locale.
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
  if(MSVC)
    add_compile_options(/utf-8 /bigobj /permissive-)
  endif()
endif()

set(TERMINA_LIBCPP_INCLUDE_DIR "")
if(APPLE)
  execute_process(
    COMMAND xcrun --show-sdk-path
    OUTPUT_VARIABLE TERMINA_APPLE_SDK_PATH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
  if(TERMINA_APPLE_SDK_PATH)
    set(TERMINA_LIBCPP_INCLUDE_DIR "${TERMINA_APPLE_SDK_PATH}/usr/include/c++/v1")
  endif()
endif()

include(FetchContent)
find_package(nlohmann_json 3.11 QUIET)
if(NOT nlohmann_json_FOUND)
  message(STATUS "nlohmann_json not found; fetching the single-header JSON library")
  FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz)
  FetchContent_MakeAvailable(nlohmann_json)
endif()

find_package(SDL2 QUIET)
if(TARGET SDL2::SDL2)
  set(TERMINA_SDL2_TARGET SDL2::SDL2)
elseif(TARGET SDL2::SDL2-static)
  set(TERMINA_SDL2_TARGET SDL2::SDL2-static)
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(SDL2_PC REQUIRED IMPORTED_TARGET sdl2)
  set(TERMINA_SDL2_TARGET PkgConfig::SDL2_PC)
endif()
if(APPLE AND TARGET SDL2::SDL2 AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64" AND NOT CMAKE_OSX_ARCHITECTURES)
  get_target_property(TERMINA_SDL2_LOCATION SDL2::SDL2 IMPORTED_LOCATION)
  if(TERMINA_SDL2_LOCATION AND EXISTS "${TERMINA_SDL2_LOCATION}")
    execute_process(
      COMMAND file "${TERMINA_SDL2_LOCATION}"
      OUTPUT_VARIABLE TERMINA_SDL2_FILE_INFO
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET)
    if(TERMINA_SDL2_FILE_INFO MATCHES "x86_64")
      set(CMAKE_OSX_ARCHITECTURES "x86_64" CACHE STRING "Build architecture for SDL2 libraries" FORCE)
    endif()
  endif()
endif()

# PNG and OGG support are optional at configure time so the diagnostic
# placeholder build remains usable without the extension packages. When they
# are present, the game reads decrypted assets directly from the supplied root.
set(TERMINA_HAS_SDL_IMAGE 0)
find_package(SDL2_image QUIET CONFIG)
if(TARGET SDL2_image::SDL2_image)
  set(TERMINA_HAS_SDL_IMAGE 1)
  set(TERMINA_SDL_IMAGE_TARGET SDL2_image::SDL2_image)
elseif(TARGET SDL2_image::SDL2_image-static)
  set(TERMINA_HAS_SDL_IMAGE 1)
  set(TERMINA_SDL_IMAGE_TARGET SDL2_image::SDL2_image-static)
endif()

set(TERMINA_HAS_SDL_MIXER 0)
find_package(SDL2_mixer QUIET CONFIG)
if(TARGET SDL2_mixer::SDL2_mixer)
  set(TERMINA_HAS_SDL_MIXER 1)
  set(TERMINA_SDL_MIXER_TARGET SDL2_mixer::SDL2_mixer)
elseif(TARGET SDL2_mixer::SDL2_mixer-static)
  set(TERMINA_HAS_SDL_MIXER 1)
  set(TERMINA_SDL_MIXER_TARGET SDL2_mixer::SDL2_mixer-static)
endif()

if(NOT TERMINA_HAS_SDL_IMAGE OR NOT TERMINA_HAS_SDL_MIXER)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    if(NOT TERMINA_HAS_SDL_IMAGE)
      pkg_check_modules(SDL2_IMAGE QUIET IMPORTED_TARGET SDL2_image)
      if(TARGET PkgConfig::SDL2_IMAGE)
        set(TERMINA_HAS_SDL_IMAGE 1)
        set(TERMINA_SDL_IMAGE_TARGET PkgConfig::SDL2_IMAGE)
      endif()
    endif()
    if(NOT TERMINA_HAS_SDL_MIXER)
      pkg_check_modules(SDL2_MIXER QUIET IMPORTED_TARGET SDL2_mixer)
      if(TARGET PkgConfig::SDL2_MIXER)
        set(TERMINA_HAS_SDL_MIXER 1)
        set(TERMINA_SDL_MIXER_TARGET PkgConfig::SDL2_MIXER)
      endif()
    endif()
  endif()
endif()
if(TERMINA_VITA AND NOT TERMINA_HAS_SDL_IMAGE)
  message(FATAL_ERROR "Vita builds require SDL2_image with PNG support from the VitaSDK sysroot.")
endif()
if(TERMINA_VITA AND NOT TERMINA_HAS_SDL_MIXER)
  message(FATAL_ERROR "Vita builds require the VitaSDK sdl2_mixer port. Install it with: $VITASDK/bin/vdpm install sdl2_mixer")
endif()

set(TERMINA_HAS_VORBISFILE 0)
find_path(TERMINA_VORBISFILE_INCLUDE_DIR vorbis/vorbisfile.h)
find_library(TERMINA_VORBISFILE_LIBRARY NAMES vorbisfile)
if(TERMINA_VORBISFILE_INCLUDE_DIR AND TERMINA_VORBISFILE_LIBRARY)
  set(TERMINA_HAS_VORBISFILE 1)
endif()
if(TERMINA_VITA AND NOT TERMINA_HAS_VORBISFILE)
  message(FATAL_ERROR "Vita builds require libvorbisfile for OGG decoding. Install it with: $VITASDK/bin/vdpm install libvorbis")
endif()

set(TERMINA_HAS_FREETYPE 0)
find_package(Freetype QUIET)
set(TERMINA_FREETYPE_TARGET "")
if(Freetype_FOUND)
  set(TERMINA_HAS_FREETYPE 1)
  set(TERMINA_FREETYPE_TARGET Freetype::Freetype)
  message(STATUS "Termina text: FreeType detected; external RPG Maker GameFont rendering enabled.")
elseif(TERMINA_VITA)
  find_path(TERMINA_VITA_FREETYPE_INCLUDE_DIR ft2build.h
    HINTS "${VITASDK}/arm-vita-eabi/include/freetype2"
    NO_DEFAULT_PATH)
  find_library(TERMINA_VITA_FREETYPE_LIBRARY NAMES freetype
    HINTS "${VITASDK}/arm-vita-eabi/lib"
    NO_DEFAULT_PATH)
  if(TERMINA_VITA_FREETYPE_INCLUDE_DIR AND TERMINA_VITA_FREETYPE_LIBRARY)
    add_library(termina_vita_freetype UNKNOWN IMPORTED)
    set_target_properties(termina_vita_freetype PROPERTIES
      IMPORTED_LOCATION "${TERMINA_VITA_FREETYPE_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${TERMINA_VITA_FREETYPE_INCLUDE_DIR}")
    set(TERMINA_HAS_FREETYPE 1)
    set(TERMINA_FREETYPE_TARGET termina_vita_freetype)
    message(STATUS "Termina text: VitaSDK FreeType detected; external RPG Maker GameFont rendering enabled.")
  else()
    message(FATAL_ERROR
      "Vita builds require VitaSDK FreeType to render the supplied GameFont. "
      "Install it with: $VITASDK/bin/vdpm install freetype")
  endif()
else()
  message(STATUS "Termina text: FreeType not detected; diagnostic bitmap text fallback will be used.")
endif()

if(TERMINA_HAS_SDL_MIXER AND TERMINA_HAS_VORBISFILE)
  message(STATUS "Termina audio: SDL2_mixer and libvorbisfile detected; OGG/Vorbis S16 stereo playback enabled.")
else()
  message(STATUS "Termina audio: SDL2_mixer and libvorbisfile are both required; audio playback will be disabled if either is missing.")
endif()

add_library(termina_video STATIC src/video.cpp)
target_include_directories(termina_video PUBLIC include)
target_compile_definitions(termina_video PRIVATE TERMINA_VITA=$<BOOL:${TERMINA_VITA}>)
target_link_libraries(termina_video PUBLIC nlohmann_json::nlohmann_json ${TERMINA_SDL2_TARGET})
if(WIN32)
  target_link_libraries(termina_video PUBLIC mfplat mfreadwrite mfuuid ole32 d3d11 dxgi)
elseif(TERMINA_VITA)
  target_link_libraries(termina_video PUBLIC SceAvPlayer_stub SceSysmodule_stub SceGxm_stub SceSysmem_stub)
endif()

if(TERMINA_ENABLE_DEBUG_TOOLS)
add_library(termina_skill_checks STATIC src/skill_checks_battle.cpp src/skill_checks_scene.cpp)
target_include_directories(termina_skill_checks PRIVATE include)
target_link_libraries(termina_skill_checks PRIVATE nlohmann_json::nlohmann_json)
target_compile_definitions(termina_skill_checks PRIVATE TERMINA_VITA=$<BOOL:${TERMINA_VITA}>)
endif()

add_executable(termina
  src/main.cpp
  src/system_text_input.cpp
  src/map_audit.cpp src/map_audit_plan.cpp
  src/startup_log.cpp
  src/game.cpp
  src/debug.cpp src/debug_renderer.cpp src/overdraw.cpp
  src/battle.cpp src/battle_text.cpp
  src/menu.cpp
  src/menu_renderer.cpp
  src/window_cursor.cpp
  src/window_cursor_renderer.cpp
  src/battle_asset_renderer.cpp
  src/map.cpp
  src/renderer.cpp
  src/audio.cpp
  src/save.cpp)

target_include_directories(termina PRIVATE include)
if(TERMINA_LIBCPP_INCLUDE_DIR AND EXISTS "${TERMINA_LIBCPP_INCLUDE_DIR}/algorithm")
  target_include_directories(termina PRIVATE "${TERMINA_LIBCPP_INCLUDE_DIR}")
endif()
target_compile_definitions(termina PRIVATE
  TERMINA_ENABLE_DEBUG_TOOLS=$<BOOL:${TERMINA_ENABLE_DEBUG_TOOLS}>
  TERMINA_VITA=$<BOOL:${TERMINA_VITA}>
  TERMINA_LOGICAL_WIDTH=${TERMINA_LOGICAL_WIDTH}
  TERMINA_LOGICAL_HEIGHT=${TERMINA_LOGICAL_HEIGHT}
  TERMINA_WINDOW_WIDTH=${TERMINA_WINDOW_WIDTH}
  TERMINA_WINDOW_HEIGHT=${TERMINA_WINDOW_HEIGHT}
  TERMINA_HAS_SDL_IMAGE=${TERMINA_HAS_SDL_IMAGE}
  TERMINA_HAS_SDL_MIXER=${TERMINA_HAS_SDL_MIXER}
  TERMINA_HAS_VORBISFILE=${TERMINA_HAS_VORBISFILE}
  TERMINA_HAS_FREETYPE=${TERMINA_HAS_FREETYPE})
if(WIN32 AND NOT TERMINA_VITA AND TERMINA_GAME_DATA)
  get_filename_component(TERMINA_DEFAULT_GAME_DATA_DIR
    "${TERMINA_GAME_DATA}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
  get_filename_component(TERMINA_DEFAULT_GAME_ROOT
    "${TERMINA_DEFAULT_GAME_DATA_DIR}" DIRECTORY)
  file(TO_CMAKE_PATH "${TERMINA_DEFAULT_GAME_ROOT}" TERMINA_DEFAULT_GAME_ROOT_CMAKE)
  target_compile_definitions(termina PRIVATE
    "TERMINA_DEFAULT_GAME_ROOT=\"${TERMINA_DEFAULT_GAME_ROOT_CMAKE}\"")
endif()
target_link_libraries(termina PRIVATE termina_video nlohmann_json::nlohmann_json ${TERMINA_SDL2_TARGET})
if(TERMINA_HAS_SDL_IMAGE)
  target_link_libraries(termina PRIVATE ${TERMINA_SDL_IMAGE_TARGET})
endif()
if(TERMINA_HAS_SDL_MIXER)
  target_link_libraries(termina PRIVATE ${TERMINA_SDL_MIXER_TARGET})
endif()
if(TERMINA_HAS_VORBISFILE)
  target_include_directories(termina PRIVATE "${TERMINA_VORBISFILE_INCLUDE_DIR}")
  target_link_libraries(termina PRIVATE "${TERMINA_VORBISFILE_LIBRARY}")
endif()
if(TERMINA_HAS_FREETYPE)
  target_link_libraries(termina PRIVATE ${TERMINA_FREETYPE_TARGET})
endif()
if(TERMINA_VITA AND TERMINA_HAS_FREETYPE)
  find_library(TERMINA_VITA_PNG_LIBRARY NAMES png
    HINTS "${VITASDK}/arm-vita-eabi/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(TERMINA_VITA_BZIP2_LIBRARY NAMES bz2
    HINTS "${VITASDK}/arm-vita-eabi/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(TERMINA_VITA_ZLIB_LIBRARY NAMES z
    HINTS "${VITASDK}/arm-vita-eabi/lib" NO_DEFAULT_PATH REQUIRED)
  target_link_libraries(termina PRIVATE
    "${TERMINA_VITA_PNG_LIBRARY}"
    "${TERMINA_VITA_BZIP2_LIBRARY}"
    "${TERMINA_VITA_ZLIB_LIBRARY}")
endif()
if(TARGET SDL2::SDL2main)
  target_link_libraries(termina PRIVATE SDL2::SDL2main)
endif()
if(TERMINA_VITA)
  # The SDK linker script reserves this space between the read-only and data
  # segments for vita-elf-create's SCE metadata. Without headroom, a code-size
  # change can leave less than one page and make the VELF conversion overlap.
  target_link_options(termina PRIVATE "LINKER:--defsym=__sce_headroom=0x10000")
  find_library(TERMINA_VITA_SDL2_ARCHIVE NAMES SDL2 REQUIRED)
  target_link_libraries(termina PRIVATE
    stdc++
    "-Wl,--whole-archive" pthread "-Wl,--no-whole-archive"
    "${TERMINA_VITA_SDL2_ARCHIVE}" SceIme_stub SceSysmodule_stub SceLibKernel_stub)
  target_sources(termina PRIVATE src/vita_dxt5_probe.cpp)
  if(TERMINA_VITA_TITLEID STREQUAL "TRMNTEST1")
    target_compile_definitions(termina PRIVATE TERMINA_TEST_DDS_BUNDLE=1)
  endif()
  foreach(symbol sceGxmSetFragmentTexture SDL_DestroyTexture SDL_RenderCopy SDL_RenderCopyF SDL_RenderCopyEx SDL_RenderCopyExF)
    target_link_options(termina PRIVATE "LINKER:--wrap=${symbol}")
  endforeach()

  include("${VITASDK}/share/vita.cmake")
  # vita_create_vpk appends APP_VER/TITLE_ID to these vita-mksfoex flags.
  # Assigned, not appended, so repeated configures cannot duplicate entries.
  set(VITA_MKSFOEX_FLAGS "-d PARENTAL_LEVEL=${TERMINA_VITA_PARENTAL_LEVEL}")
  vita_create_self(termina.self termina)
  set(TERMINA_VPK_LICENSE_FILES
    "${CMAKE_SOURCE_DIR}/LICENSE" "licenses/LICENSE"
    "${CMAKE_SOURCE_DIR}/THIRD_PARTY_NOTICES.md" "licenses/THIRD_PARTY_NOTICES.md")
  file(GLOB TERMINA_DEPENDENCY_LICENSES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/LICENSES/*.txt")
  foreach(notice IN LISTS TERMINA_DEPENDENCY_LICENSES)
    get_filename_component(notice_name "${notice}" NAME)
    list(APPEND TERMINA_VPK_LICENSE_FILES "${notice}" "licenses/LICENSES/${notice_name}")
  endforeach()
  # Bubble art is derived from the game and is never tracked. A local
  # vita-livearea/ folder (sce_sys/icon0.png, sce_sys/livearea/contents/*)
  # is packaged when present; TERMINA_VITA_ICON overrides only the icon.
  set(TERMINA_VPK_ART_FILES)
  if(EXISTS "${TERMINA_VITA_LIVEAREA_DIR}/sce_sys/icon0.png")
    list(APPEND TERMINA_VPK_ART_FILES "${TERMINA_VITA_LIVEAREA_DIR}/sce_sys/icon0.png" sce_sys/icon0.png)
  endif()
  # startup.png is used by gated styles (a1...); frame1.png by gate-less ad0.
  foreach(item bg.png startup.png frame1.png template.xml)
    set(source "${TERMINA_VITA_LIVEAREA_DIR}/sce_sys/livearea/contents/${item}")
    if(EXISTS "${source}")
      list(APPEND TERMINA_VPK_ART_FILES "${source}" "sce_sys/livearea/contents/${item}")
    endif()
  endforeach()
  if(TERMINA_VITA_ICON)
    if(NOT EXISTS "${TERMINA_VITA_ICON}")
      message(FATAL_ERROR "TERMINA_VITA_ICON does not exist: ${TERMINA_VITA_ICON}")
    endif()
    list(FIND TERMINA_VPK_ART_FILES sce_sys/icon0.png icon_index)
    if(NOT icon_index EQUAL -1)
      math(EXPR icon_source "${icon_index} - 1")
      list(REMOVE_AT TERMINA_VPK_ART_FILES ${icon_source} ${icon_source})
    endif()
    list(APPEND TERMINA_VPK_ART_FILES "${TERMINA_VITA_ICON}" sce_sys/icon0.png)
  endif()
  vita_create_vpk(${TERMINA_VITA_PACKAGE_NAME}.vpk "${TERMINA_VITA_TITLEID}" termina.self
    VERSION "${TERMINA_VITA_VERSION}"
    NAME "${TERMINA_VITA_APP_NAME}"
    FILE ${TERMINA_VPK_ART_FILES} ${TERMINA_VPK_LICENSE_FILES})
endif()

if(MSVC)
  target_compile_options(termina PRIVATE /W4 /permissive-)
else()
  target_compile_options(termina PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(TERMINA_BUILD_TOOLS AND EXISTS "${CMAKE_SOURCE_DIR}/tools/validate_data.py")
  set(TERMINA_GAME_DATA "" CACHE PATH "Path to the original game's data directory")
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND AND TERMINA_GAME_DATA)
    add_custom_target(validate_data
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/validate_data.py ${TERMINA_GAME_DATA}
      WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
      COMMENT "Validating external RPG Maker MV JSON data")
  endif()
endif()

if(BUILD_TESTING)
  add_executable(termina_random_test tests/random_test.cpp)
  target_include_directories(termina_random_test PRIVATE include)
  add_test(NAME random_distribution COMMAND termina_random_test)
  add_executable(termina_dxt5_test tests/dxt5_test.cpp)
  target_include_directories(termina_dxt5_test PRIVATE include)
  add_test(NAME dxt5_edge_cases COMMAND termina_dxt5_test)
  add_executable(termina_window_cursor_test tests/window_cursor_test.cpp src/window_cursor.cpp)
  target_include_directories(termina_window_cursor_test PRIVATE include)
  target_link_libraries(termina_window_cursor_test PRIVATE nlohmann_json::nlohmann_json ${TERMINA_SDL2_TARGET})
  if(WIN32)
    target_compile_definitions(termina_window_cursor_test PRIVATE SDL_MAIN_HANDLED)
  endif()
  add_test(NAME window_cursor_reference COMMAND termina_window_cursor_test "${CMAKE_SOURCE_DIR}/tests/window_cursor_canvas_samples.json")
  add_executable(termina_camera_bounds_test tests/camera_bounds_test.cpp)
  target_include_directories(termina_camera_bounds_test PRIVATE include)
  if(TERMINA_LIBCPP_INCLUDE_DIR AND EXISTS "${TERMINA_LIBCPP_INCLUDE_DIR}/algorithm")
    target_include_directories(termina_camera_bounds_test PRIVATE "${TERMINA_LIBCPP_INCLUDE_DIR}")
  endif()
  add_test(NAME camera_viewport_bounds COMMAND termina_camera_bounds_test)

  add_executable(termina_battle_viewport_test tests/battle_viewport_test.cpp)
  target_include_directories(termina_battle_viewport_test PRIVATE include)
  if(TERMINA_LIBCPP_INCLUDE_DIR AND EXISTS "${TERMINA_LIBCPP_INCLUDE_DIR}/algorithm")
    target_include_directories(termina_battle_viewport_test PRIVATE "${TERMINA_LIBCPP_INCLUDE_DIR}")
  endif()
  add_test(NAME battle_viewport_bounds COMMAND termina_battle_viewport_test)

  add_executable(termina_input_test tests/keyboard_input_test.cpp)
  target_include_directories(termina_input_test PRIVATE include)
  if(TERMINA_LIBCPP_INCLUDE_DIR AND EXISTS "${TERMINA_LIBCPP_INCLUDE_DIR}/algorithm")
    target_include_directories(termina_input_test PRIVATE "${TERMINA_LIBCPP_INCLUDE_DIR}")
  endif()
  target_link_libraries(termina_input_test PRIVATE SDL2::SDL2)
  if(WIN32)
    target_compile_definitions(termina_input_test PRIVATE SDL_MAIN_HANDLED)
  endif()
  add_test(NAME keyboard_input_axis_priority COMMAND termina_input_test)
  add_executable(termina_overdraw_test tests/overdraw_test.cpp src/overdraw.cpp)
  target_include_directories(termina_overdraw_test PRIVATE include)
  target_link_libraries(termina_overdraw_test PRIVATE ${TERMINA_SDL2_TARGET})
  if(WIN32)
    target_compile_definitions(termina_overdraw_test PRIVATE SDL_MAIN_HANDLED)
  endif()
  add_test(NAME overdraw_pixel_coverage COMMAND termina_overdraw_test)

  if(TERMINA_GAME_DATA)
    get_filename_component(TERMINA_GAME_ROOT "${TERMINA_GAME_DATA}" DIRECTORY)
    if(TERMINA_HAS_VORBISFILE AND TERMINA_HAS_SDL_MIXER)
      add_executable(termina_audio_save_test tests/audio_save_test.cpp src/audio.cpp src/startup_log.cpp)
      target_include_directories(termina_audio_save_test PRIVATE include "${TERMINA_VORBISFILE_INCLUDE_DIR}")
      target_compile_definitions(termina_audio_save_test PRIVATE TERMINA_VITA=0
        TERMINA_HAS_VORBISFILE=1 TERMINA_HAS_SDL_MIXER=1 TERMINA_AUDIO_TESTING=1)
      target_link_libraries(termina_audio_save_test PRIVATE nlohmann_json::nlohmann_json
        ${TERMINA_SDL2_TARGET} ${TERMINA_SDL_MIXER_TARGET} "${TERMINA_VORBISFILE_LIBRARY}")
      if(WIN32)
        target_compile_definitions(termina_audio_save_test PRIVATE SDL_MAIN_HANDLED)
      endif()
      add_test(NAME save_audio_playback COMMAND termina_audio_save_test "${TERMINA_GAME_ROOT}")
      add_test(NAME sound_effect_playback COMMAND termina_audio_save_test "${TERMINA_GAME_ROOT}" --effects)
      set_tests_properties(save_audio_playback sound_effect_playback PROPERTIES ENVIRONMENT "SDL_AUDIODRIVER=dummy")
    endif()
    add_executable(termina_runtime_regression_test
      tests/runtime_regression_test.cpp
      src/debug.cpp
      src/startup_log.cpp
      src/game.cpp
      src/battle.cpp src/battle_text.cpp
      src/menu.cpp
      src/map.cpp
      src/save.cpp)
    target_include_directories(termina_runtime_regression_test PRIVATE include)
    if(TERMINA_LIBCPP_INCLUDE_DIR AND EXISTS "${TERMINA_LIBCPP_INCLUDE_DIR}/algorithm")
      target_include_directories(termina_runtime_regression_test PRIVATE "${TERMINA_LIBCPP_INCLUDE_DIR}")
    endif()
    target_link_libraries(termina_runtime_regression_test PRIVATE nlohmann_json::nlohmann_json)
    add_test(NAME gameplay_input_regressions
      COMMAND termina_runtime_regression_test "${TERMINA_GAME_ROOT}")
    add_test(NAME save_slots_regressions
      COMMAND termina_runtime_regression_test "${TERMINA_GAME_ROOT}" --save-slots)
    add_test(NAME character_selection_regressions
      COMMAND termina_runtime_regression_test "${TERMINA_GAME_ROOT}" --character-selection)

    add_executable(termina_battle_rules_test
      tests/battle_rules_test.cpp
      src/debug.cpp
      src/startup_log.cpp src/game.cpp src/battle.cpp src/battle_text.cpp src/menu.cpp src/map.cpp src/save.cpp)
    target_include_directories(termina_battle_rules_test PRIVATE include)
    target_link_libraries(termina_battle_rules_test PRIVATE nlohmann_json::nlohmann_json)
    add_test(NAME battle_rules_regressions
      COMMAND termina_battle_rules_test "${TERMINA_GAME_ROOT}")

    add_executable(termina_scene_fidelity_test tests/scene_fidelity_test.cpp
      src/debug.cpp
      src/startup_log.cpp src/game.cpp src/battle.cpp src/battle_text.cpp src/menu.cpp src/map.cpp src/save.cpp)
    target_include_directories(termina_scene_fidelity_test PRIVATE include)
    target_link_libraries(termina_scene_fidelity_test PRIVATE nlohmann_json::nlohmann_json)
    add_test(NAME scene_fidelity_regressions COMMAND termina_scene_fidelity_test "${TERMINA_GAME_ROOT}")
    add_test(NAME new_game_plus_regressions COMMAND termina_scene_fidelity_test "${TERMINA_GAME_ROOT}" --meta)
    add_test(NAME museum_loop_regressions COMMAND termina_scene_fidelity_test "${TERMINA_GAME_ROOT}" --museum-loop)
    add_test(NAME church_effigy_regressions COMMAND termina_scene_fidelity_test "${TERMINA_GAME_ROOT}" --church-effigies)
    add_test(NAME release_ending_routes COMMAND termina_scene_fidelity_test "${TERMINA_GAME_ROOT}" --release-endings)
    add_test(NAME soul_acquisition_sequence COMMAND termina_scene_fidelity_test "${TERMINA_GAME_ROOT}" --soul-effect)
    add_test(NAME hexen_purchase_regression COMMAND termina_scene_fidelity_test "${TERMINA_GAME_ROOT}" --hexen)
    add_test(NAME footstep_trigger_regression COMMAND termina_scene_fidelity_test "${TERMINA_GAME_ROOT}" --footsteps)
    add_test(NAME sewer_puzzle_regression COMMAND termina_scene_fidelity_test "${TERMINA_GAME_ROOT}" --sewer-puzzle)

    add_executable(termina_battle_renderer_viewport_test
      tests/battle_renderer_viewport_test.cpp
      src/debug.cpp src/debug_renderer.cpp src/overdraw.cpp
      src/startup_log.cpp
      src/game.cpp
      src/battle.cpp src/battle_text.cpp
      src/menu.cpp
      src/menu_renderer.cpp
      src/window_cursor.cpp
      src/window_cursor_renderer.cpp
      src/battle_asset_renderer.cpp
      src/map.cpp
      src/save.cpp
      src/renderer.cpp)
    target_include_directories(termina_battle_renderer_viewport_test PRIVATE include)
    if(TERMINA_LIBCPP_INCLUDE_DIR AND EXISTS "${TERMINA_LIBCPP_INCLUDE_DIR}/algorithm")
      target_include_directories(termina_battle_renderer_viewport_test PRIVATE "${TERMINA_LIBCPP_INCLUDE_DIR}")
    endif()
    target_compile_definitions(termina_battle_renderer_viewport_test PRIVATE
      TERMINA_VITA=0
      TERMINA_LOGICAL_WIDTH=${TERMINA_LOGICAL_WIDTH}
      TERMINA_LOGICAL_HEIGHT=${TERMINA_LOGICAL_HEIGHT}
      TERMINA_WINDOW_WIDTH=${TERMINA_WINDOW_WIDTH}
      TERMINA_WINDOW_HEIGHT=${TERMINA_WINDOW_HEIGHT}
      TERMINA_HAS_SDL_IMAGE=${TERMINA_HAS_SDL_IMAGE}
      TERMINA_HAS_FREETYPE=${TERMINA_HAS_FREETYPE})
    target_link_libraries(termina_battle_renderer_viewport_test PRIVATE
      nlohmann_json::nlohmann_json ${TERMINA_SDL2_TARGET})
    if(WIN32)
      target_compile_definitions(termina_battle_renderer_viewport_test PRIVATE SDL_MAIN_HANDLED)
    endif()
    if(TERMINA_HAS_SDL_IMAGE)
      target_link_libraries(termina_battle_renderer_viewport_test PRIVATE
        ${TERMINA_SDL_IMAGE_TARGET})
    endif()
    if(TERMINA_HAS_FREETYPE)
      target_link_libraries(termina_battle_renderer_viewport_test PRIVATE
        Freetype::Freetype)
    endif()
    add_test(NAME battle_renderer_letterbox
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}")
    set_tests_properties(battle_renderer_letterbox PROPERTIES
      ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    add_test(NAME scene_layout_preview
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --scene-layout "${CMAKE_BINARY_DIR}/scene-layout.bmp")
    set_tests_properties(scene_layout_preview PROPERTIES
      ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    add_test(NAME renderer_texture_cache
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --texture-cache-regressions)
    add_test(NAME museum_loop_rendering
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --museum-loop-render)
    add_test(NAME soul_acquisition_rendering
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --soul-gain-render "${CMAKE_BINARY_DIR}/soul-gain-preview.bmp")
    add_test(NAME map_picture_sequences
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --map-picture-sequences unused)
    set_tests_properties(map_picture_sequences PROPERTIES ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    add_test(NAME debug_renderer_preview
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --debug-preview "${CMAKE_BINARY_DIR}/debug-menu.bmp")
    add_test(NAME save_renderer_preview
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --save-preview "${CMAKE_BINARY_DIR}/save-slots.bmp")
    add_test(NAME time_of_day_preview
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --time-preview "${CMAKE_BINARY_DIR}/time-afternoon.bmp")
    add_test(NAME lighting_source_culling
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --lighting-cull "${CMAKE_BINARY_DIR}/lighting-culled.bmp")
    add_test(NAME intro_warning_black_transitions
      COMMAND termina_battle_renderer_viewport_test "${TERMINA_GAME_ROOT}" --intro-warnings "${CMAKE_BINARY_DIR}/intro-warnings.bmp")
    set_tests_properties(renderer_texture_cache museum_loop_rendering soul_acquisition_rendering debug_renderer_preview save_renderer_preview time_of_day_preview lighting_source_culling intro_warning_black_transitions PROPERTIES
      ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
  endif()
endif()

# Keep assertion-based checks active in Release test executables too.
if(BUILD_TESTING)
  add_executable(termina_map_audit_plan_test tests/map_audit_plan_test.cpp src/map_audit_plan.cpp)
  target_include_directories(termina_map_audit_plan_test PRIVATE include)
  target_link_libraries(termina_map_audit_plan_test PRIVATE nlohmann_json::nlohmann_json)
  add_test(NAME map_transition_audit_plan COMMAND termina_map_audit_plan_test)
  foreach(_termina_test_target IN ITEMS termina_camera_bounds_test termina_dxt5_test
      termina_battle_viewport_test termina_input_test termina_runtime_regression_test
      termina_battle_rules_test termina_scene_fidelity_test termina_battle_renderer_viewport_test termina_window_cursor_test termina_map_audit_plan_test)
    if(TARGET ${_termina_test_target})
      if(MSVC)
        target_compile_options(${_termina_test_target} PRIVATE /UNDEBUG)
      else()
        target_compile_options(${_termina_test_target} PRIVATE -UNDEBUG)
      endif()
    endif()
  endforeach()
endif()

if(TARGET termina_battle_renderer_viewport_test)
  target_link_libraries(termina_battle_renderer_viewport_test PRIVATE termina_video)
endif()
if(BUILD_TESTING AND WIN32)
  add_executable(termina_video_playback_test tests/video_playback_test.cpp)
  target_link_libraries(termina_video_playback_test PRIVATE termina_video)
  if(TARGET SDL2::SDL2main)
    target_link_libraries(termina_video_playback_test PRIVATE SDL2::SDL2main)
  endif()
  add_test(NAME bunker6_video_playback COMMAND termina_video_playback_test
    "${CMAKE_SOURCE_DIR}/movie-cache/exposure1_3.mp4" "${CMAKE_BINARY_DIR}/bunker6-video-report.json")
  set_tests_properties(bunker6_video_playback PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()
install(TARGETS termina RUNTIME DESTINATION bin)
install(FILES LICENSE THIRD_PARTY_NOTICES.md DESTINATION share/licenses/funger2vita)
install(DIRECTORY LICENSES/ DESTINATION share/licenses/funger2vita/LICENSES)

# Local desktop development targets live in an untracked file; releases omit it.
if(NOT TERMINA_VITA AND EXISTS "${CMAKE_SOURCE_DIR}/cmake/desktop-dev-targets.cmake")
  include("${CMAKE_SOURCE_DIR}/cmake/desktop-dev-targets.cmake")
endif()

# Device checks reuse the desktop assertions in isolated Game instances.
foreach(check_target termina termina_runtime_regression_test termina_battle_rules_test termina_scene_fidelity_test termina_battle_renderer_viewport_test)
  if(TARGET ${check_target} AND TARGET termina_skill_checks)
    target_link_libraries(${check_target} PRIVATE termina_skill_checks)
  endif()
endforeach()

# Meta Controls writes on switch changes, not just explicit save operations.
# Keep regression progress and options separate from the player's profile.
get_property(termina_registered_tests DIRECTORY PROPERTY TESTS)
foreach(termina_test IN LISTS termina_registered_tests)
  if(WIN32)
    set_property(TEST ${termina_test} APPEND PROPERTY ENVIRONMENT
      "LOCALAPPDATA=${CMAKE_BINARY_DIR}/test-user-data/${termina_test}")
  else()
    set_property(TEST ${termina_test} APPEND PROPERTY ENVIRONMENT
      "XDG_DATA_HOME=${CMAKE_BINARY_DIR}/test-user-data/${termina_test}")
  endif()
endforeach()
