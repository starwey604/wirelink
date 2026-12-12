/* SPDX-License-Identifier: Apache-2.0 */
#include <wirelink/zephyr.h>
#include "session_echo.h"
#include <zephyr/net/net_if.h>
#include "wirelink/zephyr/udp.h"
#include "wirelink/node.h"
#include "wirelink/wire.h"
#include "wirelink/cobs.h"
#include "wirelink/crc.h"
#include "udp_socket_contract.h"
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>
#include <errno.h>
#include <string.h>
static wl_zephyr_udp_t adapter;
static wl_node_t node;
static uint8_t rx[WL_PACKET_RX_SLOTS][96];
static wl_packet_stream_t stream;
static uint8_t tx_wire[96];
static const wl_node_stream_ops_t cobs_ops = {
    wl_packet_stream_cobs_crc16_init, wl_packet_stream_cobs_crc16_submit,
    wl_packet_stream_cobs_crc16_feed, wl_packet_stream_abort_rx, wl_packet_stream_notify,
    WL_NODE_COBS_CRC16};
static const wl_node_stream_ops_t length_crc_ops = {
    wl_packet_stream_length16_crc16_init, wl_packet_stream_length16_crc16_submit,
    wl_packet_stream_length16_crc16_feed, wl_packet_stream_abort_rx, wl_packet_stream_notify,
    WL_NODE_LENGTH16_CRC16};
