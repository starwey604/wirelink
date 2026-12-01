# SPDX-License-Identifier: Apache-2.0
# Checked-in deterministic WLC output keeps the default C build tool-independent.
add_library(wirelink_example_codec STATIC endpoint/generated/demo.c)
target_include_directories(wirelink_example_codec PUBLIC endpoint/generated)
target_link_libraries(wirelink_example_codec PUBLIC wirelink_endpoint)
wl_warnings(wirelink_example_codec PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_executable(wirelink_bare_metal_loopback bare_metal_loopback.c)
target_link_libraries(wirelink_bare_metal_loopback PRIVATE wirelink_example_codec wirelink_packet_loopback)
wl_warnings(wirelink_bare_metal_loopback PRIVATE -Wall -Wextra -Wpedantic -Werror)
if(_wl_build_tests)
  add_test(NAME wirelink_bare_metal_loopback COMMAND wirelink_bare_metal_loopback)
endif()

if(_wl_wlc AND _wl_build_udp)
  add_library(wirelink_tutorial_host STATIC common/tutorial_host.c)
  target_include_directories(wirelink_tutorial_host PUBLIC common)
  target_link_libraries(wirelink_tutorial_host PUBLIC Wirelink::udp Wirelink::platform)
  wl_warnings(wirelink_tutorial_host PRIVATE -Wall -Wextra -Wpedantic -Werror)
  add_subdirectory(00_telemetry)
  add_subdirectory(01_rpc)
  add_subdirectory(02_device_info)
  add_subdirectory(05_zephyr_udp)
endif()

if(_wl_wlc)
  add_subdirectory(03_device_service)
  add_subdirectory(04_composed_services)
endif()

if(_wl_build_tests AND Python3_Interpreter_FOUND)
  add_test(NAME wirelink_tutorial_doc_sources COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/tutorials/doc_sources.py")
endif()
