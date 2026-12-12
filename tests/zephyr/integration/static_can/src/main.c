/* SPDX-License-Identifier: Apache-2.0 */
#include "can_test.h"
#include <errno.h>
#include <string.h>
#include <wirelink/zephyr.h>
#include <zephyr/ztest.h>

WL_ZEPHYR_TRANSPORT_DT_DEFINE(link_dt, DT_NODELABEL(wl_link));

#define BUS DEVICE_DT_GET(DT_PHANDLE(DT_NODELABEL(wl_link), can))
CAN_MSGQ_DEFINE(trace, 16);

static classic_node_t classic;
static client_node_t client;
static server_node_t server, other;
static wl_zephyr_can_t client_link, server_link, other_link;
static sample_t sample;
static batch_t batch;
static unsigned samples, batches, replies, closed;
static wl_rpc_result_t rpc_result;
static uint8_t rpc_value;
static wl_session_close_reason_t reason;

void classic_on_sample(classic_node_t *self, const sample_t *msg) {
  zassert_equal_ptr(self, &classic);
  sample = *msg;
  ++samples;
}
void server_on_batch(server_node_t *self, const batch_t *msg) {
  zassert_equal_ptr(self, &server);
  batch = *msg;
  ++batches;
}
int32_t server_on_echo(server_node_t *self, const request_t *req, response_t *resp) {
  zassert_equal_ptr(self, &server);
  resp->value = req->value;
  return req->value ? 0 : -17;
}
void server_closed(server_node_t *self, uint32_t peer, wl_session_close_reason_t why) {
  zassert_equal_ptr(self, &server);
  zassert_not_equal(peer, 0);
  reason = why;
  ++closed;
}
static void reply(client_node_t *self, wl_rpc_result_t result, const response_t *resp) {
  zassert_equal_ptr(self, &client);
  rpc_result = result;
  rpc_value = resp ? resp->value : 0;
  ++replies;
}

static void finish(wl_node_t *node) {
  zassert_ok(wl_zephyr_node_close(node, 100));
  zassert_true(wl_node_quiescent(node));
}
static int monitor(bool extended) {
  k_msgq_purge(&trace);
  struct can_filter filter = {.flags = extended ? CAN_FILTER_IDE : 0U};
  int id = can_add_rx_filter_msgq(BUS, &trace, &filter);
  zassert_true(id >= 0);
  return id;
}
static struct can_frame next_frame(void) {
  struct can_frame frame;
  zassert_ok(k_msgq_get(&trace, &frame, K_MSEC(100)));
  return frame;
}
static void check_state(enum can_state expected) {
  enum can_state actual;
  zassert_ok(can_get_state(BUS, &actual, NULL));
  zassert_equal(actual, expected);
}

ZTEST(static_can, test_ids) {
  const uint8_t kinds[] = {WL_WIRE_SESSION, WL_WIRE_RPC_REQ, WL_WIRE_RPC_RESP,
                           WL_WIRE_RPC_ERR, WL_WIRE_MSG};
  for (unsigned mode = 0; mode < 2; ++mode) {
    bool ext = mode == WL_ZEPHYR_CAN_ID_EXT;
    for (uint32_t p = 0; p < ARRAY_SIZE(kinds); ++p) {
      wl_zephyr_can_id_t f = {ext ? 16383 : 255, kinds[p], 63, 0}, g;
      uint32_t id;
      zassert_ok(wl_zephyr_can_id_encode(mode, &f, &id));
      zassert_equal(id, ext ? (p << 26U) | 0x03ffffc0U : (p << 8U) | 255U);
      zassert_ok(wl_zephyr_can_id_decode(mode, id, &g));
      zassert_equal(g.kind, f.kind);
      zassert_equal(g.route_id, f.route_id);
      zassert_equal(g.dst_node, ext ? 63 : 0);
      zassert_equal(g.src_node, 0);
    }
    wl_zephyr_can_id_t invalid;
    zassert_not_equal(wl_zephyr_can_id_decode(mode, 0, &invalid), WL_OK);
    zassert_not_equal(wl_zephyr_can_id_decode(mode, (5U << (ext ? 26U : 8U)) |
                                              (ext ? 0x1000U : 1U), &invalid), WL_OK);
  }
}

