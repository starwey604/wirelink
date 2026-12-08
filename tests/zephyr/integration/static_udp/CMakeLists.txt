# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(WIRELINK_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${WIRELINK_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(wirelink_static_udp)
wirelink_target_schema(app ../fixtures/session_echo.wl ALL_NODES FRAMING native)
target_sources(app PRIVATE src/main.c)
target_include_directories(app PRIVATE ${WIRELINK_ROOT}/adapters/zephyr/udp/src)
