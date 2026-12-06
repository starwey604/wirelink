# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.28.0)

set(WIRELINK_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../..")
list(APPEND ZEPHYR_EXTRA_MODULES ${WIRELINK_ROOT})

# [docs:zephyr_hello_cmake]
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(wirelink_hello_device)

wirelink_target_schema(app device.wl NODE arm)
target_sources(app PRIVATE src/main.c)
# [/docs:zephyr_hello_cmake]
