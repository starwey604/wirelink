/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include "spi_internal.h"
#include "wirelink/crc.h"
#include "wirelink/node.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/spi/spidev.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#ifdef WL_TEST_SPI_NODES
#include "spi_test.h"
#endif

enum { BLOCK = 63 };
typedef struct {
  uint8_t miso[BLOCK], mosi[BLOCK];
  int edge, failure;
  unsigned queued, transfers, configured;
  bool high;
  wl_node_t *peer;
} bus_t;

static int control(void *user, int fd, unsigned long request, void *arg) {
  bus_t *b = user;
  assert(fcntl(fd, F_GETFD) >= 0);
  if (request == SPI_IOC_WR_MODE) {
    assert(*(uint8_t *)arg == 3);
    b->configured |= 1;
  } else if (request == SPI_IOC_WR_BITS_PER_WORD) {
    assert(*(uint8_t *)arg == 8);
    b->configured |= 2;
  } else if (request == SPI_IOC_WR_MAX_SPEED_HZ) {
    assert(*(uint32_t *)arg == 10000000);
    b->configured |= 4;
  } else if (request == GPIO_V2_GET_LINE_IOCTL) {
    struct gpio_v2_line_request *line = arg;
    assert(line->offsets[0] == 7 && line->num_lines == 1);
    assert(line->config.flags == (GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_EDGE_RISING |
                                  GPIO_V2_LINE_FLAG_ACTIVE_LOW));
    b->edge = line->fd = eventfd(0, EFD_CLOEXEC);
    assert(b->edge >= 0);
  } else if (request == GPIO_V2_LINE_GET_VALUES_IOCTL) {
    struct gpio_v2_line_values *level = arg;
    assert(fd == b->edge && level->mask == 1);
    level->bits = b->high;
  } else {
    assert(request == SPI_IOC_MESSAGE(1));
    struct spi_ioc_transfer *xfer = arg;
    assert(xfer->len == BLOCK);
    if (b->failure) return -1;
    memcpy(b->mosi, (void *)(uintptr_t)xfer->tx_buf, BLOCK);
    size_t n = b->mosi[0] | ((size_t)b->mosi[1] << 8);
    assert(!n || n + 4 <= BLOCK);
    for (size_t i = n ? n + 4 : 0; i < BLOCK; ++i) assert(!b->mosi[i]);
    uint8_t *rx = (uint8_t *)(uintptr_t)xfer->rx_buf;
    if (b->queued) {
      memcpy(rx, b->miso, BLOCK);
      if (!--b->queued) b->high = false;
    } else {
      memset(rx, 0, BLOCK);
    }
    ++b->transfers;
    if (n && b->peer) {
      size_t used;
      assert(wl_node_rx_feed(b->peer, b->mosi, n + 4, &used) == WL_OK && used == n + 4);
    }
    return BLOCK;
  }
  return 0;
}

static wl_spi_t *open_bus(bus_t *bus, bool drdy, unsigned interval) {
  wl_spi_config_t cfg = {.device = "/dev/null", .mode = 3, .speed_hz = 10000000,
    .drdy_chip = drdy ? "/dev/null" : NULL, .drdy_line = 7, .drdy_active_low = true,
    .block_size = drdy ? BLOCK : 0, .service_budget = 2, .poll_ms = interval, .inter_frame_delay_us = 1};
  wl_spi_t *s;
  assert(wl_spi_open_with_backend(&s, &cfg, NULL, &(wl_spi_backend_t){control, bus}) == WL_OK);
  assert(bus->configured == 7);
  if (drdy) assert(fcntl(bus->edge, F_GETFL) & O_NONBLOCK);
  return s;
}

static void test_open(void) {
  wl_spi_config_t cfg = {.device = "/nonexistent/wirelink-spi-test"};
  int err;
  wl_spi_t *s;
  assert(wl_spi_open(&s, &cfg, &err) == WL_ERR_IO && err == ENOENT && !s);
  assert(wl_spi_open(&s, NULL, &err) == WL_ERR_INVALID_ARG && !err);
  cfg.bits_per_word = 16;
  assert(wl_spi_open(&s, &cfg, NULL) == WL_ERR_INVALID_ARG);
  cfg.bits_per_word = 0;
  cfg.mode = 4;
  assert(wl_spi_open(&s, &cfg, NULL) == WL_ERR_INVALID_ARG);
  cfg.mode = 0;
  cfg.block_size = 2057;
  assert(wl_spi_open(&s, &cfg, NULL) == WL_ERR_INVALID_ARG);
  cfg.block_size = 7;
  assert(wl_spi_open(&s, &cfg, NULL) == WL_ERR_INVALID_ARG);
  cfg.block_size = 0;
  cfg.service_budget = 17;
  assert(wl_spi_open(&s, &cfg, NULL) == WL_ERR_INVALID_ARG);
  cfg.device = "/dev/null";
  cfg.service_budget = 0;
  assert(wl_spi_open(&s, &cfg, &err) == WL_ERR_IO && err == ENOTTY);
}