ZTEST(static_can, test_classic_dt_exact_and_fallback) {
  zassert_ok(can_set_mode(BUS, CAN_MODE_LOOPBACK));
  for (int fallback = 0; fallback <= 1; ++fallback) {
    samples = 0;
    link_dt.config.force_fallback_filter = fallback;
    zassert_ok(classic_bind(&classic, wl_zephyr_transport_dt(link_dt)));
    zassert_true(link_dt.adapter.started_controller);
    zassert_equal(link_dt.adapter.filter_count, 1);
    zassert_equal(link_dt.adapter.exact_filters, !fallback);
    zassert_equal(link_dt.adapter.fallback_filter, fallback);
    int tap = monitor(false);
    const sample_t sent = {.sequence = 12.5f, .reading = -99.25f};
    zassert_ok(classic_send_sample(&classic, &sent));
    zassert_ok(wl_node_step(&classic.node, 0));
    struct can_frame frame = next_frame();
    zassert_equal(frame.id, 0x4ff);
    zassert_equal(frame.flags, 0);
    zassert_equal(frame.dlc, 8);
    zassert_ok(wl_node_step(&classic.node, 1));
    zassert_equal(samples, 1);
    zassert_equal(sample.sequence, sent.sequence);
    zassert_equal(sample.reading, sent.reading);
    frame.id--;
    zassert_ok(can_send(BUS, &frame, K_MSEC(50), NULL, NULL));
    (void)next_frame();
    zassert_false(wl_packet_rx_ready(&classic.node.port));

    /* Fill both slots without stepping; the third frame must be dropped. */
    frame.id++;
    for (int i = 0; i < 3; ++i) {
      zassert_ok(can_send(BUS, &frame, K_MSEC(50), NULL, NULL));
      (void)next_frame();
    }
    zassert_equal(atomic_get(&link_dt.adapter.rx_drops), 1);
    can_remove_rx_filter(BUS, tap);
    finish(&classic.node);
    zassert_equal(link_dt.adapter.filter_count, 0);
    check_state(CAN_STATE_STOPPED);
  }
  /* Even a non-shared attachment must leave a pre-started controller running. */
  zassert_ok(can_start(BUS));
  zassert_ok(classic_bind(&classic, wl_zephyr_transport_dt(link_dt)));
  zassert_false(link_dt.adapter.started_controller);
  finish(&classic.node);
  check_state(CAN_STATE_ERROR_ACTIVE);
  zassert_ok(can_stop(BUS));
}

static wl_zephyr_can_config_t fd_peer(uint8_t local, uint8_t peer) {
  return (wl_zephyr_can_config_t){.can = BUS, .id_mode = WL_ZEPHYR_CAN_ID_EXT,
      .local_id = local, .peer_id = peer, .fd = true, .brs = true, .shared_bus = true};
}
static struct can_frame step_frame(wl_node_t *node, uint32_t now, uint8_t priority,
                                   uint16_t route, size_t len) {
  bool from_client = node == &client.node;
  zassert_ok(wl_node_step(node, now));
  struct can_frame f = next_frame();
  zassert_equal(f.id, ((uint32_t)priority << 26U) | ((uint32_t)route << 12U) |
                (from_client ? 0x81U : 0x42U));
  zassert_equal(f.flags, CAN_FRAME_IDE | CAN_FRAME_FDF | CAN_FRAME_BRS);
  if (len <= 8) {
    zassert_equal(f.dlc, len);
  } else {
    zassert_equal(f.dlc, can_bytes_to_dlc(len + 1));
    zassert_equal(f.data[0], len);
    for (size_t i = len + 1; i < can_dlc_to_bytes(f.dlc); ++i) zassert_equal(f.data[i], 0);
  }
  return f;
}

static void handshake(uint32_t now) {
  step_frame(&client.node, now, 0, WL_WIRE_SESSION_OPEN, 8);
  step_frame(&server.node, now, 0, WL_WIRE_SESSION_ACK, 8);
  zassert_ok(wl_node_step(&client.node, now));
  zassert_equal(wl_node_session_state(&client.node), WL_SESSION_ACTIVE);
  zassert_equal(wl_node_session_state(&server.node), WL_SESSION_ACTIVE);
}

