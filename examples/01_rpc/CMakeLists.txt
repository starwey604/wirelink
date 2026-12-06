# SPDX-License-Identifier: Apache-2.0
add_executable(arm_server server.c)
add_executable(arm_client client.c client_async.c)
wirelink_target_schema(arm_server arm_control.wl NODE arm TRANSPORT udp)
wirelink_target_schema(arm_client arm_control.wl NODE controller TRANSPORT udp)
foreach(role server client)
  target_link_libraries(arm_${role} PRIVATE wirelink_tutorial_host)
  wl_warnings(arm_${role} PRIVATE -Wall -Wextra -Wpedantic -Werror)
endforeach()
