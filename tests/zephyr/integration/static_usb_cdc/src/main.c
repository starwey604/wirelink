/* SPDX-License-Identifier: Apache-2.0 */
#include "session_echo.h"
#include <string.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/ztest.h>
#include <wirelink/zephyr.h>

WL_ZEPHYR_TRANSPORT_DT_DEFINE(standalone, DT_NODELABEL(wl_usb));
static server_node_t server;
static client_node_t client;
static wl_zephyr_usb_cdc_t adapter;
static uint8_t fifo[7]; /* Smaller than OPEN: forces pause/resume inside a frame. */
static struct {
  uart_irq_callback_user_data_t callback;
  void *arg;
  bool rx_enabled, tx_enabled, stall, dtr;
  size_t rx_length, tx_length;
  uint8_t rx[128], tx[128];
} hw;

static void callback_set(const struct device *dev, uart_irq_callback_user_data_t fn, void *arg) {
  (void)dev;
  hw.callback = fn;
  hw.arg = arg;
}
static void rx_on(const struct device *dev) { (void)dev; hw.rx_enabled = true; }
static void rx_off(const struct device *dev) { (void)dev; hw.rx_enabled = false; }
static void tx_on(const struct device *dev) { (void)dev; hw.tx_enabled = true; }
static void tx_off(const struct device *dev) { (void)dev; hw.tx_enabled = false; }
static void update(const struct device *dev) { (void)dev; }
static int rx_ready(const struct device *dev) { (void)dev; return hw.rx_enabled && hw.rx_length; }
static int tx_ready(const struct device *dev) { (void)dev; return hw.tx_enabled && !hw.stall; }
static int pending(const struct device *dev) { return rx_ready(dev) || tx_ready(dev); }
static int read_fifo(const struct device *dev, uint8_t *data, int capacity) {
  (void)dev;
  size_t n = MIN((size_t)capacity, hw.rx_length);
  memcpy(data, hw.rx, n);
  hw.rx_length -= n;
  memmove(hw.rx, hw.rx + n, hw.rx_length);
  return (int)n;
}
static int fill_fifo(const struct device *dev, const uint8_t *data, int length) {
  (void)dev;
  size_t n = MIN((size_t)length, 3U);
  zassert_true(n <= sizeof(hw.tx) - hw.tx_length);
  memcpy(hw.tx + hw.tx_length, data, n);
  hw.tx_length += n;
  return (int)n;
}
static int line_get(const struct device *dev, uint32_t ctrl, uint32_t *value) {
  (void)dev;
  zassert_equal(ctrl, UART_LINE_CTRL_DTR);
  *value = hw.dtr;
  return 0;
}
static DEVICE_API(uart, cdc_api) = {
  .irq_callback_set = callback_set, .irq_rx_enable = rx_on, .irq_rx_disable = rx_off,
  .irq_tx_enable = tx_on, .irq_tx_disable = tx_off, .irq_rx_ready = rx_ready,
  .irq_tx_ready = tx_ready, .irq_update = update, .irq_is_pending = pending,
  .fifo_read = read_fifo, .fifo_fill = fill_fifo, .line_ctrl_get = line_get,
  /* No irq_tx_complete: CDC-ACM has no physical line-idle API. */
};
DEVICE_DEFINE(fake_cdc, "cdc-test", NULL, NULL, NULL, NULL, POST_KERNEL,
              CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &cdc_api);
#define UART DEVICE_GET(fake_cdc)