ZTEST(static_can, test_shared_fd_lease_rpc_and_batches) {
  wl_zephyr_can_config_t c = fd_peer(1, 2), s = fd_peer(2, 1), o = fd_peer(3, 1);
  o.force_fallback_filter = true;
  zassert_ok(can_set_mode(BUS, CAN_MODE_LOOPBACK | CAN_MODE_FD));
  zassert_ok(can_start(BUS));
  zassert_ok(server_bind(&server, wl_zephyr_can_transport(&server_link, &s)));
  zassert_ok(server_bind(&other, wl_zephyr_can_transport(&other_link, &o)));
  wl_transport_t *client_transport = wl_zephyr_can_transport(&client_link, &c);
  zassert_ok(client_bind(&client, client_transport));
  zassert_equal(server_link.exact_filters, 5);
  zassert_equal(client_link.exact_filters, 6);
  zassert_true(other_link.fallback_filter);
  int tap = monitor(true);
  handshake(0);
  step_frame(&client.node, 100, 0, WL_WIRE_SESSION_PING, 8);
  step_frame(&server.node, 100, 0, WL_WIRE_SESSION_ACK, 8);
  zassert_ok(wl_node_step(&client.node, 100));

  for (unsigned i = 0; i < 2; ++i) {
    request_t req = {.value = i ? 0U : 42U};
    zassert_ok(client_call_echo(&client, &req, reply));
    step_frame(&client.node, 101, 1, REQUEST_MESSAGE_ID, 10);
    step_frame(&server.node, 101, i ? 3 : 2, RESPONSE_MESSAGE_ID, i ? 12 : 10);
    zassert_ok(wl_node_step(&client.node, 101));
    zassert_equal(replies, i + 1);
    zassert_equal(rpc_result.outcome, i ? WL_RPC_REJECTED : WL_RPC_SUCCESS);
    zassert_equal(rpc_result.status, i ? -17 : 0);
    zassert_equal(rpc_value, req.value);
  }

  const size_t lengths[] = {9, 13, 27, 63};
  for (size_t i = 0; i < ARRAY_SIZE(lengths); ++i) {
    batch_t sent = {.sequence = 0x12345678U + i, .flags_count = (lengths[i] - 5U) / 2U};
    for (size_t j = 0; j < sent.flags_count; ++j) sent.flags[j] = (j + i) % 3U != 0;
    uint8_t expected[63];
    size_t n;
    zassert_ok(batch_encode(&sent, expected, sizeof(expected), &n));
    zassert_equal(n, lengths[i]);
    zassert_ok(client_send_batch(&client, &sent));
    struct can_frame f = step_frame(&client.node, 102, 4, BATCH_MESSAGE_ID, n);
    zassert_ok(wl_node_step(&client.node, 102)); /* Reclaim the drained TX slot. */
    zassert_mem_equal(f.data + 1, expected, n);
    zassert_ok(wl_node_step(&server.node, 102));
    zassert_equal(batches, i + 1);
    zassert_equal(batch.sequence, sent.sequence);
    zassert_equal(batch.flags_count, sent.flags_count);
    zassert_mem_equal(batch.flags, sent.flags, sent.flags_count * sizeof(sent.flags[0]));
  }

  zassert_ok(wl_node_session_close(&client.node));
  step_frame(&client.node, 103, 0, WL_WIRE_SESSION_CLOSE, 8);
  zassert_ok(wl_node_step(&server.node, 103));
  zassert_equal(closed, 1);
  zassert_equal(reason, WL_SESSION_CLOSE_PEER);
  finish(&client.node);
  zassert_ok(client_bind(&client, client_transport));
  handshake(104);
  can_fire_state_change_callbacks(BUS, CAN_STATE_BUS_OFF, (struct can_bus_err_cnt){0});
  zassert_ok(wl_node_step(&server.node, 105));
  zassert_equal(closed, 2);
  zassert_equal(reason, WL_SESSION_CLOSE_LINK_LOST);
  zassert_equal(wl_node_session_state(&server.node), WL_SESSION_IDLE);
  zassert_ok(wl_node_step(&client.node, 105));
  zassert_equal(wl_node_session_state(&client.node), WL_SESSION_IDLE);
  /* Never stepped: any frame admitted for the wrong peer would still be queued. */
  zassert_false(wl_packet_rx_ready(&other.node.port));
  can_remove_rx_filter(BUS, tap);
  finish(&server.node);
  finish(&other.node);
  finish(&client.node);
  check_state(CAN_STATE_ERROR_ACTIVE);
  zassert_ok(can_stop(BUS));
}

