/* SPDX-License-Identifier: Apache-2.0 */
#include "spi_test.h"
#include <errno.h>
#include <string.h>
#include <wirelink/zephyr.h>
#include <zephyr/ztest.h>

#define LINK DT_NODELABEL(wl_link)
#define BLOCK DT_PROP(LINK, block_size)
WL_ZEPHYR_TRANSPORT_DT_DEFINE(link_dt, LINK);

static unsigned samples, batches;
static sample_t sample;
static batch_t batch;

void controller_on_sample(controller_node_t *self, const sample_t *msg) {
  (void)self;
  sample = *msg;
  ++samples;
}
void peripheral_on_batch(peripheral_node_t *self, const batch_t *msg) {
  (void)self;
  batch = *msg;
  ++batches;
}
int32_t peripheral_on_echo(peripheral_node_t *self, const request_t *req, response_t *resp) {
  (void)self;
  resp->value = req->value;
  return req->value ? 0 : -17;
}
int32_t controller_on_echo(controller_node_t *self, const request_t *req, response_t *resp) {
  (void)self;
  resp->value = req->value;
  return req->value ? 0 : -17;
}
void peripheral_on_session_close(peripheral_node_t *self, uint32_t peer, wl_session_close_reason_t why) {
  (void)self; (void)peer; (void)why;
}

#if DT_NODE_HAS_COMPAT(DT_BUS(LINK), wirelink_test_spi)
#include <zephyr/drivers/gpio/gpio_emul.h>

static struct {
  const struct spi_buf_set *tx, *rx;
  spi_callback_t cb;
  void *ctx;
  unsigned exchanges, duplex, opens, pings, acks;
  uint8_t last_mosi[BLOCK];
  wl_node_t *peer_owner;
  bool damage;
  int arm_error, result;
} bus;

static size_t check_padding(const uint8_t *p) {
  size_t n = p[0] | ((size_t)p[1] << 8);
  zassert_true(!n || (n >= 4 && n + 4 <= BLOCK));
  for (size_t i = n ? n + 4 : 0; i < BLOCK; ++i) zassert_equal(p[i], 0);
  if (n && p[3] == WL_WIRE_SESSION) {
    if (p[4] == WL_WIRE_SESSION_OPEN) ++bus.opens;
    if (p[4] == WL_WIRE_SESSION_PING) ++bus.pings;
    if (p[4] == WL_WIRE_SESSION_ACK) ++bus.acks;
  }
  return n;
}

static int bridge_exchange(const struct device *dev, const struct spi_config *cfg,
                           const struct spi_buf_set *tx, const struct spi_buf_set *rx) {
  (void)cfg;
  zassert_equal(tx->count, 1);
  zassert_equal(rx->count, 1);
  zassert_equal(tx->buffers->len, BLOCK);
  zassert_equal(rx->buffers->len, BLOCK);
  ++bus.exchanges;
  if (!bus.cb) return -EIO;
  size_t mosi = check_padding(tx->buffers->buf), miso = check_padding(bus.tx->buffers->buf);
  if (mosi) memcpy(bus.last_mosi, tx->buffers->buf, BLOCK);
  bus.duplex += mosi && miso;
  memcpy(bus.rx->buffers->buf, tx->buffers->buf, BLOCK);
  memcpy(rx->buffers->buf, bus.tx->buffers->buf, BLOCK);
  if (bus.damage && miso) {
    ((uint8_t *)rx->buffers->buf)[miso + 2] ^= 1;
    bus.damage = false;
  }
  spi_callback_t done = bus.cb;
  bus.cb = NULL;
  done(dev, bus.result, bus.ctx);
  if (bus.peer_owner) zassert_ok(wl_node_step(bus.peer_owner, 149));
  return 0;
}

#ifdef CONFIG_SPI_ASYNC
static int bridge_arm(const struct device *dev, const struct spi_config *cfg,
                      const struct spi_buf_set *tx, const struct spi_buf_set *rx,
                      spi_callback_t cb, void *ctx) {
  (void)dev; (void)cfg;
  if (bus.arm_error) return bus.arm_error;
  zassert_is_null(bus.cb);
  zassert_equal(tx->buffers->len, BLOCK);
  zassert_equal(rx->buffers->len, BLOCK);
  bus.tx = tx; bus.rx = rx; bus.cb = cb; bus.ctx = ctx;
  return 0;
}
#endif

static int bridge_release(const struct device *dev, const struct spi_config *cfg) {
  (void)dev; (void)cfg;
  return -ENOTSUP; /* Does not cancel a physical peripheral DMA lease. */
}

static DEVICE_API(spi, bridge_api) = {
  .transceive = bridge_exchange, .release = bridge_release,
#ifdef CONFIG_SPI_ASYNC
  .transceive_async = bridge_arm,
#endif
};
DEVICE_DT_DEFINE(DT_BUS(LINK), NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_SPI_INIT_PRIORITY,
                 &bridge_api);
