/* SPDX-License-Identifier: Apache-2.0 */
#include "backend.h"
#include "../protocol.h"
#include "wirelink/wire.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct wl_usb_ctrl {
  wl_transport_t transport;
  wl_usb_ctrl_io_t io;
  wl_usb_ctrl_stats_t stats;
  wl_packet_port_t *port;
  const uint8_t *tx;
  wl_packet_token_t token;
  uint32_t timeout, idle, backoff, read_at, retry_at;
  uint16_t max_in, max_out, seq, length, rx_limit;
  uint8_t iface;
  bool immediate, retry, reconcile, dead, loss;
};

static int transfer(wl_usb_ctrl_t *a, uint8_t type, uint8_t op, uint16_t value,
                    uint8_t *data, uint16_t length) {
  int n = a->io.control(a->io.user, type, op, value, a->iface, data, length, a->timeout);
  if (n == WL_USB_CTRL_STALL) ++a->stats.stalls;
  if (n == WL_USB_CTRL_TIMEOUT) ++a->stats.timeouts;
  return n;
}

static wl_err_t info(wl_usb_ctrl_t *a, uint16_t *seq, bool *full) {
  uint8_t data[WL_CTRL_INFO_SIZE];
  int n = transfer(a, WL_CTRL_IN, WL_CTRL_INFO, 0, data, sizeof(data));
  if (n == WL_USB_CTRL_TIMEOUT) return WL_ERR_TIMEOUT;
  if (n != WL_CTRL_INFO_SIZE) return WL_ERR_IO;
  if (memcmp(data, "WLCT", 4) || data[4] != 1) return WL_ERR_PROTOCOL_VERSION;
  uint16_t out = wl_ctrl_get16(data + 6), in = wl_ctrl_get16(data + 8);
  if (in < WL_CTRL_MIN || in > WL_CTRL_MAX || out < WL_CTRL_MIN || out > WL_CTRL_MAX ||
      (a->max_in && (a->max_in != in || a->max_out != out))) return WL_ERR_BAD_FRAME;
  if (!(data[5] & WL_CTRL_READY)) return WL_ERR_NOT_CONNECTED;
  a->max_in = in;
  a->max_out = out;
  *seq = wl_ctrl_get16(data + 10);
  *full = (data[5] & WL_CTRL_FULL) != 0;
  return WL_OK;
}

static wl_err_t attach(wl_transport_t *t, const wl_transport_attach_t *node) {
  wl_usb_ctrl_t *a = (wl_usb_ctrl_t *)t;
  if (a->port || a->dead) return WL_ERR_INVALID_STATE;
  if (node->framing != WL_NODE_NATIVE) return WL_ERR_NOT_SUPPORTED;
  if (node->tx_wire_max > a->max_out || node->rx_wire_max > a->max_in)
    return WL_ERR_FRAME_TOO_LONG;
  a->port = node->port;
  a->rx_limit = (uint16_t)node->rx_wire_max;
  a->immediate = true;
  a->backoff = 1;
  return WL_OK;
}

static wl_packet_submit_t submit(wl_transport_t *t, const uint8_t *data, size_t n,
                                 wl_packet_token_t token) {
  wl_usb_ctrl_t *a = (wl_usb_ctrl_t *)t;
  if (a->dead || n < WL_WIRE_NATIVE_HEADER || n > a->max_out) return WL_PACKET_FAILED;
  if (a->tx) return WL_PACKET_BUSY;
  a->tx = data;
  a->length = (uint16_t)n;
  a->token = token;
  return WL_PACKET_STARTED;
}

static void finish(wl_usb_ctrl_t *a, unsigned result) {
  if (!a->tx) return;
  a->tx = NULL;
  a->retry = a->reconcile = false;
  (void)wl_packet_tx_publish(a->port, a->token, result);
}

static wl_err_t lost(wl_usb_ctrl_t *a) {
  ++a->stats.errors;
  a->loss = a->dead = true;
  finish(a, WL_PACKET_TX_ERROR);
  return WL_ERR_IO;
}

static int take_loss(wl_transport_t *t) {
  wl_usb_ctrl_t *a = (wl_usb_ctrl_t *)t;
  bool loss = a->loss;
  a->loss = false;
  return loss;
}

static uint32_t delay(uint32_t at, uint32_t now) {
  return at - now <= INT32_MAX ? at - now : 0;
}

static wl_io_readiness_t readiness(const wl_transport_t *t, uint32_t now) {
  const wl_usb_ctrl_t *a = (const wl_usb_ctrl_t *)t;
  wl_io_readiness_t r = wl_io_readiness_idle();
  if (a->dead || !a->port) return r;
  if (a->tx) r = wl_io_readiness_at(a->retry ? delay(a->retry_at, now) : 0);
  if (wl_packet_rx_available(a->port))
    wl_io_readiness_merge(&r, wl_io_readiness_at(a->immediate ? 0 : delay(a->read_at, now)));
  return r;
}

/* Keep the exact same lease until admission is known. In particular, a
 * timed-out status stage must not cause a second WRITE with a new sequence. */
