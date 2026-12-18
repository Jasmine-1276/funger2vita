if(NOT ROOT)
  message(FATAL_ERROR "ROOT is required")
endif()
# Build with the caller's own VitaSDK installation.
if(NOT VITASDK)
  set(VITASDK "$ENV{VITASDK}")
endif()
if(NOT VITASDK)
  message(FATAL_ERROR "Set VITASDK to your VitaSDK installation (or pass -DVITASDK=<path>).")
endif()
function(checked)
  execute_process(COMMAND ${ARGV} WORKING_DIRECTORY "${ROOT}" RESULT_VARIABLE result)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "Release source check failed: ${ARGV}")
  endif()
endfunction()
execute_process(COMMAND git rev-parse HEAD WORKING_DIRECTORY "${ROOT}" OUTPUT_VARIABLE revision OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
set(scratch "${ROOT}/build-release-source/${revision}")
set(source "${scratch}/source")
file(MAKE_DIRECTORY "${source}")
checked(git archive --format=tar -o "${scratch}/source.tar" HEAD)
execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xf "${scratch}/source.tar" WORKING_DIRECTORY "${source}" COMMAND_ERROR_IS_FATAL ANY)
foreach(unshipped "tests" "termina data" "src/skill_checks_scene.cpp" "src/skill_checks_battle.cpp"
    "vcpkg.json" "CMakeUserPresets.json" "cmake/desktop-dev.cmake" "cmake/toolchains/windows-vcpkg.cmake"
    "tools/build-windows.cmd" "tools/run-windows.cmd" "tools/windows-game-root.cmd")
  if(EXISTS "${source}/${unshipped}")
    message(FATAL_ERROR "Unexpected development/desktop/game files in source release: ${unshipped}")
  endif()
endforeach()
# The release must refuse to configure a desktop build.
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${source}" -B "${scratch}/desktop-refused"
  RESULT_VARIABLE desktop_result OUTPUT_QUIET ERROR_VARIABLE desktop_error)
if(desktop_result EQUAL 0 OR NOT desktop_error MATCHES "builds only for PlayStation Vita")
  message(FATAL_ERROR "Source release unexpectedly configured a desktop build.")
endif()
checked("${CMAKE_COMMAND}" -E env VITASDK=${VITASDK} "${CMAKE_COMMAND}" -S "${source}" -B "${scratch}/vita"
  -DCMAKE_TOOLCHAIN_FILE=${source}/cmake/toolchains/vita.cmake -DCMAKE_BUILD_TYPE=Release
  -DTERMINA_VITA=ON -DTERMINA_BUILD_TOOLS=OFF -DTERMINA_ENABLE_DEBUG_TOOLS=OFF
  -DTERMINA_VITA_TITLEID=TRMN00001 -DTERMINA_VITA_APP_NAME=funger2vita -DTERMINA_VITA_PACKAGE_NAME=funger2vita)
checked("${CMAKE_COMMAND}" -E env VITASDK=${VITASDK} "${CMAKE_COMMAND}" --build "${scratch}/vita" --parallel 4)
message(STATUS "Clean tracked-source Vita release build passed and desktop configure was refused: ${revision}")
