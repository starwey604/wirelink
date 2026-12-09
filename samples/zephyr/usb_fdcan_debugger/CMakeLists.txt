# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.28.0)
list(APPEND ZEPHYR_EXTRA_MODULES "${CMAKE_CURRENT_LIST_DIR}/../../..")
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(usb_fdcan_debugger)

if(CONFIG_ZTEST)
  wirelink_target_schema(app fdcan_debugger.wl ALL_NODES)
  target_sources(app PRIVATE src/test_bridge.c)
else()
  wirelink_target_schema(app fdcan_debugger.wl NODE device)
  target_sources(app PRIVATE src/main.c)
endif()
# Keep the generated CanFrame tag distinct from Zephyr's struct can_frame.
target_compile_definitions(app_wirelink_protocol PRIVATE can_frame=debugger_can_frame)
target_sources(app PRIVATE src/bridge.c)
target_compile_options(app PRIVATE -Wall -Wextra -Werror)
# Zephyr sets its own C standard on the interface; compile the sample as C11.
set_source_files_properties(src/bridge.c src/main.c src/test_bridge.c
  PROPERTIES COMPILE_OPTIONS -std=c11)