static wl_err_t write_frame(wl_usb_ctrl_t *a, uint32_t now) {
  bool admitted = false;
  if (!a->reconcile) {
    int n = transfer(a, WL_CTRL_OUT, WL_CTRL_WRITE, a->seq, (uint8_t *)a->tx, a->length);
    if (n == a->length) admitted = true;
    else if (n != WL_USB_CTRL_STALL && n != WL_USB_CTRL_TIMEOUT) return lost(a);
    a->immediate = true;
    a->backoff = 1;
  }
  if (!admitted) {
    uint16_t next;
    bool full;
    wl_err_t err = info(a, &next, &full);
    if (err == WL_ERR_TIMEOUT || (err == WL_OK && next == a->seq)) {
      a->reconcile = err == WL_ERR_TIMEOUT || full;
      a->retry_at = now + 1;
      a->retry = true;
      return WL_OK;
    }
    if (err != WL_OK || next != (uint16_t)(a->seq + 1)) return lost(a);
  }
  ++a->seq;
  ++a->stats.sent;
  a->immediate = true;
  finish(a, WL_PACKET_DRAINED);
  return WL_OK;
}

static wl_err_t service(wl_transport_t *t, uint32_t now) {
  wl_usb_ctrl_t *a = (wl_usb_ctrl_t *)t;
  if (a->dead) return WL_ERR_IO;
  if (a->tx && (!a->retry || !delay(a->retry_at, now))) {
    wl_err_t err = write_frame(a, now);
    if (err != WL_OK) return err;
  }
  if (!a->immediate && delay(a->read_at, now)) return WL_OK;
  for (unsigned i = 0; i < 4 && wl_packet_rx_available(a->port); ++i) {
    uint8_t data[WL_CTRL_MAX];
    int n = transfer(a, WL_CTRL_IN, WL_CTRL_READ, 0, data, a->max_in);
    if (!n || n == WL_USB_CTRL_TIMEOUT) {
      if (!n) ++a->stats.empty_reads;
      a->immediate = false;
      a->read_at = now + a->backoff;
      a->backoff = a->backoff > a->idle / 2 ? a->idle : a->backoff * 2;
      break;
    }
    if (n < 0 || n > a->max_in) return lost(a);
    a->immediate = true;
    a->backoff = 1;
    if (n > a->rx_limit) return WL_ERR_FRAME_TOO_LONG;
    wl_wire_frame_t frame;
    if (wl_wire_frame_read(data, (size_t)n, &frame) != WL_OK) return WL_ERR_BAD_FRAME;
    wl_err_t err = wl_packet_rx_push(a->port, data, (size_t)n);
    if (err != WL_OK) return err;
    ++a->stats.received;
  }
  return WL_OK;
}

static wl_err_t stop(wl_transport_t *t) {
  wl_usb_ctrl_t *a = (wl_usb_ctrl_t *)t;
  a->dead = true;
  finish(a, WL_PACKET_TX_ERROR);
  a->port = NULL;
  return WL_OK;
}

static const wl_transport_ops_t ops = {
  .attach = attach, .submit = submit, .readiness = readiness, .service = service,
  .stop = stop, .take_link_loss = take_loss
};

wl_err_t wl_usb_ctrl_open(wl_usb_ctrl_t **out, const wl_usb_ctrl_config_t *cfg) {
  if (!out) return WL_ERR_INVALID_ARG;
  *out = NULL;
  if (!cfg || cfg->interface_number < -1 || cfg->interface_number > 255 ||
      cfg->idle_poll_ms > INT32_MAX || (cfg->io && !cfg->io->control)) return WL_ERR_INVALID_ARG;
  wl_usb_ctrl_t *a = calloc(1, sizeof(*a));
  if (!a) return WL_ERR_NO_MEM;
  a->transport.ops = &ops;
  a->timeout = cfg->transfer_timeout_ms ? cfg->transfer_timeout_ms : 100;
  a->idle = cfg->idle_poll_ms ? cfg->idle_poll_ms : 16;
  wl_err_t err = WL_OK;
  if (cfg->io) {
    a->io = *cfg->io;
    if (cfg->interface_number >= 0) a->iface = (uint8_t)cfg->interface_number;
  } else {
    err = wl_usb_ctrl_discover(cfg, &a->io, &a->iface);
  }
  uint16_t seq;
  bool full;
  if (err == WL_OK) err = info(a, &seq, &full);
  if (err == WL_OK && transfer(a, WL_CTRL_OUT, WL_CTRL_RESET, 0, NULL, 0) != 0)
    err = WL_ERR_IO;
  if (err != WL_OK) wl_usb_ctrl_close(a);
  else *out = a;
  return err;
}

wl_transport_t *wl_usb_ctrl_transport(wl_usb_ctrl_t *a) {
  return a ? &a->transport : NULL;
}

void wl_usb_ctrl_get_stats(const wl_usb_ctrl_t *a, wl_usb_ctrl_stats_t *out) {
  if (a && out) *out = a->stats;
}

void wl_usb_ctrl_close(wl_usb_ctrl_t *a) {
  if (!a) return;
  if (a->io.close) a->io.close(a->io.user);
  free(a);
}