#endif

ZTEST(static_spi, test_dt_and_limits) {
  wl_zephyr_spi_config_t c = link_dt.config;
  zassert_equal(c.role, WL_ZEPHYR_SPI_ROLE_CONTROLLER);
  zassert_equal(c.block_size, BLOCK);
  zassert_equal(c.poll_ms, c.drdy.port ? 0 : 1);
  zassert_equal((uintptr_t)c.rx_buf.data % WL_NODE_BUFFER_ALIGN, 0);
  zassert_equal((uintptr_t)c.tx_buf.data % WL_NODE_BUFFER_ALIGN, 0);
  static wl_packet_port_t port;
  wl_transport_attach_t info = {.port = &port, .tx_wire_max = BLOCK};
  wl_transport_t *t = wl_zephyr_transport_dt(link_dt);
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  info.framing = WL_NODE_COBS_CRC16;
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  info.framing = WL_NODE_LENGTH16_CRC16;
  info.rx_wire_max = BLOCK + 1;
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  info.rx_wire_max = BLOCK;
  c.block_size = 2057;
  t = wl_zephyr_spi_transport(&link_dt.adapter, &c);
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  c.block_size = 0;
  c.rx_buf.length = BLOCK - 1;
  t = wl_zephyr_spi_transport(&link_dt.adapter, &c);
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  c.rx_buf = c.tx_buf;
  t = wl_zephyr_spi_transport(&link_dt.adapter, &c);
  zassert_equal(t->ops->attach(t, &info), WL_ERR_INVALID_ARG);
  c = link_dt.config;
  c.block_size = 0;
  controller_node_t node;
  t = wl_zephyr_spi_transport(&link_dt.adapter, &c);
#if DT_NODE_HAS_COMPAT(DT_BUS(LINK), wirelink_test_spi)
  zassert_equal_ptr(c.drdy.port, DEVICE_DT_GET(DT_NODELABEL(gpio0)));
  zassert_ok(gpio_pin_configure_dt(&c.drdy, GPIO_INPUT));
  zassert_ok(gpio_emul_input_set(c.drdy.port, c.drdy.pin, 1));
#endif
  zassert_ok(controller_bind(&node, t));
#if DT_NODE_HAS_COMPAT(DT_BUS(LINK), wirelink_test_spi)
  zassert_ok(gpio_emul_input_set(c.drdy.port, c.drdy.pin, 0));
  zassert_true(t->ops->readiness(t, 0).runnable); /* Already high at attach, no rising edge. */
#endif
  zassert_equal(link_dt.adapter.block_size, MAX(CONTROLLER_RX_WIRE_MAX, CONTROLLER_TX_WIRE_MAX));
  zassert_ok(wl_node_close(&node.node, 0));
}

#if DT_NODE_HAS_COMPAT(DT_BUS(LINK), wirelink_test_spi) && defined(CONFIG_SPI_PERIPHERAL)
static unsigned replies;
static wl_rpc_result_t result;
static controller_node_t controller;
static peripheral_node_t peripheral;
static wl_zephyr_spi_t peer;
static uint8_t tx[BLOCK], rx[BLOCK];
static struct gpio_callback jumper;
static struct gpio_dt_spec output;

static void connect_drdy(const struct device *dev, struct gpio_callback *cb, gpio_port_pins_t pins) {
  (void)cb; (void)pins;
  int value = gpio_emul_output_get(dev, output.pin);
  zassert_true(value >= 0);
  if (value) zassert_not_null(bus.cb); /* Never advertise an unarmed DMA buffer. */
  zassert_ok(gpio_emul_input_set(dev, link_dt.config.drdy.pin, value));
}

static void run(unsigned now) {
  for (unsigned i = 0; i < 6; ++i) {
    zassert_ok(wl_node_step(&controller.node, now + i));
    zassert_ok(wl_node_step(&peripheral.node, now + i));
  }
}

static void client_reply(controller_node_t *self, wl_rpc_result_t r, const response_t *resp) {
  zassert_equal_ptr(self, &controller);
  zassert_equal(resp->value, 42);
  result = r; ++replies;
}
static void server_reply(peripheral_node_t *self, wl_rpc_result_t r, const response_t *resp) {
  zassert_equal_ptr(self, &peripheral);
  zassert_is_null(resp);
  result = r; ++replies;
}

static void clocks(void) {
  struct spi_buf send = {(uint8_t[BLOCK]){0}, BLOCK}, recv = {(uint8_t[BLOCK]){0}, BLOCK};
  zassert_ok(spi_transceive_dt(&link_dt.config.spi, &(struct spi_buf_set){&send, 1},
                               &(struct spi_buf_set){&recv, 1}));
}