static int sender, foreign;
static struct net_sockaddr_in destination;
static struct net_sockaddr_in address(uint16_t p) {
  struct net_sockaddr_in a = {
      .sin_family = NET_AF_INET, .sin_port = net_htons(p), .sin_addr = NET_INADDR_LOOPBACK_INIT};
  return a;
}
static struct net_sockaddr_in bound(int fd) {
  struct net_sockaddr_in a;
  net_socklen_t n = sizeof(a);
  zassert_ok(zsock_getsockname(fd, (struct net_sockaddr *)&a, &n));
  return a;
}
static int socket_open(void) {
  int fd = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
  zassert_true(fd >= 0);
  struct net_sockaddr_in a = address(0);
  zassert_ok(zsock_bind(fd, (struct net_sockaddr *)&a, sizeof(a)));
  return fd;
}
static uint32_t now(void *user) {
  (void)user;
  return k_uptime_get_32();
}
static uint32_t instance;
static void setup(const wl_node_stream_ops_t *ops, bool learn_peer, bool session_server) {
  static wl_endpoint_session_t session;
  memset(&adapter, 0, sizeof(adapter));
  sender = socket_open();
  foreign = socket_open();
  wl_zephyr_udp_config_t config = {.local = address(0),
                                   .peer = learn_peer ? (struct net_sockaddr_in){0} : bound(sender),
                                   .learn_peer = learn_peer,
                                   .service_budget = 4,
                                   .clock = {now, NULL}};
  static wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_node_layout_t layout = {
      .rx_meta = rx_meta, .instance = ++instance, .rx_storage = rx[0], .rx_storage_size = sizeof(rx),
      .rx_frame_max = 64U, .rx_wire_max = 64U, .tx_frame_max = 64U, .tx_wire_max = 64U, .has_tx = 1U};
  if (session_server) {
    layout.session = &session;
    layout.session_config = (wl_endpoint_session_config_t){.ops = &wl_endpoint_session_ops, .role = WL_SESSION_SERVER, .lease_ms = 1000};
  }
  if (ops) {
    layout.stream = &stream;
    layout.stream_ops = ops;
    layout.stream_tx_wire = (wl_span_t){tx_wire, sizeof(tx_wire)};
    layout.rx_wire_max = layout.tx_wire_max = ops == &cobs_ops
        ? wl_packet_stream_cobs_crc16_bound(64U) : wl_packet_stream_length16_crc16_bound(64U);
  }
  zassert_ok(wl_node_bind_transport(&node, &layout, wl_zephyr_udp_transport(&adapter, &config)));
  destination = address(wl_zephyr_udp_local_port(&adapter));
  zassert_true(destination.sin_port != 0);
}
static void send_bytes(int fd, const uint8_t *data, size_t n) {
  zassert_equal(zsock_sendto(fd, data, n, ZSOCK_MSG_DONTWAIT, (struct net_sockaddr *)&destination,
                             sizeof(destination)),
                (ssize_t)n);
}
static void service_until(unsigned count) {
  for (unsigned i = 0; i < 100 && adapter.received < count; ++i) {
    zassert_ok(wl_zephyr_udp_wait(&adapter, 10));
    zassert_ok(wl_zephyr_udp_service(&adapter, now(NULL)));
  }
  zassert_equal(adapter.received, count);
}
static void cleanup(void) {
  zassert_ok(wl_node_close(&node, now(NULL)));
  zassert_ok(zsock_close(sender));
  zassert_ok(zsock_close(foreign));
  zassert_true(wl_packet_quiescent(&node.port));
}
static struct k_thread producer;
K_THREAD_STACK_DEFINE(producer_stack, 1024);
static void notify_later(void *a, void *b, void *c) {
  (void)a;
  (void)b;
  (void)c;
  k_sleep(K_MSEC(15));
  wl_zephyr_udp_notify(&adapter);
}
ZTEST(static_udp, test_guard_peer_slots_and_latched_wait) {
  setup(NULL, false, false);
  const uint8_t packet[] = {0x57, 0, 22, 0, 1, 2, 3};
  send_bytes(foreign, packet, sizeof(packet));
  send_bytes(sender, NULL, 0);
  uint8_t large[80] = {0};
  send_bytes(sender, large, sizeof(large));
  for (unsigned i = 0; i < 3; ++i)
    send_bytes(sender, packet, sizeof(packet));
  service_until(2);
  zassert_equal(adapter.rejected, 3);
  wl_packet_borrow_t borrow;
  zassert_ok(wl_packet_rx_borrow(&node.port, &borrow));
  zassert_mem_equal(borrow.data, packet, sizeof(packet));
  zassert_false(wl_zephyr_udp_readiness(&adapter, now(NULL)).runnable);
  // Full RX masks the socket, including a queued third packet. Wait for notify.
  k_thread_create(&producer, producer_stack, K_THREAD_STACK_SIZEOF(producer_stack), notify_later,
                  NULL, NULL, NULL, 5, 0, K_NO_WAIT);
  // Consume existing publications before checking the delayed notification.
  while (wl_zephyr_udp_wait(&adapter, 0) == WL_OK) {
  }
  uint32_t begin = now(NULL);
  zassert_ok(wl_zephyr_udp_wait(&adapter, 100));
  zassert_true(now(NULL) - begin >= 5);
  zassert_ok(k_thread_join(&producer, K_SECONDS(1)));
  zassert_ok(wl_packet_rx_release(&node.port, &borrow));
  service_until(3);
  for (unsigned i = 0; i < 2; ++i) {
    zassert_ok(wl_packet_rx_borrow(&node.port, &borrow));
    zassert_ok(wl_packet_rx_release(&node.port, &borrow));
  }
  wl_packet_token_t token;
  zassert_ok(wl_packet_tx_submit(&node.port, packet, sizeof(packet), &token));
  zassert_equal(wl_packet_tx_take(&node.port, &token), WL_PACKET_CONSUMED | WL_PACKET_DRAINED);
  uint8_t result[32];
  int n = -1;
  for (unsigned i = 0; i < 100 && n < 0; ++i) {
    n = zsock_recv(sender, result, sizeof(result), ZSOCK_MSG_DONTWAIT);
    if (n < 0)
      k_sleep(K_MSEC(1));
  }
  zassert_equal(n, sizeof(packet));
  zassert_mem_equal(result, packet, sizeof(packet));
  zassert_equal(wl_zephyr_udp_socket_classify_send(-1, 7, EAGAIN), WL_PACKET_BUSY);
  zassert_equal(wl_zephyr_udp_socket_classify_send(6, 7, 0), WL_PACKET_FAILED);
  zassert_ok(wl_zephyr_udp_request_stop(&adapter));
  zassert_equal(wl_zephyr_udp_wait(&adapter, 0), WL_ERR_CANCELLED);
  cleanup();
}
ZTEST(static_udp, test_selected_cobs_decode_and_recovery) {
  setup(&cobs_ops, false, false);
  uint8_t payload[] = {0, 1, 2, 3};
  uint8_t raw[WL_WIRE_NATIVE_HEADER + sizeof(payload) + 2U];
  uint8_t wire[64];
  size_t n = 0;
  zassert_ok(wl_wire_native_none_seal(raw, WL_WIRE_NATIVE_HEADER + sizeof(payload), 22U,
                                        sizeof(payload)));
  memcpy(raw + WL_WIRE_NATIVE_HEADER, payload, sizeof(payload));
  const uint16_t crc = wl_crc16_ccitt_false(raw, WL_WIRE_NATIVE_HEADER + sizeof(payload));
  raw[WL_WIRE_NATIVE_HEADER + sizeof(payload)] = (uint8_t)(crc >> 8U);
  raw[WL_WIRE_NATIVE_HEADER + sizeof(payload) + 1U] = (uint8_t)crc;
  zassert_ok(wl_cobs_encode(raw, sizeof(raw), wire, sizeof(wire) - 1U, &n));
  wire[n++] = 0U;
  wire[2] ^= 1;
  send_bytes(sender, wire, n);
  wire[2] ^= 1;
  send_bytes(sender, wire, n);
  service_until(1);
  zassert_equal(adapter.rejected, 1);
  wl_packet_borrow_t borrow;
  zassert_ok(wl_packet_rx_borrow(&node.port, &borrow));
  zassert_equal(borrow.length, 8);
  zassert_mem_equal(borrow.data + 4, payload, sizeof(payload));
  zassert_ok(wl_packet_rx_release(&node.port, &borrow));
  cleanup();
}
ZTEST(static_udp, test_length_crc_block) {
  setup(&length_crc_ops, false, false);
  uint8_t block[] = {4, 0, WL_WIRE_MAGIC, WL_WIRE_MSG, 22, 0, 0, 0, 0xaa};
  uint16_t crc = wl_crc16_ccitt_false(block, 6);
  block[6] = (uint8_t)(crc >> 8U);
  block[7] = (uint8_t)crc;
  send_bytes(sender, block, sizeof(block));
  service_until(1);
  wl_packet_borrow_t borrow;
  zassert_ok(wl_packet_rx_borrow(&node.port, &borrow));
  zassert_equal(borrow.length, 4);
  zassert_mem_equal(borrow.data, block + 2, 4);
  zassert_ok(wl_packet_rx_release(&node.port, &borrow));
  cleanup();
}

