/* SPDX-License-Identifier: Apache-2.0 */
#include "arm_control.h"
#include "tutorial_host.h"
#include <wirelink/udp.h>

/* [docs:calculator_server] */
int32_t arm_on_move_joint(arm_node_t *self,
                          const move_joint_request_t *request,
                          move_joint_response_t *response) {
  (void)self;
  if (request->joint_id >= 6U ||
      request->target_cdeg < -18000 || request->target_cdeg > 18000)
    return 1;
  response->applied_cdeg = request->target_cdeg;
  return 0;
}
/* [/docs:calculator_server] */

/* [docs:calculator_udp_server] */
int main(int argc, char **argv) {
  static arm_node_t arm;

  /* 1. Open host UDP transport and bind the generated node. */
  wl_udp_config_t config = {
    .bind_address = "127.0.0.1", .bind_port = 50004,
    .peer_address = "127.0.0.1", .peer_port = 50003
  };
  if (!example_udp_args(argc, argv, &config)) return 1;
  wl_udp_t *udp = NULL;
  if (wl_udp_open(&udp, &config, NULL) != WL_OK) return 1;
  if (arm_bind(&arm, wl_udp_transport(udp)) != WL_OK) {
    wl_udp_close(udp);
    return 1;
  }

  /* 2. Poll the node to receive requests and invoke arm_on_move_joint. */
  example_install_signals();
  puts("Arm server ready");
  fflush(stdout);
  int status = 0;
  const wl_clock_t clock = example_clock();
  while (example_running()) {
    if (wl_node_poll(&arm.node, clock, 100U) != WL_OK) {
      status = 1;
      break;
    }
  }

  /* 3. Drain and close the node before closing the transport. */
  if (wl_node_close(&arm.node, example_now_ms()) != WL_OK)
    status = 1;
  wl_udp_close(udp);
  return status;
}
/* [/docs:calculator_udp_server] */
