/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/wirelink.h"
#include <string.h>
static wl_endpoint_t endpoint;
static wl_packet_port_t port;
static uint8_t rx[2][64], tx[WL_ENDPOINT_TX_COUNT][32];
static wl_packet_submit_t submit(void *user, const uint8_t *data, size_t length,
                                 wl_packet_token_t token) {
  (void)user; (void)data; (void)length; (void)token; return WL_PACKET_BUSY;
}
static wl_err_t route(wl_endpoint_t *core, const wl_wire_frame_t *frame) {
  (void)core; (void)frame; return WL_ERR_NOT_SUPPORTED;
}
int main(void) {
  static wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  static wl_endpoint_metadata_t metadata;
  wl_packet_config_t config = {
      .rx_meta = rx_meta, .instance = 17, .rx_storage = &rx[0][0],
      .rx_storage_size = sizeof(rx), .rx_unit_size = sizeof(rx[0]), .submit = submit};
  if (wl_packet_init(&port, &config) != WL_OK) return 1;
  wl_endpoint_config_t endpoint_config = {.port = &port,
      .storage = wl_endpoint_storage_uniform(&tx[0][0], sizeof(tx[0]), &metadata),
      .route = route};
  if (wl_endpoint_init(&endpoint, &endpoint_config) != WL_OK) return 2;
  if (wl_endpoint_close(&endpoint) != WL_OK || wl_endpoint_step(&endpoint, 0, 16) != WL_OK)
    return 3;
  if (!wl_endpoint_quiescent(&endpoint)) return 4;
  return strcmp(wl_err_str(WL_OK), "Success (WL_OK)") != 0;
}
