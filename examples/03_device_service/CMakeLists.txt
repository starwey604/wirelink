# SPDX-License-Identifier: Apache-2.0
add_executable(wirelink_device_service_demo client.c device_service.c calculator_service.c self_test.c)
target_include_directories(wirelink_device_service_demo PRIVATE ../common)
wirelink_target_schema(wirelink_device_service_demo device.wl ALL_NODES TRANSPORT loopback)
wl_warnings(wirelink_device_service_demo PRIVATE -Wall -Wextra -Wpedantic -Werror)
if(_wl_build_tests)
  add_test(NAME wirelink_device_service_demo COMMAND wirelink_device_service_demo)
endif()
if(_wl_build_tests AND Python3_Interpreter_FOUND)
  add_test(NAME wirelink_device_service_extension COMMAND ${Python3_EXECUTABLE}
    "${PROJECT_SOURCE_DIR}/tests/tutorials/device_service_extension.py"
    --source "${PROJECT_SOURCE_DIR}" --wlc "${_wl_wlc}"
    --cmake "${CMAKE_COMMAND}" --generator "${CMAKE_GENERATOR}" --c-compiler "${CMAKE_C_COMPILER}")
  set_tests_properties(wirelink_device_service_extension PROPERTIES TIMEOUT 150)
endif()
