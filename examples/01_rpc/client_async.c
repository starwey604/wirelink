/* SPDX-License-Identifier: Apache-2.0 */
#include "service.h"
#include <stdbool.h>
static int completed;
static bool failed;
static void done(controller_node_t *self, wl_rpc_result_t result,
                 const move_joint_response_t *response) {
  (void)self;
  if (result.outcome != WL_RPC_SUCCESS || response == NULL ||
      response->applied_cdeg != 4500)
    failed = true;
  ++completed;
}
/* [docs:calculator_async_rpc] */
wl_err_t arm_async_example(controller_node_t *controller) {
  /* Four accepted calls coexist; request values are copied during admission. */
  for (uint8_t joint = 0; joint < 4; ++joint) {
    const wl_err_t error = controller_call_move_joint(
        controller,
        &(move_joint_request_t){.joint_id = joint, .target_cdeg = 4500},
        done);
    if (error != WL_OK) return error;
  }
  return WL_OK;
}
/* [/docs:calculator_async_rpc] */
int arm_async_count(void) { return failed ? -1 : completed; }

static void done_ex(void *user, wl_rpc_result_t result,
                    const move_joint_response_t *response) {
  (void)user;
  (void)result;
  (void)response;
}

/* [docs:calculator_cancel_timeout] */
wl_err_t arm_cancel_example(controller_node_t *controller,
                            uint32_t now_ms) {
  wl_call_handle_t handle;
  move_joint_request_t request = {.joint_id = 0, .target_cdeg = 9000};
  /* 1. Submit with explicit 2000 ms timeout and capture handle. */
  wl_err_t error = controller_call_move_joint_ex(
      controller, &request, now_ms, 2000U, done_ex, NULL, &handle);
  if (error != WL_OK) return error;
  /* 2. Cancel locally; WL_RPC_CANCELLED runs on the next step. */
  return wl_node_cancel(&controller->node, handle);
}
/* [/docs:calculator_cancel_timeout] */
