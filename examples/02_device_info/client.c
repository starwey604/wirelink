/* SPDX-License-Identifier: Apache-2.0 */
#include "device_info.h"
#include "tutorial_host.h"
#include <wirelink/udp.h>
#include <inttypes.h>

static unsigned completed;
static wl_rpc_result_t result;
static info_response_t saved;

/* [docs:device_info_done] */
static void done(inspector_node_t *self, wl_rpc_result_t outcome,
                 const info_response_t *response) {
  (void)self;
  result = outcome;
  /* Copy by value: string<N> buffers are inline inside the struct. */
  if (response != NULL) saved = *response;
  ++completed;
}
/* [/docs:device_info_done] */

/* [docs:device_info_client] */
static wl_err_t read_device_info(inspector_node_t *inspector) {
  const wl_clock_t clock = example_clock();
  /* 1. Enqueue GetInfo RPC (empty request struct). */
  wl_err_t error =
      inspector_call_get_info(inspector, &(info_request_t){0}, done);
  /* 2. Drive the node until done() runs. */
  while (error == WL_OK && example_running() && !completed)
    error = wl_node_poll(&inspector->node, clock, 100U);
  return completed || error != WL_OK ? error : WL_ERR_CANCELLED;
}
/* [/docs:device_info_client] */

int main(int argc, char **argv) {
  static inspector_node_t inspector;
  wl_udp_config_t config = {
    .bind_address = "127.0.0.1", .bind_port = 50005,
    .peer_address = "127.0.0.1", .peer_port = 50006
  };
  if (!example_udp_args(argc, argv, &config)) return 1;
  wl_udp_t *udp = NULL;
  if (wl_udp_open(&udp, &config, NULL) != WL_OK) return 1;
  if (inspector_bind(&inspector, wl_udp_transport(udp)) != WL_OK) {
    wl_udp_close(udp);
    return 1;
  }
  example_install_signals();
  const wl_err_t read = read_device_info(&inspector);
  const wl_err_t closed = wl_node_close(&inspector.node, example_now_ms());
  wl_udp_close(udp);
  if (read != WL_OK || closed != WL_OK || result.outcome != WL_RPC_SUCCESS) return 1;
  printf("name=%s firmware=%s query_count=%" PRIu32 "\n",
         saved.name.data, saved.firmware.data, saved.query_count);
  return 0;
}
