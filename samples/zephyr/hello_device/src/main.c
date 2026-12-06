/* SPDX-License-Identifier: Apache-2.0 */
/* [docs:zephyr_hello_main] */
#include "device.h"
#include <wirelink/zephyr.h>

static arm_node_t arm;
WL_ZEPHYR_TRANSPORT_DT_DEFINE(link, DT_NODELABEL(wl_link));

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

int main(void) {
  if (arm_bind(&arm, wl_zephyr_transport_dt(link)) != WL_OK) return 1;
  return wl_zephyr_node_run(&arm.node, NULL, NULL) == WL_OK ? 0 : 1;
}
/* [/docs:zephyr_hello_main] */