static void frame(uint8_t *wire, size_t n) {
  memset(wire, 0, BLOCK);
  wire[0] = (uint8_t)n;
  wl_wire_frame_seal(wire + 2, n, WL_WIRE_MSG, 7, n - 4);
  uint16_t crc = wl_crc16_ccitt_false(wire, n + 2);
  wire[n + 2] = (uint8_t)(crc >> 8);
  wire[n + 3] = (uint8_t)crc;
}

static wl_packet_submit_t physical_submit(void *user, const uint8_t *data, size_t n,
                                          wl_packet_token_t token) {
  wl_transport_t *t = user;
  return t->ops->submit(t, data, n, token);
}

static void test_blocks(bool drdy) {
  bus_t b = {0};
  wl_spi_t *s = open_bus(&b, drdy, drdy ? 0 : 10);
  wl_transport_t *t = wl_spi_transport(s);
  wl_packet_port_t port;
  uint8_t rx[8][BLOCK], tx[BLOCK];
  wl_packet_rx_meta_t rx_meta[8];
  assert(wl_packet_init(&port, &(wl_packet_config_t){
      .instance = 1, .rx_meta = rx_meta, .rx_slots = 8, .submit = physical_submit, .user = t,
      .rx_storage = rx[0], .rx_storage_size = sizeof(rx), .rx_unit_size = BLOCK}) == WL_OK);
  wl_transport_attach_t info = {.port = &port, .rx_wire_max = 16, .tx_wire_max = BLOCK};
  assert(t->ops->attach(t, &info) == WL_ERR_INVALID_ARG);
  info.framing = WL_NODE_LENGTH16_CRC16;
  info.tx_wire_max = drdy ? BLOCK + 1 : 2057;
  assert(t->ops->attach(t, &info) == WL_ERR_INVALID_ARG);
  info.tx_wire_max = BLOCK;
  b.high = drdy;
  assert(t->ops->attach(t, &info) == WL_OK);
  assert(t->ops->attach(t, &info) == WL_ERR_BUSY);
  frame(tx, 6);
  frame(b.miso, 4);
  b.queued = 3;
  uint32_t now = UINT32_MAX - 5;
  assert(t->ops->readiness(t, now).runnable);
  assert(t->ops->service(t, now) == WL_OK && b.transfers == 2);
  wl_packet_token_t token = {0};
  assert(t->ops->submit(t, tx, 10, token) == WL_PACKET_SENT);
  assert(!memcmp(tx, b.mosi, 10));
  assert(wl_spi_stats(s).received == 3 && wl_spi_stats(s).sent == 1);
  wl_packet_borrow_t packet;
  while (wl_packet_rx_borrow(&port, &packet) == WL_OK) {
    assert(packet.length == 4 && !memcmp(packet.data, b.miso + 2, 4));
    assert(wl_packet_rx_release(&port, &packet) == WL_OK);
  }
  if (!drdy) {
    assert(t->ops->readiness(t, 0).next_deadline_ms == 4);
    assert(t->ops->service(t, 3) == WL_OK && b.transfers == 3);
    assert(t->ops->service(t, 4) == WL_OK && b.transfers == 4); /* Idle poll: no burst. */
  } else {
    assert(t->ops->wait(t, 0) == WL_ERR_NO_DATA);
    assert(eventfd_write(b.edge, 1) == 0); /* Pulse already low when owner wakes. */
    assert(t->ops->wait(t, 1000) == WL_OK);
    assert(t->ops->readiness(t, 0).runnable);
    assert(t->ops->service(t, 0) == WL_OK && b.transfers == 4);
    assert(!t->ops->readiness(t, 0).runnable);
    t->ops->notify(t);
    assert(t->ops->wait(t, 1000) == WL_OK);
    assert(t->ops->wait(t, 0) == WL_ERR_NO_DATA);
  }
  assert(!wl_spi_stats(s).rejected);
  b.miso[2] ^= 1;
  b.queued = 1;
  assert(t->ops->submit(t, tx, 10, token) == WL_PACKET_SENT);
  frame(b.miso, 13); /* Valid CRC, too large for attached RX bound. */
  b.queued = 1;
  assert(t->ops->submit(t, tx, 10, token) == WL_PACKET_SENT);
  assert(wl_spi_stats(s).rejected == 2);
  frame(b.miso, 12);
  b.queued = 9;
  for (unsigned i = 0; i < 9; ++i) assert(t->ops->submit(t, tx, 10, token) == WL_PACKET_SENT);
  assert(wl_spi_stats(s).received == 11 && wl_spi_stats(s).rx_drops == 1);
  assert(!t->ops->readiness(t, 100).runnable);
  b.failure = 1;
  assert(t->ops->submit(t, tx, 10, token) == WL_PACKET_FAILED);
  assert(wl_spi_stats(s).errors == 1);
  assert(t->ops->stop(t) == WL_OK && t->ops->submit(t, tx, 10, token) == WL_PACKET_FAILED);
  wl_spi_close(s);
}

