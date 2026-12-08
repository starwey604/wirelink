/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_USB_CDC_H_
#define WIRELINK_ZEPHYR_USB_CDC_H_
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include "wirelink/byte_fifo.h"
#include "wirelink/transport.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  const struct device *uart; /* Exclusive CDC-ACM UART. */
  wl_span_t fifo_storage;    /* Borrowed through close. */
  uint32_t dtr_poll_ms;      /* Zero: sample at attach and on line-state events only. */
  bool auto_enable, require_dtr, disable_rx_batching;
} wl_zephyr_usb_cdc_config_t;

typedef struct {
  uint32_t rx_irqs, rx_bytes, rx_pauses, tx_irqs, tx_bytes, dtr_drops, tx_aborts, errors;
  bool started, dtr_high, tx_active;
} wl_zephyr_usb_cdc_stats_t;

/* Caller-owned storage. Configure before binding; keep alive through close. */
typedef struct {
  wl_transport_t transport;
  wl_zephyr_usb_cdc_config_t config;
  wl_byte_fifo_t fifo;
  wl_packet_port_t *port;
  wl_packet_stream_t *stream;
  const struct uart_driver_api *api;
  struct k_sem wake;
  const uint8_t *tx_data;
  size_t tx_remaining, rx_unnotified;
  wl_packet_token_t tx_token;
  unsigned binding, tx_completion;
  uint32_t last_poll;
  bool polled, session, dtr_seen, device_enabled;
  atomic_t flags, rx_irqs, rx_bytes, rx_pauses, tx_irqs, tx_bytes, dtr_drops, tx_aborts, errors;
} wl_zephyr_usb_cdc_t;

wl_transport_t *wl_zephyr_usb_cdc_transport(wl_zephyr_usb_cdc_t *adapter,
    const wl_zephyr_usb_cdc_config_t *config);
void wl_zephyr_usb_cdc_get_stats(const wl_zephyr_usb_cdc_t *adapter,
                                 wl_zephyr_usb_cdc_stats_t *out);
/* Composite device hooks: ISR/thread-safe. Stop external event delivery before
 * releasing adapter storage. require_dtr fails TX immediately while DTR is low. */
void wl_zephyr_usb_cdc_notify_line_state(wl_zephyr_usb_cdc_t *adapter);
void wl_zephyr_usb_cdc_notify_link_loss(wl_zephyr_usb_cdc_t *adapter);

#ifdef __cplusplus
}
#endif
#endif