/* Generated session nodes exercise the same bind/step/close path as firmware. */
WL_ZEPHYR_TRANSPORT_DT_DEFINE(listener, DT_NODELABEL(listener));
static server_node_t server;
static client_node_t client;
static wl_session_close_reason_t close_reason;
static uint32_t sample_sequence;
static unsigned echo_value;

void server_closed(server_node_t *self, uint32_t peer, wl_session_close_reason_t why) {
  (void)self;
  zassert_not_equal(peer, 0);
  close_reason = why;
}
int32_t server_on_echo(server_node_t *self, const request_t *req, response_t *resp) {
  (void)self;
  resp->value = req->value;
  return 0;
}
void client_on_sample(client_node_t *self, const sample_t *sample) {
  (void)self;
  sample_sequence = sample->sequence;
}
static void reply(client_node_t *self, wl_rpc_result_t result, const response_t *resp) {
  (void)self;
  zassert_equal(result.outcome, WL_RPC_SUCCESS);
  echo_value = resp->value;
}

static void send_control(int fd, uint16_t op, uint32_t id) {
  uint8_t frame[WL_WIRE_SESSION_FRAME_SIZE];
  zassert_ok(wl_wire_session_seal(frame, sizeof(frame), op, id, 1000, 0));
  send_bytes(fd, frame, sizeof(frame));
}

static void check_reply(const wl_zephyr_udp_t *a, int fd, uint16_t op, uint32_t id, int32_t status) {
  uint8_t frame[32];
  struct zsock_pollfd pfd = {.fd = fd, .events = ZSOCK_POLLIN};
  zassert_equal(zsock_poll(&pfd, 1, 100), 1);
  ssize_t n = zsock_recv(fd, frame, sizeof(frame), ZSOCK_MSG_DONTWAIT);
  wl_wire_frame_t parsed = {0};
  wl_session_frame_t ctrl = {0};
  zassert_true(n > 0);
  size_t length = (size_t)n;
  if (a->config.decode) zassert_ok(a->config.decode(frame, length, &length));
  zassert_equal(length, WL_WIRE_SESSION_FRAME_SIZE);
  zassert_ok(wl_wire_frame_read(frame, length, &parsed));
  zassert_ok(wl_wire_session_read(&parsed, &ctrl));
  zassert_equal(ctrl.op, op);
  zassert_equal(ctrl.session, id);
  zassert_equal(ctrl.status, status);
}

