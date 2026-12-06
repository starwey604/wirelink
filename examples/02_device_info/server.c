/* SPDX-License-Identifier: Apache-2.0 */
#include "device_info.h"
#include "tutorial_host.h"
#include <wirelink/udp.h>
/* [docs:device_info_server] */
int32_t arm_board_on_get_info(arm_board_node_t *self,
                              const info_request_t *request,
                              info_response_t *response) {
  (void)request;
  unsigned *queries = self->node.user;
  /* Generated bounds-checked setters for string<N> fields. */
  if (!info_response_set_name(response, "arm-mk1") ||
      !info_response_set_firmware(response, "0.2.0")) return 1;
  response->query_count = ++*queries;
  return 0;
}
/* [/docs:device_info_server] */

int main(int argc, char **argv) {
  static arm_board_node_t arm_board;
  wl_udp_config_t config = {
    .bind_address = "127.0.0.1", .bind_port = 50006,
    .peer_address = "127.0.0.1", .peer_port = 50005
  };
  if (!example_udp_args(argc, argv, &config)) return 1;
  wl_udp_t *udp = NULL;
  if (wl_udp_open(&udp, &config, NULL) != WL_OK) return 1;
  if (arm_board_bind(&arm_board, wl_udp_transport(udp)) != WL_OK) {
    wl_udp_close(udp);
    return 1;
  }
  example_install_signals();
  unsigned queries = 0;
  arm_board.node.user = &queries;
  puts("Device info server ready");
  fflush(stdout);
  int status = 0;
  const wl_clock_t clock = example_clock();
  while (example_running()) {
    if (wl_node_poll(&arm_board.node, clock, 100U) != WL_OK) {
      status = 1;
      break;
    }
  }
  if (wl_node_close(&arm_board.node, example_now_ms()) != WL_OK) status = 1;
  wl_udp_close(udp);
  return status;
}
