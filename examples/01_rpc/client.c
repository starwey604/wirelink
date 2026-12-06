/* SPDX-License-Identifier: Apache-2.0 */
#include "service.h"
#include "tutorial_host.h"
#include <wirelink/udp.h>
#include <inttypes.h>

static unsigned completed;
static wl_rpc_result_t result;
static int32_t applied;

/* [docs:calculator_rejected_callback] */
static void on_move_done(controller_node_t *self, wl_rpc_result_t outcome,
                         const move_joint_response_t *response) {
  (void)self;
  result = outcome;
  switch (outcome.outcome) {
  case WL_RPC_SUCCESS:
    if (response != NULL) applied = response->applied_cdeg;
    break;
  case WL_RPC_REJECTED:
    /* Business rejection status is in outcome.status; response is NULL. */
    break;
  default:
    break;
  }
  ++completed;
}
/* [/docs:calculator_rejected_callback] */

/* [docs:calculator_sync_rpc] */
static wl_err_t move_joint_once(controller_node_t *controller, wl_clock_t clock,
                                move_joint_request_t request,
                                controller_move_joint_cb_t done) {
  completed = 0;
  /* 1. Non-blocking submit: encodes request into a call slot. */
  wl_err_t error = controller_call_move_joint(controller, &request, done);
  /* 2. Drive the node until on_move_done sets completed. */
  while (error == WL_OK && example_running() && !completed)
    error = wl_node_poll(&controller->node, clock, 100U);
  return completed || error != WL_OK ? error : WL_ERR_CANCELLED;
}
/* [/docs:calculator_sync_rpc] */

static int run(controller_node_t *controller) {
  const wl_clock_t clock = example_clock();
  if (move_joint_once(controller, clock,
                      (move_joint_request_t){.joint_id = 0, .target_cdeg = 4500},
                      on_move_done) != WL_OK ||
      result.outcome != WL_RPC_SUCCESS || applied != 4500)
    return 1;
  printf("joint 0 -> %.2f deg\n", (double)applied / 100.0);

  if (arm_async_example(controller) != WL_OK) return 1;
  for (int count = arm_async_count();
       example_running() && count >= 0 && count < 4;
       count = arm_async_count()) {
    if (wl_node_poll(&controller->node, clock, 100U) != WL_OK) return 1;
  }
  if (arm_async_count() != 4) return 1;
  puts("4 joints moved to 45.00 deg");

  if (move_joint_once(controller, clock,
                      (move_joint_request_t){.joint_id = 0, .target_cdeg = 25000},
                      on_move_done) != WL_OK ||
      result.outcome != WL_RPC_REJECTED || result.status != 1)
    return 1;
  printf("out-of-range rejected: status=%" PRId32 "\n", result.status);
  return 0;
}

int main(int argc, char **argv) {
  static controller_node_t controller;
  wl_udp_config_t config = {
    .bind_address = "127.0.0.1", .bind_port = 50003,
    .peer_address = "127.0.0.1", .peer_port = 50004
  };
  if (!example_udp_args(argc, argv, &config)) return 1;
  wl_udp_t *udp = NULL;
  if (wl_udp_open(&udp, &config, NULL) != WL_OK) return 1;
  if (controller_bind(&controller, wl_udp_transport(udp)) != WL_OK) {
    wl_udp_close(udp);
    return 1;
  }
  example_install_signals();
  int status = run(&controller);
  if (wl_node_close(&controller.node, example_now_ms()) != WL_OK) status = 1;
  wl_udp_close(udp);
  return status;
}
