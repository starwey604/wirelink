# SPDX-License-Identifier: Apache-2.0
foreach(role client server)
  add_executable(udp_peer_${role} ${role}.c)
  wirelink_target_schema(udp_peer_${role} udp_demo.wl NODE udp_${role} TRANSPORT udp)
  target_link_libraries(udp_peer_${role} PRIVATE wirelink_tutorial_host)
  wl_warnings(udp_peer_${role} PRIVATE -Wall -Wextra -Wpedantic -Werror)
endforeach()
if(_wl_build_tests AND Python3_Interpreter_FOUND)
  add_test(NAME wirelink_udp_peer COMMAND ${Python3_EXECUTABLE}
    "${PROJECT_SOURCE_DIR}/tests/tutorials/udp_peer.py"
    --client $<TARGET_FILE:udp_peer_client> --server $<TARGET_FILE:udp_peer_server>)
  set_tests_properties(wirelink_udp_peer PROPERTIES TIMEOUT 20)
endif()