static uint32_t telemetry;
static unsigned echo_value, closes;
static wl_session_close_reason_t reason;
int32_t server_on_echo(server_node_t *self, const request_t *req, response_t *resp) {
  (void)self;
  resp->value = req->value;
  return 0;
}
void client_on_sample(client_node_t *self, const sample_t *sample) {
  (void)self;
  telemetry = sample->sequence;
}
void server_closed(server_node_t *self, uint32_t peer, wl_session_close_reason_t why) {
  (void)self;
  zassert_not_equal(peer, 0);
  ++closes;
  reason = why;
}
static void reply(client_node_t *self, wl_rpc_result_t result, const response_t *resp) {
  (void)self;
  zassert_equal(result.outcome, WL_RPC_SUCCESS);
  echo_value = resp->value;
}
static wl_err_t host_write(client_node_t *self, const uint8_t *data, size_t n) {
  (void)self;
  zassert_true(n <= sizeof(hw.rx) - hw.rx_length);
  memcpy(hw.rx + hw.rx_length, data, n);
  hw.rx_length += n;
  return WL_OK;
}
static void pump(uint32_t now) {
  for (unsigned i = 0; i < 16; ++i) {
    zassert_ok(wl_node_step(&client.node, now));
    hw.callback(UART, hw.arg);
    zassert_ok(wl_node_step(&server.node, now));
    if (hw.tx_length) {
      size_t consumed = 0;
      zassert_ok(wl_node_rx_feed(&client.node, hw.tx, hw.tx_length, &consumed));
      zassert_equal(consumed, hw.tx_length);
      hw.tx_length = 0;
    }
  }
}
static wl_zephyr_usb_cdc_stats_t stats(void) {
  wl_zephyr_usb_cdc_stats_t s;
  wl_zephyr_usb_cdc_get_stats(&adapter, &s);
  return s;
}

