/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WL_CTRL_DEVICE_H
#define WL_CTRL_DEVICE_H
#include "../../../usb_ctrl/protocol.h"
#include "wirelink/packet_port.h"
#include <stdbool.h>

/* Caller serializes the class callbacks and owner operations. */
typedef struct {
  wl_packet_port_t *port;
  const uint8_t *tx;
  wl_packet_token_t token;
  uint16_t length, mtu, seq;
  bool enabled, suspended, loss, gated;
} wl_ctrl_device_t;

typedef struct {
  uint8_t type, op;
  uint16_t value, index, length;
} wl_ctrl_request_t;

void wl_ctrl_reset(wl_ctrl_device_t *);
void wl_ctrl_bus(wl_ctrl_device_t *, bool enabled, bool suspended);
int wl_ctrl_take_loss(wl_ctrl_device_t *);
void wl_ctrl_service(wl_ctrl_device_t *, bool session);
wl_packet_submit_t wl_ctrl_submit(wl_ctrl_device_t *, const uint8_t *, size_t, wl_packet_token_t);
int wl_ctrl_out(wl_ctrl_device_t *, uint8_t, wl_ctrl_request_t, const uint8_t *, size_t);
int wl_ctrl_in(wl_ctrl_device_t *, uint8_t, wl_ctrl_request_t, uint8_t *, size_t);
#endif
