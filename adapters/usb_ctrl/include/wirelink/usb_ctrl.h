/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_USB_CTRL_H_
#define WIRELINK_USB_CTRL_H_
#include "wirelink/transport.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct wl_usb_ctrl wl_usb_ctrl_t;

enum {
  WL_USB_CTRL_STALL = -1,
  WL_USB_CTRL_TIMEOUT = -2,
  WL_USB_CTRL_DISCONNECTED = -3,
  WL_USB_CTRL_IO_ERROR = -4
};

typedef struct {
  void *user;
  /* Synchronous. Return transferred bytes or a negative result above.
   * OUT bytes are read-only. No pointer may be retained after return. */
  int (*control)(void *user, uint8_t type, uint8_t request, uint16_t value,
                 uint16_t index, uint8_t *data, uint16_t length, uint32_t timeout_ms);
  void (*close)(void *user);
} wl_usb_ctrl_io_t;

typedef struct {
  uint16_t vid, pid; /* Zero matches any. */
  const char *serial_number;
  int interface_number; /* -1: discover (injected I/O defaults to interface zero). */
  uint32_t transfer_timeout_ms; /* Zero selects 100 ms. */
  uint32_t idle_poll_ms; /* Zero selects 16 ms. */
  const wl_usb_ctrl_io_t *io; /* NULL selects physical USB. */
} wl_usb_ctrl_config_t;

typedef struct {
  uint64_t sent, received, empty_reads, stalls, timeouts, errors;
} wl_usb_ctrl_stats_t;

/* Open validates GET_INFO and resets only the selected interface. Once copied,
 * the I/O table is closed exactly once, including on handshake failure. */
wl_err_t wl_usb_ctrl_open(wl_usb_ctrl_t **out, const wl_usb_ctrl_config_t *config);
wl_transport_t *wl_usb_ctrl_transport(wl_usb_ctrl_t *adapter);
void wl_usb_ctrl_get_stats(const wl_usb_ctrl_t *adapter, wl_usb_ctrl_stats_t *out);
/* Owner only, after node quiescence. */
void wl_usb_ctrl_close(wl_usb_ctrl_t *adapter);

#ifdef __cplusplus
}
#endif
#endif
