/* SPDX-License-Identifier: Apache-2.0 */
#include "probe.h"
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) abort(); } while (0)

typedef struct {
  wl_transport_t base;
  probe_node_t node;
  unsigned events, writes;
} probe_driver_t;

static wl_err_t attach(wl_transport_t *base, const wl_transport_attach_t *info) {
  probe_driver_t *driver = (probe_driver_t *)base;
  CHECK(info->stream == &driver->node.stream && info->framing == WL_NODE_LENGTH16_CRC16);
  CHECK(info->rx_route_count == 3U);
  CHECK(info->rx_routes[0].route_id == 40 && info->rx_routes[0].kind_mask == (1U << WL_WIRE_RPC_REQ));
  CHECK(info->rx_routes[1].route_id == 41 && info->rx_routes[1].kind_mask ==
        ((1U << WL_WIRE_RPC_RESP) | (1U << WL_WIRE_RPC_ERR)));
  CHECK(info->rx_routes[2].route_id == 42 && info->rx_routes[2].kind_mask == (1U << WL_WIRE_MSG));
  return WL_OK;
}

static wl_packet_submit_t submit(wl_transport_t *base, const uint8_t *data, size_t length,
                                 wl_packet_token_t token) {
  probe_driver_t *driver = (probe_driver_t *)base;
  (void)token;
  const uint8_t order[] = {WL_WIRE_RPC_REQ, WL_WIRE_RPC_RESP, WL_WIRE_MSG, WL_WIRE_MSG};
  CHECK(driver->writes < sizeof(order) && length >= 8 && data[3] == order[driver->writes++]);
  size_t consumed;
  CHECK(wl_node_rx_feed(&driver->node.node, data, length, &consumed) == WL_OK && consumed == length);
  return WL_PACKET_SENT;
}

static int32_t execute(void *user, const request_t *request, response_t *reply) {
  (void)user;
  reply->output = request->input + 1;
  return 0;
}

static void done(void *user, wl_rpc_result_t result, const response_t *reply) {
  CHECK(result.outcome == WL_RPC_SUCCESS && reply != NULL && reply->output == 42);
  ++*(unsigned *)user;
}

static void event(void *user, const event_t *message) {
  probe_driver_t *driver = user;
  CHECK(message->data.length == 1 && message->data.data[0] == ++driver->events + 1U);
}

void test_generated_transport(void) {
  static const wl_transport_ops_t ops = {.attach = attach, .submit = submit};
  probe_driver_t driver = {.base = {&ops}};
  probe_handlers_t handlers = {.on_execute = execute, .on_event = event};
  CHECK(probe_bind(&driver.node, &driver.base, &handlers, &driver) == WL_OK);
  for (uint8_t i = 1; i <= 3; ++i) {
    event_t value = {.data = {.length = 1, .data = {i}}};
    CHECK(probe_send_event(&driver.node, &value) == WL_OK);
  }
  unsigned completed = 0;
  request_t request = {.input = 41};
  CHECK(probe_call_execute_ex(&driver.node, &request, 0, 100, done, &completed, NULL) == WL_OK);
  CHECK(wl_node_step(&driver.node.node, 1) == WL_OK);
  CHECK(driver.events == 2 && completed == 1 && driver.writes == 4);
  CHECK(wl_node_close(&driver.node.node, 1) == WL_OK);
}
