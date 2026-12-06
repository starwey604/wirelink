# SPDX-License-Identifier: Apache-2.0
add_executable(wirelink_composed_services main.c)
target_include_directories(wirelink_composed_services PRIVATE ../common)
wirelink_target_schema(wirelink_composed_services product.wl NODE product TRANSPORT loopback
  PROTOCOL_TARGET composed_protocol)
wl_warnings(wirelink_composed_services PRIVATE -Wall -Wextra -Wpedantic -Werror)
if(_wl_build_tests)
  add_test(NAME wirelink_composed_services COMMAND wirelink_composed_services)
endif()

if(_wl_build_tests)
  get_target_property(_compiler composed_protocol WIRELINK_WLC_EXECUTABLE)
  add_test(NAME wirelink_import_dependencies COMMAND "${CMAKE_COMMAND}"
    "-DWIRELINK_SOURCE_DIR=${PROJECT_SOURCE_DIR}" "-DMATCHING_WLC=${_compiler}"
    "-DTEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/import-dependencies"
    -P "${PROJECT_SOURCE_DIR}/tests/package/import_dependencies.cmake")
  set_tests_properties(wirelink_import_dependencies PROPERTIES TIMEOUT 90)
endif()
