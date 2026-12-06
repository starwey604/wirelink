# SPDX-License-Identifier: Apache-2.0
add_executable(device_info_client client.c)
add_executable(device_info_server server.c)
wirelink_target_schema(device_info_client device_info.wl NODE inspector TRANSPORT udp)
wirelink_target_schema(device_info_server device_info.wl NODE arm_board TRANSPORT udp)
foreach(role client server)
  target_link_libraries(device_info_${role} PRIVATE wirelink_tutorial_host)
  wl_warnings(device_info_${role} PRIVATE -Wall -Wextra -Wpedantic -Werror)
endforeach()