static void stop_peer(void) {
  spi_callback_t late = bus.cb;
  void *ctx = bus.ctx;
  zassert_equal(wl_node_close(&peripheral.node, 150), WL_ERR_WOULD_BLOCK);
  zassert_false(wl_node_quiescent(&peripheral.node));
  clocks();
  zassert_is_null(bus.cb);
  zassert_ok(wl_node_close(&peripheral.node, 150));
  zassert_true(wl_node_quiescent(&peripheral.node));
  zassert_ok(peripheral_bind(&peripheral, &peer.transport));
  late(link_dt.config.spi.bus, 0, ctx); /* Stale generation must not re-arm. */
  zassert_equal(wl_node_close(&peripheral.node, 151), WL_ERR_WOULD_BLOCK);
  clocks();
  zassert_ok(wl_node_close(&peripheral.node, 151));
}

static void exercise(bool poll) {
  memset(&bus, 0, sizeof(bus));
  samples = batches = replies = 0;
  wl_zephyr_spi_config_t c = link_dt.config, p = c;
  if (poll) {
    c.drdy.port = p.drdy.port = NULL;
    c.poll_ms = 1;
  } else {
    p.drdy.pin++;
    output = p.drdy;
    gpio_init_callback(&jumper, connect_drdy, BIT(output.pin));
    zassert_ok(gpio_pin_configure_dt(&c.drdy, GPIO_INPUT));
    zassert_ok(gpio_add_callback(output.port, &jumper));
  }
  p.role = WL_ZEPHYR_SPI_ROLE_PERIPHERAL;
  p.spi.config.operation |= SPI_OP_MODE_PERIPHERAL;
  p.tx_buf = (wl_span_t){tx, sizeof(tx)};
  p.rx_buf = (wl_span_t){rx, sizeof(rx)};
  wl_transport_t *pt = wl_zephyr_spi_transport(&peer, &p);
  bus.arm_error = -EBUSY;
  zassert_equal(peripheral_bind(&peripheral, pt), WL_ERR_BUSY);
  bus.arm_error = 0;
  zassert_ok(peripheral_bind(&peripheral, pt));
  wl_transport_t *ct = wl_zephyr_spi_transport(&link_dt.adapter, &c);
  zassert_ok(controller_bind(&controller, ct));
  run(0);
  zassert_equal(bus.opens, 1);
  zassert_equal(bus.acks, 1);
  zassert_equal(wl_node_session_state(&controller.node), WL_SESSION_ACTIVE);
  run(105);
  zassert_equal(bus.pings, 1);
  zassert_equal(bus.acks, 2);
  zassert_ok(controller_call_echo(&controller, &(request_t){.value = 42}, client_reply));
  run(112);
  zassert_equal(replies, 1);
  zassert_equal(result.outcome, WL_RPC_SUCCESS);
  zassert_ok(peripheral_call_echo(&peripheral, &(request_t){0}, server_reply));
  run(119);
  zassert_equal(replies, 2);
  zassert_equal(result.outcome, WL_RPC_REJECTED);
  zassert_equal(result.status, -17);

  for (unsigned n = 0; n <= 8; n += 4) {
    batch_t msg = {.samples_count = n};
    for (unsigned j = 0; j < n; ++j) msg.samples[j] = n * 10 + j;
    zassert_ok(controller_send_batch(&controller, &msg));
    zassert_ok(wl_node_step(&controller.node, 126));
    zassert_ok(wl_node_step(&peripheral.node, 126));
    zassert_equal(batches, n / 4 + 1);
    zassert_equal(batch.samples_count, n);
    zassert_mem_equal(batch.samples, msg.samples, n * sizeof(uint32_t));
  }

  zassert_ok(peripheral_send_sample_val(&peripheral, 77));
  zassert_ok(wl_node_step(&peripheral.node, 127));
  clocks(); /* Turn the armed idle block into a data block. */
  /* Repeat the last generated Batch while the peer has a Sample armed. */
  uint8_t frame[BLOCK];
  memcpy(frame, bus.last_mosi, BLOCK);
  size_t wire_len = frame[0] + 4U;
  zassert_equal(ct->ops->submit(ct, frame, wire_len, (wl_packet_token_t){0}), WL_PACKET_SENT);
  zassert_true(bus.duplex > 0);
  run(128);
  zassert_equal(batches, 4);
  zassert_equal(batch.samples_count, 8);
  zassert_equal(atomic_get(&peer.rejected), 0);
  zassert_equal(samples, 1);
  zassert_equal(sample.sequence, 77);
  bus.damage = true;
  zassert_ok(peripheral_send_sample_val(&peripheral, 78));
  run(135);
  zassert_equal(atomic_get(&link_dt.adapter.rejected), 1);
  zassert_equal(samples, 1);
  zassert_ok(peripheral_send_sample_val(&peripheral, 79));
  run(142);
  zassert_equal(sample.sequence, 79);
  zassert_equal(samples, 2);
  unsigned before = bus.exchanges;
  zassert_ok(ct->ops->service(ct, 149));
  zassert_equal(bus.exchanges - before, poll ? 1 : 0);
  if (!poll) {
    /* Both messages are queued before the service call. Model the independent
     * peer owner running between transactions: idle, Sample, idle, Sample. */
    zassert_ok(peripheral_send_sample_val(&peripheral, 80));
    zassert_ok(peripheral_send_sample_val(&peripheral, 81));
    zassert_ok(wl_node_step(&peripheral.node, 149));
    bus.peer_owner = &peripheral.node;
    before = bus.exchanges;
    zassert_ok(ct->ops->service(ct, 149));
    bus.peer_owner = NULL;
    zassert_equal(bus.exchanges - before, 4);
    zassert_ok(wl_node_step(&controller.node, 149));
    zassert_equal(samples, 4);
    zassert_equal(sample.sequence, 81);
  }
  for (unsigned i = 0; i < 5; ++i) {
    zassert_ok(peripheral_send_sample_val(&peripheral, 80 + i));
    zassert_ok(wl_node_step(&peripheral.node, 149));
    clocks();
    zassert_equal(ct->ops->submit(ct, frame, wire_len, (wl_packet_token_t){0}), WL_PACKET_SENT);
  }
  zassert_equal(atomic_get(&link_dt.adapter.rx_drops), 1);
  stop_peer();
  zassert_ok(wl_node_close(&controller.node, 152));
  if (!poll) zassert_ok(gpio_remove_callback(output.port, &jumper));
}
static wl_packet_submit_t submit_to_peer(void *user, const uint8_t *data, size_t n,
                                         wl_packet_token_t token) {
  wl_transport_t *t = user;
  return t->ops->submit(t, data, n, token);
}

