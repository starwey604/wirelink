/* SPDX-License-Identifier: Apache-2.0 */
#include "ctrl_device.h"
#include "wirelink/wire.h"
#include <string.h>

static bool online(const wl_ctrl_device_t *d) {
  return d->enabled && !d->suspended && d->port;
}

static void finish(wl_ctrl_device_t *d, unsigned flags) {
  d->tx = NULL;
  d->length = 0;
  (void)wl_packet_tx_publish(d->port, d->token, flags);
}

void wl_ctrl_reset(wl_ctrl_device_t *d) {
  d->seq = 0;
  if (!d->port) return;
  d->loss = d->gated = true;
  if (d->tx) finish(d, WL_PACKET_TX_ERROR);
  else wl_packet_activity(d->port);
}

void wl_ctrl_bus(wl_ctrl_device_t *d, bool enabled, bool suspended) {
  d->enabled = enabled;
  d->suspended = suspended;
  if (!enabled || suspended) wl_ctrl_reset(d);
  else if (d->port) wl_packet_activity(d->port);
}

int wl_ctrl_take_loss(wl_ctrl_device_t *d) {
  bool loss = d->loss;
  d->loss = false;
  return loss;
}

void wl_ctrl_service(wl_ctrl_device_t *d, bool session) {
  if (!d->gated) return;
  /* For sessions, take_link_loss precedes the endpoint tick that purges
   * RX. Reopen admission only on the following owner pass. */
  if (session && d->loss) return;
  if (!session && wl_packet_rx_purge(d->port) != WL_OK) return;
  d->gated = d->loss = false;
  wl_packet_activity(d->port);
}

wl_packet_submit_t wl_ctrl_submit(wl_ctrl_device_t *d, const uint8_t *data, size_t n,
                                  wl_packet_token_t token) {
  if (n < WL_WIRE_NATIVE_HEADER || n > d->mtu) return WL_PACKET_FAILED;
  if (!online(d) || d->gated || d->tx) return WL_PACKET_BUSY;
  d->tx = data;
  d->length = (uint16_t)n;
  d->token = token;
  return WL_PACKET_STARTED;
}

int wl_ctrl_out(wl_ctrl_device_t *d, uint8_t iface, wl_ctrl_request_t r,
                const uint8_t *data, size_t n) {
  if (r.type != WL_CTRL_OUT || r.index != iface || !online(d)) return -1;
  /* No DATA stage follows a zero-length OUT. */
  if (r.op == WL_CTRL_RESET && !r.value && !r.length && !data && !n) {
    wl_ctrl_reset(d);
    return 0;
  }
  if (r.op != WL_CTRL_WRITE || r.value != d->seq || d->gated ||
      r.length < WL_WIRE_NATIVE_HEADER || r.length > d->mtu ||
      r.length > wl_packet_rx_unit_size(d->port) ||
      !wl_packet_rx_available(d->port)) return -1;
  if (!data) return n ? -1 : 0; /* SETUP probes only; never reserve a slot. */
  wl_wire_frame_t frame;
  if (n != r.length || wl_wire_frame_read(data, n, &frame) != WL_OK ||
      wl_packet_rx_push(d->port, data, n) != WL_OK) return -1;
  ++d->seq;
  return 0;
}

int wl_ctrl_in(wl_ctrl_device_t *d, uint8_t iface, wl_ctrl_request_t r,
               uint8_t *dst, size_t capacity) {
  if (r.type != WL_CTRL_IN || r.index != iface || r.value || !dst ||
      !d->enabled || d->suspended) return -1;
  if (r.op == WL_CTRL_INFO && r.length == WL_CTRL_INFO_SIZE && capacity >= r.length) {
    memcpy(dst, "WLCT", 4);
    dst[4] = 1;
    dst[5] = d->port ? WL_CTRL_READY : 0;
    if (d->port && (d->gated || !wl_packet_rx_available(d->port))) dst[5] |= WL_CTRL_FULL;
    wl_ctrl_put16(dst + 6, d->mtu);
    wl_ctrl_put16(dst + 8, d->mtu);
    wl_ctrl_put16(dst + 10, d->seq);
    return WL_CTRL_INFO_SIZE;
  }
  if (r.op != WL_CTRL_READ || r.length != d->mtu || !d->port || capacity < d->length)
    return -1;
  if (!d->tx) return 0;
  uint16_t n = d->length;
  memcpy(dst, d->tx, n);
  finish(d, WL_PACKET_DRAINED);
  return n;
}