static void pump_pair(void) {
  for (unsigned i = 0; i < 8; ++i) {
    zassert_ok(wl_node_step(&client.node, now(NULL)));
    zassert_ok(wl_node_step(&server.node, now(NULL)));
    k_sleep(K_MSEC(1));
  }
}

ZTEST(static_udp, test_dynamic_session_admission_and_interface_loss) {
  zassert_ok(server_bind(&server, wl_zephyr_transport_dt(listener)));
  wl_zephyr_udp_t *a = &listener.adapter;
  destination = address(wl_zephyr_udp_local_port(a));
  int b = socket_open();
  send_control(b, WL_WIRE_SESSION_PING, 77);
  uint8_t rpc[WL_WIRE_NATIVE_HEADER + WL_WIRE_RPC_HEADER_DATA];
  size_t n;
  zassert_ok(wl_wire_rpc_write(rpc + WL_WIRE_NATIVE_HEADER, WL_WIRE_RPC_HEADER_DATA, 78, 1, 0, &n));
  zassert_ok(wl_wire_frame_seal(rpc, sizeof(rpc), WL_WIRE_RPC_REQ, REQUEST_MESSAGE_ID, n));
  send_bytes(b, rpc, sizeof(rpc));
  zassert_ok(wl_zephyr_udp_wait(a, 100));
  zassert_ok(wl_node_step(&server.node, now(NULL)));
  check_reply(a, b, WL_WIRE_SESSION_REJECT, 77, WL_ERR_NOT_CONNECTED);
  check_reply(a, b, WL_WIRE_SESSION_REJECT, 78, WL_ERR_NOT_CONNECTED);
  zassert_false(a->have_peer);

  wl_zephyr_udp_config_t config = {.local = address(0), .peer = destination, .service_budget = 4,
                                    .clock = {now, NULL}};
  zassert_ok(client_bind(&client, wl_zephyr_udp_transport(&adapter, &config)));
  pump_pair();
  zassert_true(a->peer_learned);
  zassert_equal(wl_node_session_state(&client.node), WL_SESSION_ACTIVE);
  send_control(b, WL_WIRE_SESSION_OPEN, 79);
  pump_pair();
  check_reply(a, b, WL_WIRE_SESSION_REJECT, 79, WL_ERR_BUSY);
  zassert_equal(a->io.peer.sin_port, net_htons(wl_zephyr_udp_local_port(&adapter)));
  zassert_ok(client_call_echo(&client, &(request_t){.value = 91}, reply));
  zassert_ok(server_send_sample(&server, &(sample_t){.sequence = 108}));
  pump_pair();
  zassert_equal(echo_value, 91);
  zassert_equal(sample_sequence, 108);

  /* CLOSE and an old OPEN are committed in one service batch. Only CLOSE may
   * survive the peer release; the second packet no longer has a sender tag. */
  zassert_ok(wl_node_session_close(&client.node));
  zassert_ok(wl_node_step(&client.node, now(NULL)));
  send_control(adapter.io.socket_fd, WL_WIRE_SESSION_OPEN, 80);
  uint64_t before = a->received;
  for (unsigned i = 0; a->received != before + 2 && i < 10; ++i) {
    zassert_ok(wl_zephyr_udp_wait(a, 100));
    zassert_ok(wl_zephyr_udp_service(a, now(NULL)));
  }
  zassert_equal(a->received, before + 2);
  zassert_ok(wl_node_step(&server.node, now(NULL)));
  zassert_equal(close_reason, WL_SESSION_CLOSE_PEER);
  zassert_false(a->have_peer);
  zassert_false(wl_packet_rx_ready(&server.node.port));
  zassert_ok(wl_zephyr_node_close(&client.node, 100));
  send_control(b, WL_WIRE_SESSION_OPEN, 81);
  zassert_ok(wl_zephyr_udp_wait(a, 100));
  zassert_ok(wl_node_step(&server.node, now(NULL)));
  check_reply(a, b, WL_WIRE_SESSION_ACK, 81, 0);

  struct net_if *iface = NULL;
  zassert_not_null(net_if_ipv4_addr_lookup(&destination.sin_addr, &iface));
  while (wl_zephyr_udp_wait(a, 0) == WL_OK) {}
  zassert_ok(net_if_down(iface));
  struct zsock_pollfd wake = {.fd = a->io.wake_fd, .events = ZSOCK_POLLIN};
  zassert_equal(zsock_poll(&wake, 1, 100), 1);
  zassert_true(wake.revents & ZSOCK_POLLIN);
  zassert_ok(wl_zephyr_udp_wait(a, 100));
  zassert_true(wl_zephyr_udp_readiness(a, now(NULL)).runnable);
  zassert_ok(wl_node_step(&server.node, now(NULL)));
  zassert_equal(close_reason, WL_SESSION_CLOSE_LINK_LOST);
  zassert_false(a->have_peer);
  zassert_ok(net_if_up(iface));
  zassert_ok(client_bind(&client, wl_zephyr_udp_transport(&adapter, &config)));
  pump_pair();
  zassert_equal(wl_node_session_state(&client.node), WL_SESSION_ACTIVE);
  zassert_ok(wl_zephyr_node_close(&client.node, 100));
  zassert_ok(wl_zephyr_node_close(&server.node, 100));
  zassert_ok(zsock_close(b));
}