ZTEST(static_spi, test_peripheral_leases) {
  wl_zephyr_spi_config_t p = link_dt.config;
  p.role = WL_ZEPHYR_SPI_ROLE_PERIPHERAL;
  p.spi.config.operation |= SPI_OP_MODE_PERIPHERAL;
  p.drdy.port = NULL;
  p.tx_buf = (wl_span_t){tx, sizeof(tx)};
  p.rx_buf = (wl_span_t){rx, sizeof(rx)};
  wl_transport_t *t = wl_zephyr_spi_transport(&peer, &p);
  uint8_t slots[2][BLOCK];
  wl_packet_port_t port;
  wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_packet_config_t pc = {
    .rx_meta = rx_meta, .submit = submit_to_peer, .user = t,
    .rx_storage = slots[0], .rx_storage_size = sizeof(slots), .rx_unit_size = BLOCK};
  wl_transport_attach_t info = {.port = &port, .rx_wire_max = BLOCK,
    .tx_wire_max = BLOCK, .framing = WL_NODE_LENGTH16_CRC16};
  enum { PENDING_STOP, ARMED_STOP, ARM_FAILURE };
  for (unsigned path = PENDING_STOP; path <= ARM_FAILURE; ++path) {
    memset(&bus, 0, sizeof(bus));
    pc.instance = path + 1;
    zassert_ok(wl_packet_init(&port, &pc));
    zassert_ok(t->ops->attach(t, &info));
    wl_packet_token_t token, done;
    uint8_t frame[8] = {4, 0, WL_WIRE_MAGIC, WL_WIRE_MSG, 7, 0};
    zassert_ok(wl_packet_tx_submit(&port, frame, sizeof(frame), &token));
    zassert_equal(t->ops->submit(t, frame, sizeof(frame), token), WL_PACKET_BUSY);
    if (path == ARM_FAILURE) bus.arm_error = -EIO;
    if (path != PENDING_STOP) clocks();
    if (path != ARM_FAILURE) {
      zassert_equal(t->ops->stop(t), WL_ERR_WOULD_BLOCK);
      if (path == ARMED_STOP) {
        zassert_equal(wl_packet_tx_take(&port, &done), 0);
        bus.result = -EIO;
      }
      clocks();
    }
    zassert_true(wl_packet_tx_take(&port, &done) & WL_PACKET_TX_ERROR);
    zassert_equal(done.instance, token.instance);
    zassert_equal(done.sequence, token.sequence);
    zassert_is_null(bus.cb);
    zassert_ok(t->ops->stop(t));
  }
}

ZTEST(static_spi, test_drdy_link) { exercise(false); }
ZTEST(static_spi, test_poll_link) { exercise(true); }
#endif

ZTEST_SUITE(static_spi, NULL, NULL, NULL, NULL, NULL);
