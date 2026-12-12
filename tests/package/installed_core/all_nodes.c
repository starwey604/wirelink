/* SPDX-License-Identifier: Apache-2.0 */
#include "roles.h"
#include <stdlib.h>
static client_node_t client;
static server_node_t server;
_Static_assert(CLIENT_RX_UNIT_SIZE == 64U && SERVER_RX_UNIT_SIZE == 64U, "RX_UNIT_ALIGN");
_Static_assert(sizeof(client.rx) / CLIENT_RX_UNIT_SIZE == 4U, "RX_SLOTS");
_Static_assert(sizeof(client.rx_meta) == 4U * sizeof(wl_packet_rx_meta_t), "RX metadata");
_Static_assert(sizeof(client.tx_meta) == WL_ENDPOINT_CALLS * sizeof(wl_endpoint_tx_t), "requests only");
_Static_assert(sizeof(server.tx_meta) == sizeof(wl_endpoint_tx_t), "one reply record");
_Static_assert(sizeof(server.replies) == sizeof(server.replies[0]), "one reply buffer");
static unsigned completed;
wl_err_t client_tx_write(client_node_t *self, const uint8_t *data, size_t length) {
  (void)self;
  return wl_node_rx_packet(&server.node, data, length);
}
wl_err_t server_tx_write(server_node_t *self, const uint8_t *data, size_t length) {
  (void)self;
  return wl_node_rx_packet(&client.node, data, length);
}
int32_t server_on_execute(server_node_t *self, const input_t *request, output_t *reply) {
  (void)self;
  reply->value = request->value + 1;
  return 0;
}
static void done(client_node_t *self, wl_rpc_result_t result, const output_t *reply) {
  (void)self;
  if (result.outcome != WL_RPC_SUCCESS || reply == NULL || reply->value != 42) abort();
  ++completed;
}
int main(void) {
  const input_t request = {.value = 41};
  if (client_bind_sync(&client, client_tx_write) || server_bind_sync(&server, server_tx_write) ||
      client_call_execute(&client, &request, done)) abort();
  if (server.node.core.storage.client || client.node.core.storage.replies) abort();
  for (unsigned i = 0; i < 10 && !completed; ++i)
    if (wl_node_step(&client.node, i) || wl_node_step(&server.node, i)) abort();
  if (completed != 1 || wl_node_close(&client.node, 0U) || wl_node_close(&server.node, 0U) ||
      wl_node_step(&client.node, 10) || wl_node_step(&server.node, 10) ||
      !wl_node_quiescent(&client.node) || !wl_node_quiescent(&server.node)) abort();
}