#ifdef WL_TEST_SPI_NODES
static bus_t session_bus;
static peripheral_node_t peer;
static unsigned replies;
static wl_rpc_result_t result;
static uint32_t now;

static uint32_t clock_now(void *user) { (void)user; return now; }

static wl_err_t queue(peripheral_node_t *self, const uint8_t *data, size_t n) {
  (void)self;
  assert(n <= BLOCK && !session_bus.queued);
  memcpy(session_bus.miso, data, n);
  memset(session_bus.miso + n, 0, BLOCK - n);
  ++session_bus.queued;
  /* A brief DRDY pulse: no level hint. Only poll on the line fd sees it. */
  assert(eventfd_write(session_bus.edge, 1) == 0);
  return WL_OK;
}
int32_t peripheral_on_echo(peripheral_node_t *self, const request_t *req, response_t *resp) {
  (void)self;
  resp->value = req->value;
  return req->value ? 0 : -17;
}
static void reply(controller_node_t *self, wl_rpc_result_t r, const response_t *resp) {
  (void)self;
  assert(resp ? resp->value == 42 : r.status == -17);
  result = r;
  ++replies;
}
void peripheral_on_session_close(peripheral_node_t *self, uint32_t id, wl_session_close_reason_t why) {
  (void)self; (void)id; (void)why;
}
int32_t controller_on_echo(controller_node_t *self, const request_t *req, response_t *resp) {
  (void)self; (void)req; (void)resp;
  assert(0); return -1;
}
void controller_on_sample(controller_node_t *self, const sample_t *msg) {
  (void)self; (void)msg; assert(0);
}
void peripheral_on_batch(peripheral_node_t *self, const batch_t *msg) {
  (void)self; (void)msg; assert(0);
}

static void test_sessions(void) {
  wl_spi_t *s = open_bus(&session_bus, true, 0);
  controller_node_t c;
  wl_transport_t *t = wl_spi_transport(s);
  for (unsigned bind = 0; bind < 2; ++bind) {
    now = 1;
    assert(peripheral_bind_sync(&peer, queue) == WL_OK);
    session_bus.peer = &peer.node;
    assert(controller_bind(&c, t) == WL_OK);
    assert(wl_node_step(&c.node, now) == WL_OK);
    assert(wl_node_step(&peer.node, now) == WL_OK && session_bus.queued == 1);
    assert(wl_node_wait(&c.node, now, 1000) == WL_OK);
    assert(wl_node_step(&c.node, now) == WL_OK);
    assert(wl_node_session_state(&c.node) == WL_SESSION_ACTIVE);
    /* The next lease heartbeat and each reply arrive by DRDY alone. */
    for (unsigned i = 0; i < 3; ++i) {
      now = 101 + i;
      if (i) assert(controller_call_echo(&c, &(request_t){.value = i == 1 ? 42 : 0}, reply) == WL_OK);
      assert(wl_node_step(&c.node, now) == WL_OK);
      assert(wl_node_step(&peer.node, now) == WL_OK && session_bus.queued);
      assert(wl_node_poll(&c.node, (wl_clock_t){clock_now, NULL}, 1000) == WL_OK);
      assert(!session_bus.queued);
      if (i) assert(result.outcome == (i == 1 ? WL_RPC_SUCCESS : WL_RPC_REJECTED));
    }
    session_bus.peer = NULL;
    assert(wl_node_close(&peer.node, now) == WL_OK);
    assert(wl_node_close(&c.node, now) == WL_OK && wl_node_quiescent(&c.node));
  }
  assert(replies == 4);
  wl_spi_close(s);
}
#else
/* Without WLC, use the same length/CRC node layout and reflect the actual
 * OPEN and RPC request as an ACK and echo response on the following clocks. */