enum loss_source { PUSH, POLL, USB_RESET };
static void disconnect_and_reconnect(enum loss_source source) {
  memset(&hw, 0, sizeof(hw));
  wl_zephyr_usb_cdc_config_t cfg = {.uart = UART, .fifo_storage = {fifo, sizeof(fifo)},
                                    .require_dtr = true, .dtr_poll_ms = source == POLL ? 10U : 0U};
  zassert_ok(server_bind(&server, wl_zephyr_usb_cdc_transport(&adapter, &cfg)));
  wl_transport_t *t = &adapter.transport;
  uint8_t packet[4] = {WL_WIRE_MAGIC, WL_WIRE_MSG, SAMPLE_MESSAGE_ID, 0};
  wl_packet_token_t token;
  zassert_equal(wl_packet_tx_submit(&server.node.port, packet, sizeof(packet), &token), WL_ERR_IO);
  hw.dtr = true;
  wl_zephyr_usb_cdc_notify_line_state(&adapter);
  zassert_ok(client_bind_sync(&client, host_write));
  uint32_t start = UINT32_MAX - 5U;
  pump(start);
  zassert_equal(wl_node_session_state(&client.node), WL_SESSION_ACTIVE);
  zassert_equal(wl_node_session_state(&server.node), WL_SESSION_ACTIVE);
  telemetry = echo_value = 0;
  zassert_ok(server_send_sample(&server, &(sample_t){.sequence = 1234}));
  zassert_ok(client_call_echo(&client, &(request_t){.value = 42}, reply));
  pump(start + 1U);
  zassert_equal(telemetry, 1234);
  zassert_equal(echo_value, 42);
  zassert_true(stats().rx_pauses > 0 && hw.rx_enabled);
  /* Leave an incomplete COBS claim on RX and a token stalled before FIFO acceptance. */
  uint8_t prefix[] = {2, WL_WIRE_MAGIC};
  zassert_ok(host_write(&client, prefix, sizeof(prefix)));
  hw.callback(UART, hw.arg);
  zassert_ok(t->ops->service(t, start + 2U));
  zassert_true(server.node.stream->claimed);
  hw.stall = true;
  if (source == PUSH) {
    zassert_ok(server_send_sample(&server, &(sample_t){.sequence = 5678}));
    zassert_ok(wl_node_step(&server.node, start + 2U));
  } else {
    zassert_ok(wl_packet_tx_submit(&server.node.port, packet, sizeof(packet), &token));
  }
  zassert_true(stats().tx_active);
  while (t->ops->wait(t, 0) == WL_OK) {}
  hw.dtr = false;
  if (source == POLL) {
    wl_io_readiness_t r = t->ops->readiness(t, start + 4U);
    zassert_false(r.runnable);
    zassert_equal(r.next_deadline_ms, 6);
    zassert_true(t->ops->readiness(t, start + 10U).runnable);
  } else {
    if (source == PUSH) wl_zephyr_usb_cdc_notify_line_state(&adapter);
    else wl_zephyr_usb_cdc_notify_link_loss(&adapter);
    zassert_ok(t->ops->wait(t, 0));
    zassert_true(t->ops->readiness(t, start + 4U).runnable);
    zassert_false(hw.tx_enabled);
  }
  zassert_ok(t->ops->service(t, start + 10U));
  if (source != PUSH) {
    zassert_equal(wl_packet_tx_take(&server.node.port, &token),
                  WL_PACKET_TX_ERROR | WL_PACKET_CONSUMED | WL_PACKET_DRAINED);
  }
  zassert_false(server.node.stream->claimed);
  zassert_false(stats().dtr_high);
  zassert_equal(stats().tx_aborts, 1);
  zassert_equal(stats().dtr_drops, 1);
  closes = 0;
  zassert_ok(wl_node_step(&server.node, start + 11U));
  zassert_equal(wl_node_session_state(&server.node), WL_SESSION_IDLE);
  zassert_equal(closes, 1);
  zassert_equal(reason, WL_SESSION_CLOSE_LINK_LOST);
  if (source == PUSH) {
    /* The endpoint retires its own failed telemetry write after session teardown. */
    zassert_equal(wl_node_step(&server.node, start + 11U), WL_ERR_IO);
    zassert_false(wl_packet_tx_active(&server.node.port));
  }

  zassert_ok(wl_node_close(&client.node, start + 11U));
  zassert_ok(client_bind_sync(&client, host_write));
  hw.stall = false;
  hw.dtr = true;
  if (source != POLL) wl_zephyr_usb_cdc_notify_line_state(&adapter);
  pump(start + 20U);
  zassert_equal(wl_node_session_state(&client.node), WL_SESSION_ACTIVE);
  zassert_equal(stats().errors, 0);
  uart_irq_callback_user_data_t old_callback = hw.callback;
  void *old_arg = hw.arg;
  zassert_ok(wl_node_close(&client.node, start + 21U));
  zassert_ok(wl_node_close(&server.node, start + 21U));
  zassert_false(stats().started);
  zassert_is_null(hw.callback);
  zassert_ok(server_bind(&server, wl_zephyr_usb_cdc_transport(&adapter, &cfg)));
  hw.rx[0] = 0;
  hw.rx_length = 1;
  old_callback(UART, old_arg);
  zassert_equal(stats().rx_bytes, 0);
  hw.callback(UART, hw.arg);
  zassert_equal(stats().rx_bytes, 1);
  zassert_ok(wl_node_close(&server.node, 0));
}

ZTEST(static_usb_cdc, test_dtr_push) { disconnect_and_reconnect(PUSH); }
ZTEST(static_usb_cdc, test_dtr_poll) { disconnect_and_reconnect(POLL); }
ZTEST(static_usb_cdc, test_usb_reset) { disconnect_and_reconnect(USB_RESET); }

ZTEST(static_usb_cdc, test_standalone_virtual_controller) {
  struct usbd_context *ctx = NULL;
  for (unsigned i = 0; i < 2; ++i) {
    zassert_ok(server_bind(&server, wl_zephyr_transport_dt(standalone)));
    STRUCT_SECTION_FOREACH_ALTERNATE(usbd_class_fs, usbd_class_node, node) {
      if (!strcmp(node->c_data->name, "cdc_acm_0")) ctx = node->c_data->uds_ctx;
    }
    zassert_not_null(ctx);
    zassert_true(ctx->status.initialized && ctx->status.enabled);
    zassert_ok(wl_zephyr_node_close(&server.node, 100));
    zassert_false(ctx->status.enabled);
  }
}
ZTEST_SUITE(static_usb_cdc, NULL, NULL, NULL, NULL, NULL);
