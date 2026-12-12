# SPDX-License-Identifier: Apache-2.0
# Both inspect and compile report the same minimum Wirelink version.
function(_wirelink_wlc_check_requirements metadata)
  foreach(field IN ITEMS wirelink_major wirelink_min_minor)
    string(JSON type TYPE "${metadata}" ${field})
    string(JSON ${field} GET "${metadata}" ${field})
    if(NOT type STREQUAL "NUMBER" OR NOT "${${field}}" MATCHES "^[0-9]+$")
      message(FATAL_ERROR "WLC must report a non-negative integer ${field}")
    endif()
  endforeach()
  if(NOT wirelink_major EQUAL _WIRELINK_VERSION_MAJOR OR
      wirelink_min_minor GREATER _WIRELINK_VERSION_MINOR)
    message(FATAL_ERROR
      "Generated code requires Wirelink ${wirelink_major}.x (minimum ${wirelink_major}.${wirelink_min_minor}.0), "
      "found ${_WIRELINK_VERSION_MAJOR}.${_WIRELINK_VERSION_MINOR}")
  endif()
endfunction()

function(wirelink_wlc_verify_manifest path)
  file(READ "${path}" manifest)
  _wirelink_wlc_check_requirements("${manifest}")
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
  if(NOT DEFINED WIRELINK_WLC_MANIFEST OR NOT DEFINED _WIRELINK_VERSION_MAJOR OR
      NOT DEFINED _WIRELINK_VERSION_MINOR)
    message(FATAL_ERROR "Wirelink WLC manifest verifier arguments are incomplete")
  endif()
  wirelink_wlc_verify_manifest("${WIRELINK_WLC_MANIFEST}")
endif()