ZTEST(static_udp, test_owner_sets_fixed_peer) {
  setup(NULL, false, false);
  struct net_sockaddr_in peer = bound(foreign);
  zassert_equal(wl_zephyr_udp_set_peer(&adapter, &(struct net_sockaddr_in){0}), WL_ERR_INVALID_ARG);
  zassert_ok(wl_zephyr_udp_set_peer(&adapter, &peer));
  adapter.transport.ops->reset_peer(&adapter.transport);
  zassert_true(adapter.have_peer);
  uint8_t data[] = {3};
  send_bytes(sender, data, 1);
  send_bytes(foreign, data, 1);
  service_until(1);
  zassert_equal(adapter.rejected, 1);
  zassert_equal(wl_zephyr_udp_submit(&adapter, data, 1, (wl_packet_token_t){0}), WL_PACKET_SENT);
  struct zsock_pollfd pfd = {.fd = foreign, .events = ZSOCK_POLLIN};
  zassert_equal(zsock_poll(&pfd, 1, 100), 1);
  uint8_t value;
  zassert_equal(zsock_recv(foreign, &value, 1, ZSOCK_MSG_DONTWAIT), 1);
  zassert_equal(value, 3);
  cleanup();
}

ZTEST(static_udp, test_stateless_learns_only_valid_frames) {
  setup(NULL, true, false);
  uint8_t data[] = {WL_WIRE_MAGIC, WL_WIRE_MSG, 1, 0};
  zassert_equal(wl_zephyr_udp_submit(&adapter, data, sizeof(data), (wl_packet_token_t){0}),
                WL_PACKET_FAILED);
  send_bytes(foreign, data, 1); /* Truncated native header cannot claim the listener. */
  send_bytes(sender, data, sizeof(data));
  send_bytes(foreign, data, sizeof(data));
  send_bytes(sender, data, sizeof(data));
  service_until(2);
  zassert_equal(adapter.rejected, 2);
  zassert_equal(adapter.io.peer.sin_port, bound(sender).sin_port);
  cleanup();
}

static wl_packet_submit_t send_foreign(void *user, const uint8_t *bytes, size_t n,
                                       wl_packet_token_t token) {
  (void)user;
  (void)token;
  send_bytes(foreign, bytes, n);
  return WL_PACKET_SENT;
}

ZTEST(static_udp, test_admission_replies_follow_selected_framing) {
  const wl_node_stream_ops_t *const codecs[] = {&cobs_ops, &length_crc_ops};
  for (size_t i = 0; i < ARRAY_SIZE(codecs); ++i) {
    setup(codecs[i], true, true);
    uint8_t ping[WL_WIRE_SESSION_FRAME_SIZE];
    zassert_ok(wl_wire_session_seal(ping, sizeof(ping), WL_WIRE_SESSION_PING, 91, 1000, 0));
    wl_packet_stream_t encoder = stream;
    encoder.config.physical_submit = send_foreign;
    zassert_equal(codecs[i]->submit(&encoder, ping, sizeof(ping), (wl_packet_token_t){0}),
                  WL_PACKET_SENT);
    zassert_ok(wl_zephyr_udp_wait(&adapter, 100));
    zassert_ok(wl_zephyr_udp_service(&adapter, now(NULL)));
    check_reply(&adapter, foreign, WL_WIRE_SESSION_REJECT, 91, WL_ERR_NOT_CONNECTED);
    zassert_false(adapter.have_peer);
    cleanup();
  }
}
ZTEST_SUITE(static_udp, NULL, NULL, NULL, NULL, NULL);