static unsigned echoes;
static void echoed(void) { ++echoes; }
static void raw_reply(wl_endpoint_t *ep, const wl_endpoint_call_t *call, wl_rpc_result_t r,
                      const uint8_t *body, size_t length) {
  (void)ep;
  assert(r.outcome == WL_RPC_SUCCESS && length == 1 && body[0] == 42);
  call->callback();
}

static void reflect(bus_t *b, uint8_t kind, uint8_t route) {
  size_t n = b->mosi[0];
  assert(n >= 12 && n + 4 <= BLOCK);
  memcpy(b->miso, b->mosi, BLOCK);
  b->miso[3] = kind;
  b->miso[4] = route;
  uint16_t crc = wl_crc16_ccitt_false(b->miso, n + 2);
  b->miso[n + 2] = (uint8_t)(crc >> 8);
  b->miso[n + 3] = (uint8_t)crc;
  b->queued = 1;
  assert(eventfd_write(b->edge, 1) == 0);
}

static void test_sessions(void) {
  static const wl_node_stream_ops_t framing = {
    wl_packet_stream_length16_crc16_init, wl_packet_stream_length16_crc16_submit,
    wl_packet_stream_length16_crc16_feed, wl_packet_stream_abort_rx, wl_packet_stream_notify,
    WL_NODE_LENGTH16_CRC16
  };
  bus_t b = {0};
  wl_spi_t *s = open_bus(&b, true, 0);
  uint8_t rx[2][BLOCK + 1], tx[BLOCK], requests[WL_ENDPOINT_CALLS][32];
  wl_endpoint_session_t session;
  wl_packet_stream_t stream;
  wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_endpoint_client_t client;
  wl_endpoint_tx_t tx_meta[WL_ENDPOINT_CALLS];
  wl_node_layout_t layout = {
    .rx_meta = rx_meta,
    .rx_storage = rx[0], .rx_storage_size = sizeof(rx), .rx_frame_max = BLOCK - 4,
    .tx_frame_max = BLOCK - 4, .rx_wire_max = BLOCK, .tx_wire_max = BLOCK, .has_tx = 1,
    .session = &session, .session_config = {.ops = &wl_endpoint_session_ops, .role = WL_SESSION_CLIENT, .lease_ms = 300},
    .storage = {.requests = requests[0], .request_stride = 32,
                .client = &client, .tx = tx_meta, .tx_capacity = WL_ENDPOINT_CALLS}, .route = wl_endpoint_response,
    .stream = &stream, .stream_ops = &framing, .stream_tx_wire = {tx, sizeof(tx)}
  };
  wl_node_t node;
  for (unsigned i = 0; i < 2; ++i) {
    assert(wl_node_bind_transport(&node, &layout, wl_spi_transport(s)) == WL_OK);
    assert(wl_node_step(&node, 0) == WL_OK && b.mosi[4] == WL_WIRE_SESSION_OPEN);
    reflect(&b, WL_WIRE_SESSION, WL_WIRE_SESSION_ACK);
    assert(wl_node_wait(&node, 0, 1000) == WL_OK && wl_node_step(&node, 0) == WL_OK);
    assert(wl_node_session_state(&node) == WL_SESSION_ACTIVE);
    uint8_t slot, *body;
    size_t capacity;
    assert(wl_endpoint_call_claim(&node.core, &slot, &body, &capacity) == WL_OK && capacity);
    body[0] = 42;
    assert(wl_endpoint_call_commit(&node.core, slot, 20, 21, 1, 0, 100, 0,
                                   raw_reply, echoed, NULL, NULL) == WL_OK);
    assert(wl_node_step(&node, 1) == WL_OK && b.mosi[3] == WL_WIRE_RPC_REQ);
    reflect(&b, WL_WIRE_RPC_RESP, 21);
    assert(wl_node_wait(&node, 1, 1000) == WL_OK && wl_node_step(&node, 1) == WL_OK);
    assert(echoes == i + 1);
    assert(wl_node_close(&node, 2) == WL_OK && wl_node_quiescent(&node));
  }
  wl_spi_close(s);
}
#endif

int main(void) {
  test_open();
  test_blocks(true);
  test_blocks(false);
  test_sessions();
  return 0;
}