ZTEST(static_can, test_attach_limits) {
  wl_zephyr_can_config_t cfg = {.can = BUS};
  wl_rx_route_t routes[] = {{.route_id = 2, .kind_mask = 1}, {.route_id = 1, .kind_mask = 1}};
  wl_transport_attach_t info = {.port = &classic.node.port, .rx_wire_max = 12,
      .tx_wire_max = 12, .rx_routes = routes, .rx_route_count = 1};
  wl_transport_t *t = wl_zephyr_can_transport(&link_dt.adapter, &cfg);
  info.framing = WL_NODE_COBS_CRC16;
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  info.framing = WL_NODE_NATIVE;
  info.tx_wire_max++;
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  info.tx_wire_max--;
  info.rx_route_count = ARRAY_SIZE(routes);
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG); /* Descending IDs. */
  routes[1].route_id = routes[0].route_id;
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG); /* Duplicate IDs. */
  routes[1].route_id = 256;
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  cfg = fd_peer(1, 2);
  t = wl_zephyr_can_transport(&link_dt.adapter, &cfg);
  info.tx_wire_max = 68;
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  check_state(CAN_STATE_STOPPED);
}
ZTEST(static_can, test_fd_legacy_rx_lengths_and_addresses) {
  /* No route metadata: the single extended filter admits only this peer. */
  static wl_node_t node;
  static uint8_t rx[2][68];
  static wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_node_layout_t layout = {
      .rx_meta = rx_meta, .rx_storage = rx[0], .rx_storage_size = sizeof(rx),
      .rx_frame_max = 63, .rx_wire_max = 63, .tx_frame_max = 67, .tx_wire_max = 67};
  wl_zephyr_can_config_t cfg = fd_peer(2, 1);
  zassert_ok(can_set_mode(BUS, CAN_MODE_LOOPBACK | CAN_MODE_FD));
  zassert_ok(can_start(BUS));
  zassert_ok(wl_node_bind_transport(&node, &layout, wl_zephyr_can_transport(&server_link, &cfg)));
  zassert_true(server_link.fallback_filter);
  int tap = monitor(true);
  uint32_t id = (4U << 26U) | (7U << 12U) | 0x81U;
  struct can_frame invalid[] = {
    {.id = id, .dlc = 9, .data = {8}},    /* Long DLC cannot encode a short payload. */
    {.id = id, .dlc = 9, .data = {12}},   /* Prefix plus payload exceeds 12. */
    {.id = id, .dlc = 15, .data = {60}},  /* Native length exceeds this node's 63. */
    {.id = id ^ (1U << 6U)},              /* Wrong destination. */
    {.id = id ^ 1U},                       /* Wrong source. */
    {.id = (5U << 26U) | (7U << 12U) | 0x81U},
    {.id = (4U << 26U) | 0x81U}           /* Route zero. */
  };
  for (size_t i = 0; i < ARRAY_SIZE(invalid); ++i) {
    invalid[i].flags = CAN_FRAME_IDE | CAN_FRAME_FDF;
    zassert_ok(can_send(BUS, &invalid[i], K_MSEC(50), NULL, NULL));
    (void)next_frame();
    zassert_false(wl_packet_rx_ready(&node.port));
  }
  struct can_frame f = {.id = id, .flags = CAN_FRAME_IDE};
  /* Short Classic frames are legal on an FD attachment, including DLC zero. */
  for (uint8_t n = 0; n <= 8; ++n) {
    f.dlc = n;
    memset(f.data, n, n);
    zassert_ok(can_send(BUS, &f, K_MSEC(50), NULL, NULL));
    (void)next_frame();
    wl_packet_borrow_t packet;
    zassert_ok(wl_packet_rx_borrow(&node.port, &packet));
    const uint8_t header[] = {0x57, WL_WIRE_MSG, 7, 0};
    zassert_equal(packet.length, sizeof(header) + n);
    zassert_mem_equal(packet.data, header, sizeof(header));
    zassert_mem_equal(packet.data + sizeof(header), f.data, n);
    zassert_ok(wl_packet_rx_release(&node.port, &packet));
  }
  can_remove_rx_filter(BUS, tap);
  finish(&node);
  zassert_ok(can_stop(BUS));
}

