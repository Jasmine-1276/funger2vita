# Uses the VitaSDK at the user's own location: the VITASDK environment
# variable, or -DVITASDK=<path> on the CMake command line.
if(NOT VITASDK)
  set(VITASDK "$ENV{VITASDK}")
endif()
if(NOT VITASDK)
  message(FATAL_ERROR
    "VitaSDK not found. Set the VITASDK environment variable to your VitaSDK "
    "installation (or pass -DVITASDK=<path>).")
endif()

set(_termina_vita_toolchain "${VITASDK}/share/vita.toolchain.cmake")
if(NOT EXISTS "${_termina_vita_toolchain}")
  message(FATAL_ERROR "Could not find the official VitaSDK toolchain at ${_termina_vita_toolchain}.")
endif()

set(VITASDK "${VITASDK}" CACHE PATH "VitaSDK installation directory")
# The official toolchain and helper scripts read the environment variable.
set(ENV{VITASDK} "${VITASDK}")
include("${_termina_vita_toolchain}")
