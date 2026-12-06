/* SPDX-License-Identifier: Apache-2.0 */
#include "telemetry.h"
#include "tutorial_host.h"
#include <wirelink/udp.h>

static arm_node_t arm;

/* [docs:telemetry_tx_write] */
static wl_udp_t *open_arm(int argc, char **argv) {
  /* 1. Open host UDP transport (127.0.0.1:50001 -> :50002). */
  wl_udp_config_t config = {
    .bind_address = "127.0.0.1", .bind_port = 50001,
    .peer_address = "127.0.0.1", .peer_port = 50002
  };
  if (!example_udp_args(argc, argv, &config)) return NULL;
  wl_udp_t *udp = NULL;
  if (wl_udp_open(&udp, &config, NULL) != WL_OK) return NULL;

  /* 2. Bind generated arm node to the transport. */
  if (arm_bind(&arm, wl_udp_transport(udp)) != WL_OK) {
    wl_udp_close(udp);
    return NULL;
  }
  example_install_signals();
  return udp;
}
/* [/docs:telemetry_tx_write] */

static int32_t read_joint_angle_cdeg(void) {
  return 4500; /* 45.00 deg */
}

static uint32_t ms_until(uint32_t deadline_ms) {
  const int32_t remain = (int32_t)(deadline_ms - example_now_ms());
  return remain > 0 ? (uint32_t)remain : 0U;
}

/* [docs:telemetry_publish] */
static int run_arm_loop(void) {
  const wl_clock_t clock = example_clock();
  uint32_t sample = 0;
  uint32_t next_ms = example_now_ms();

  while (example_running()) {
    /* 1. Every 200 ms, read encoder and enqueue one JointState frame. */
    if (ms_until(next_ms) == 0U) {
      const int32_t angle_cdeg = read_joint_angle_cdeg();
      wl_err_t err =
          arm_send_joint_state_val(&arm, ++sample, angle_cdeg);
      if (err != WL_OK) return 1;
      next_ms = example_now_ms() + 200U;
    }

    /* 2. Sleep until next_ms (at most) and step Wirelink TX/RX. */
    const uint32_t wait_ms = ms_until(next_ms);
    if (wl_node_poll(&arm.node, clock, wait_ms) != WL_OK) return 1;
  }
  return 0;
}
/* [/docs:telemetry_publish] */

int main(int argc, char **argv) {
  wl_udp_t *udp = open_arm(argc, argv);
  if (udp == NULL) return 1;
  int status = run_arm_loop();
  if (wl_node_close(&arm.node, example_now_ms()) != WL_OK) status = 1;
  wl_udp_close(udp);
  return status;
}