static void discard_tx(const struct device *dev, int err, void *user) {
  (void)dev;
  (void)err;
  (void)user;
}

ZTEST(static_can, test_mailbox_retry_and_close_with_pending_tx) {
  zassert_ok(can_set_mode(BUS, CAN_MODE_LOOPBACK));
  link_dt.config.force_fallback_filter = false;
  zassert_ok(classic_bind(&classic, wl_zephyr_transport_dt(link_dt)));
  struct can_filter sent = {.id = 0x4ffU, .mask = CAN_STD_ID_MASK};
  int tap = can_add_rx_filter_msgq(BUS, &trace, &sent);
  zassert_true(tap >= 0);
  samples = 0;
  /* Hold the emulated TX worker so the rejection and stop race are deterministic. */
  struct can_frame unrelated = {.id = 17};
  k_sched_lock();
  int err = 0;
  for (unsigned i = 0; i < 64 && !err; ++i)
    err = can_send(BUS, &unrelated, K_NO_WAIT, discard_tx, NULL);
  zassert_equal(err, -EAGAIN);
  zassert_ok(classic_send_sample_val(&classic, 1.0f, 2.0f));
  zassert_ok(wl_node_step(&classic.node, 10));
  zassert_equal(wl_node_readiness(&classic.node, 10).next_deadline_ms, 1);
  k_sched_unlock();
  k_sleep(K_MSEC(1));
  zassert_ok(wl_node_step(&classic.node, 11));
  zassert_equal(next_frame().id, sent.id);
  can_remove_rx_filter(BUS, tap);
  zassert_ok(wl_node_step(&classic.node, 12));
  zassert_equal(samples, 1);

  k_sched_lock();
  zassert_ok(classic_send_sample_val(&classic, 3.0f, 4.0f));
  zassert_ok(wl_node_step(&classic.node, 13));
  zassert_equal(wl_node_close(&classic.node, 13), WL_ERR_WOULD_BLOCK);
  zassert_false(wl_node_quiescent(&classic.node));
  zassert_equal(link_dt.adapter.filter_count, 0);
  k_sched_unlock();
  finish(&classic.node);
  check_state(CAN_STATE_STOPPED);
  zassert_ok(classic_bind(&classic, wl_zephyr_transport_dt(link_dt)));
  finish(&classic.node);
}

ZTEST(static_can, test_filter_exhaustion_and_failed_attach_rollback) {
  struct can_filter f = {.id = 42, .mask = CAN_STD_ID_MASK};
  int held[16];
  zassert_equal(can_get_max_filters(BUS, false), ARRAY_SIZE(held));
  for (size_t i = 0; i < ARRAY_SIZE(held); ++i) {
    held[i] = can_add_rx_filter_msgq(BUS, &trace, &f);
    zassert_true(held[i] >= 0);
  }
  wl_zephyr_can_config_t cfg = fd_peer(2, 1);
  cfg.shared_bus = false;
  cfg.bitrate = 500000U;
  cfg.bitrate_data = 2000000U;
  wl_transport_t *t = wl_zephyr_can_transport(&server_link, &cfg);
  zassert_equal(server_bind(&server, t), WL_ERR_NO_SPACE);
  check_state(CAN_STATE_STOPPED);
  /* Only one free slot. The first exact filter must be removed before the
   * fallback can occupy that slot. Retry on the very same transport. */
  can_remove_rx_filter(BUS, held[0]);
  zassert_ok(server_bind(&server, t));
  zassert_true(server_link.fallback_filter);
  zassert_equal(server_link.exact_filters, 0);
  zassert_equal(server_link.filter_count, 1);
  zassert_true(can_get_mode(BUS) & CAN_MODE_FD);
  finish(&server.node);
  for (size_t i = 1; i < ARRAY_SIZE(held); ++i) can_remove_rx_filter(BUS, held[i]);
}

ZTEST_SUITE(static_can, NULL, NULL, NULL, NULL, NULL);
